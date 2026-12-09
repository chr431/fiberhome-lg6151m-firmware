#!/usr/bin/env python3
"""devput.py - push a file to the booted device over TCP, not over the console.

The console carries 92 kbit/s of characters and a per-chunk ack round trip, so a
12 MiB rootfs image takes tens of minutes and can fail on its last chunk. The
device already sits on br-lan, and the PC can open an outbound TCP connection to
it, so the fast path is: the device listens with busybox nc, the PC streams the
file, both ends hash it.

Direction matters: the PC connects out, so no inbound firewall rule is needed on
the workstation (measured 2026-11-12: an inbound HTTP depot was blocked, this
direction is not).

usage:
    devput.py --local IMAGE --remote /data/v5/rootfs.sq [--port 80]
    devput.py --local F --remote /data/x --no-kick        (listener already up)
    devput.py --selftest

The tool never writes a partition and never reboots anything; it only fills a
path under the device's writable /data.

**Port 80 is no longer free.** Since ADR-0029 the gateway GUI answers :80 with
a 308 to its TLS listener, so an `nc` listener cannot bind it and a transfer
would stream into a socket that never reads. The probe below refuses that case
in 1.5 s with the tool to use instead; `tools/devkit/push.py` (key-only SSH) is
the bulk path for a box that runs the GUI. This tool is kept for a box without
it (`v5webd --http-port off`, or a dev image that does not run it).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import socket
import subprocess
import sys
import time

import sshopts

HERE = os.path.dirname(os.path.abspath(__file__))
SERIAL_CMD = os.path.join(HERE, "serial_cmd.py")
DEFAULT_HOST = sshopts.HOST
# The device's LAN input chain allows DHCP, SSH, HTTP and ICMP only (S35lan), so
# an arbitrary high port is dropped silently and the connect just times out
# (measured 2026-11-12). 80 is admitted, and on a box that runs v5webd the GUI
# owns it - ADR-0029 made it the redirect, ADR-0039 made it the plane itself -
# so the probe below says so instead of hanging.
DEFAULT_PORT = 80
# The GUI publishes who owns :80 in two facts, because the answer depends on the
# mode: `web.transport` is "http" when the GUI is the cleartext plane (ADR-0039),
# `web.redirect` is "1" when it is the TLS plane plus a 308 on 80 (ADR-0029). A
# box that answers either cannot give the port to nc, and asking costs one line.
PORT_OWNER_CMD = ("{ grep -q '\"web.transport\":\"http\"' /run/v5/state.json || "
                  "grep -q '\"web.redirect\":\"1\"' /run/v5/state.json; } 2>/dev/null "
                  "&& echo GUI_OWNS_80 || echo GUI_FREE")
CHUNK = 1 << 16


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def send_stream(fp, sock, progress=None) -> tuple[int, str]:
    """Copy every byte of fp into sock; return (bytes, sha256)."""
    h = hashlib.sha256()
    total = 0
    while True:
        block = fp.read(CHUNK)
        if not block:
            break
        sock.sendall(block)
        h.update(block)
        total += len(block)
        if progress:
            progress(total)
    return total, h.hexdigest()


def connect(host: str, port: int, connect_timeout: float = 10.0,
            deadline_s: float = 0.0) -> socket.socket:
    """Connect, retrying until deadline_s has passed.

    The device-side listener is started over the console by an SSH kick, and a
    refusal 8 s later is not proof the port is closed: it is proof the listener
    was not listening *yet*.  Measured 2026-11-14, the first kick of a 13 MiB
    image came back ECONNREFUSED and the same command 20 s later worked, so the
    callers get a deadline instead of a single attempt.
    """
    deadline = time.time() + max(0.0, deadline_s)
    while True:
        try:
            return socket.create_connection((host, port), timeout=connect_timeout)
        except OSError:
            if time.time() >= deadline:
                raise
            time.sleep(0.5)


def push(host: str, port: int, local: str, connect_timeout: float = 10.0,
         send_timeout: float = 120.0, progress=None,
         connect_deadline: float = 0.0) -> tuple[int, str]:
    with open(local, "rb") as fp:
        sock = connect(host, port, connect_timeout, connect_deadline)
        with sock:
            sock.settimeout(send_timeout)
            return send_stream(fp, sock, progress)


def serial_cmd(text: str, wait: float = 6.0) -> str:
    out = subprocess.run([sys.executable, SERIAL_CMD, "--wait", str(wait), "-c", text],
                         capture_output=True, text=True, timeout=60 + wait)
    return out.stdout + out.stderr


def device_sha256(remote: str) -> str | None:
    # sync first.  A hash read through the page cache proves what the device
    # *intends* to store, not what is on the medium, and this tool exists to
    # fill a file that survives a state change.  Measured 2026-11-14: a 32 MiB
    # boot image written over ssh hashed correctly on the device and lost its
    # last 8 MiB to the mains socket's power cycle - LK then refused it on its
    # own size gate, which cost a cycle instead of a partition.
    # The verify line is typed at the same console as the kick, so it can be lost
    # the same way; a lost line used to surface as "device digest mismatch:
    # None" - a false accusation about the media. Three attempts, and silence
    # is reported as silence.
    #
    # The answer must be unmatchable by an echo. The typed command line comes
    # back on the same transcript, and with the old "sed s/^/V:/" prefix the
    # echo itself could be parsed as the answer - the tool then reported
    # "device digest mismatch: echo", a false accusation about the media
    # (2026-11-18, one drill). The digest is now wrapped VD<hex>DV by awk on
    # the device: the echoed command line carries "VD" $1 "DV" - quotes and a
    # space, never 64 hex digits - so only the executed pipeline can produce
    # the shape the parser accepts.
    for attempt in (1, 2, 3):
        out = serial_cmd("sync; sha256sum %s | awk '{print \"VD\" $1 \"DV\"}'" % remote,
                         wait=20.0)
        m = re.search(r"VD([0-9a-f]{64})DV", out)
        if m:
            return m.group(1)
        if attempt < 3:
            time.sleep(1.0)
    return None


def selftest() -> int:
    import tempfile
    import threading

    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, "blob.bin")
        payload = os.urandom(3 * CHUNK + 1234)
        with open(path, "wb") as fh:
            fh.write(payload)
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        srv.listen(1)
        port = srv.getsockname()[1]
        got = {}

        def accept() -> None:
            conn, _ = srv.accept()
            with conn:
                data = bytearray()
                while True:
                    block = conn.recv(CHUNK)
                    if not block:
                        break
                    data += block
                got["data"] = bytes(data)

        t = threading.Thread(target=accept, daemon=True)
        t.start()
        nbytes, digest = push("127.0.0.1", port, path)
        t.join(timeout=10)
        srv.close()
        assert nbytes == len(payload), (nbytes, len(payload))
        assert digest == hashlib.sha256(payload).hexdigest(), "digest mismatch"
        assert got.get("data") == payload, "payload mismatch"
        assert sha256_file(path) == digest, "file digest mismatch"
    print("devput selftest: OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--local", help="file to send")
    ap.add_argument("--remote", help="device path to fill, under /data")
    ap.add_argument("--host", default=DEFAULT_HOST)
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--kick", dest="kick", action="store_true", default=True,
                    help="start the device-side nc listener over the console")
    ap.add_argument("--no-kick", dest="kick", action="store_false")
    ap.add_argument("--verify", dest="verify", action="store_true", default=True,
                    help="compare the device-side sha256 when the transfer ends")
    ap.add_argument("--no-verify", dest="verify", action="store_false")
    ap.add_argument("--skip-if-match", action="store_true",
                    help="read the remote hash first; if it already equals the "
                         "local file, skip the kick and the transfer entirely")
    ap.add_argument("--wait", type=float, default=8.0,
                    help="seconds to wait for the listener before connecting")
    ap.add_argument("--connect-wait", type=float, default=15.0,
                    help="seconds to keep retrying the connect after that; a "
                         "refused connection is usually a listener that is not "
                         "up yet, not a closed port")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()

    if args.selftest:
        return selftest()
    if not args.local or not args.remote:
        ap.error("--local and --remote are required")
    if not args.remote.startswith("/data/"):
        ap.error("refusing to write outside /data: %s" % args.remote)

    want = sha256_file(args.local)
    size = os.path.getsize(args.local)
    print("send %s (%d B, sha256 %s)" % (args.local, size, want), flush=True)

    if args.skip_if_match:
        # A rerun after a failed session finds the image still staged from the
        # last attempt, and re-sending it only buys another kick - and the kick
        # was the top failure source of 2026-11-18 (three drills lost it while
        # the file sat finished on /data). Ask the box first: an equal hash
        # needs no listener at all, and the hash read is the same evidence the
        # verify step would produce. Silence is not a verdict, so it falls
        # through to the normal send; the transfer's own verify still decides.
        have = device_sha256(args.remote)
        if have == want:
            print("skip: %s already staged (%s)" % (args.remote, want[:8]), flush=True)
            return 0
        if have is not None:
            print("remote differs (%s != %s); sending" % (have[:8], want[:8]), flush=True)

    # busybox nc: listen once, write the stream to the path, exit at EOF.
    #
    # The kick is a line typed at a console, and a console can swallow one: on
    # 2026-11-18 three drills lost it ("actively refused" after the whole
    # connect window) while the same kick by hand came up in a second, and the
    # tool could not say why - it printed "listener up" without checking
    # anything and threw the console's answer away. So the kick now ASSERTS:
    # the compound command starts the listener and then asks the device
    # whether anything is listening on that port, and prints KICK_OK or
    # KICK_NO. The transcript is the evidence, the retry is driven by it, and a
    # failure carries it to the operator.
    cmd = None
    if args.kick and args.port == DEFAULT_PORT:
        # The GUI answers :80 in both modes, and its listener satisfies an
        # ss-based check even though nc never bound: ask the box whose port it
        # is before kicking, and name the tool that works.
        word = serial_cmd(PORT_OWNER_CMD, wait=4.0)
        if "GUI_OWNS_80" in word:
            raise SystemExit(
                "devput: the gateway GUI owns port %d (web.transport=http or "
                "web.redirect=1, ADR-0029/ADR-0039), so an nc listener cannot bind "
                "it. Use tools/devkit/push.py (key-only SSH), or move the GUI off "
                "the port with --listen." % args.port)
    if args.kick:
        # The listener check must name OUR process: ss alone would accept the
        # GUI's :80 and report KICK_OK while nc had already exited.
        cmd = ("(nc -l -p %d > %s; echo NCDONE) >/dev/null 2>&1 & sleep 1; "
               "ss -lnt 2>/dev/null | grep -q ':%d ' && ps 2>/dev/null | grep -q '[n]c -l' "
               "&& echo KICK_OK || echo KICK_NO"
               % (args.port, args.remote, args.port))

    started = time.time()
    last = [0.0]

    def progress(total: int) -> None:
        now = time.time()
        if now - last[0] >= 2.0:
            last[0] = now
            print("  %d/%d B" % (total, size), flush=True)

    last_kick = ""
    last_exc = None
    nbytes = digest = 0
    attempts = 3 if cmd is not None else 2
    for attempt in range(1, attempts + 1):
        if cmd is not None:
            last_kick = serial_cmd(cmd, wait=5.0)
            if "KICK_OK" not in last_kick:
                print("  the console did not confirm a listener (attempt %d/%d)"
                      % (attempt, attempts), flush=True)
                if "KICK_NO" not in last_kick:
                    # No answer at all: the line never reached a shell.
                    print("  no KICK_NO either - the kick itself was lost",
                          flush=True)
                time.sleep(1.0)
                continue
            time.sleep(min(args.wait, 2.0))
        else:
            print("trying %s:%d (no kick)" % (args.host, args.port), flush=True)
        try:
            nbytes, digest = push(args.host, args.port, args.local, progress=progress,
                                  connect_deadline=args.connect_wait)
            last_exc = None
            break
        except OSError as exc:
            last_exc = exc
            if attempt < attempts:
                print("  %s; sending the kick again" % exc, flush=True)
                time.sleep(2.0)
    # Two ways to get here without a transfer: every connect was refused, or every
    # kick went unconfirmed and no connect was ever tried.
    no_listener = last_exc is None and nbytes == 0
    if last_exc is not None or no_listener:
        if last_exc is not None:
            print("could not reach %s:%d (%s)" % (args.host, args.port, last_exc),
                  file=sys.stderr)
        else:
            print("the console never confirmed a listener on %s:%d"
                  % (args.host, args.port), file=sys.stderr)
        if last_kick.strip():
            print("last console transcript:\n%s" % last_kick.strip()[-400:],
                  file=sys.stderr)
        print("nothing was written. A refused connection usually means the "
              "listener never started: check the kick over the console, and "
              "remember the device's input chain allows only 80 and 22 - any "
              "other port is dropped silently rather than refused.",
              file=sys.stderr)
        return 5
    rate = nbytes / max(1e-6, time.time() - started)
    print("sent %d B in %.1f s (%.0f KiB/s)" % (nbytes, time.time() - started, rate / 1024),
          flush=True)
    if digest != want:
        print("local digest changed during the transfer", file=sys.stderr)
        return 3
    if args.verify:
        remote = device_sha256(args.remote)
        if remote != want:
            print("device digest mismatch: %s != %s" % (remote, want), file=sys.stderr)
            return 4
        print("device sha256 OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
