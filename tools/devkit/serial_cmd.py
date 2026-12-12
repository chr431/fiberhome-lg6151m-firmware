#!/usr/bin/env python3
"""serial_cmd.py - minimal stateless COM6 driver for the V5 lab device.

Runs one or more shell commands on the booted device and prints their output.
The BusyBox line editor emits ESC[6n and blocks until it gets a cursor
position reply, so this client answers it - once when it sees the query and
once proactively before typing, because a query emitted while the port was
closed is never seen and leaves the editor swallowing every later character. No broker, no daemon: the port is
opened for the duration of one call only.

usage:  serial_cmd.py -c "cmd1" -c "cmd2" [--wait 3.0] [--pace 0.006] [--port COM6]
"""
from __future__ import annotations

import argparse
import base64
import datetime
import pathlib
import re
import sys
import time

import serial

import serialio

ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
PROMPT_HINTS = ("# ", "$ ", "~ #")


def sanitize(text: str) -> str:
    return ANSI.sub("", text).replace("\r", "")


class Dev:
    def __init__(self, port: str, log: pathlib.Path, pace: float = serialio.DEFAULT_PACE):
        self.port = port
        self.pace = pace
        self.log = log
        self.log.parent.mkdir(parents=True, exist_ok=True)
        self.fh = log.open("ab")
        self.ser = serial.Serial(port, 921600, timeout=0.05, dsrdtr=False,
                                 rtscts=False, xonxoff=False)
        self.ser.dtr = True
        self.ser.rts = True

    def _write(self, data: bytes) -> None:
        self.ser.write(data)
        self.ser.flush()
        self.fh.write(data)
        self.fh.flush()

    def drain(self, seconds: float) -> str:
        end = time.time() + seconds
        buf = bytearray()
        while time.time() < end:
            chunk = self.ser.read(4096)
            if not chunk:
                continue
            self.fh.write(chunk)
            self.fh.flush()
            buf += chunk
            serialio.answer_cursor(self.ser, chunk, self._write)
        return sanitize(buf.decode("utf-8", "replace"))

    def send_break(self, seconds: float, key: str = "") -> str:
        """A real BREAK on the wire, then |key| if one is named.

        SysRq over serial needs the break and the command character in one
        sequence, which `-c` cannot express because it types a whole line. The
        break is the only way to reach LK's or the kernel's emergency path when
        nothing else answers (docs/runbooks/lk-raw-shell.md).
        """
        self.drain(0.2)
        self.ser.send_break(seconds)
        out = self.drain(0.3)
        if key:
            self._write(key.encode("utf-8"))
            out += self.drain(1.5)
        return out

    def send(self, text: str) -> None:
        for ch in text:
            self._write(ch.encode("utf-8"))
            time.sleep(self.pace)

    def run(self, cmd: str, wait: float = 3.0) -> str:
        marker = "M%s" % datetime.datetime.now().strftime("%H%M%S%f")[:11]
        self.drain(0.2)
        # Answer the cursor query before typing anything. The line editor emits
        # ESC[6n when it redraws its prompt and then blocks until a terminal
        # answers; if that query was emitted while no client had the port open,
        # nothing ever answers it and every typed character is swallowed - the
        # "the console lost my line" failure behind three lost staging kicks on
        # 2026-11-18. The reply is the same 8 bytes a real terminal sends, and an
        # editor that is not waiting has no query to match it to.
        self._write(serialio.CURSOR_REPLY)
        self.drain(0.15)
        self.send(cmd + "\r")
        out = []
        deadline = time.time() + wait
        tail = ""
        while time.time() < deadline:
            out.append(self.drain(0.15))
            tail = "".join(out)[-400:]
            if tail.count("# ") >= 2 and len(tail) > len(cmd) + 8:
                break
        self.send("echo %s=$?\r" % marker)
        end = time.time() + max(3.0, wait)
        while time.time() < end:
            out.append(self.drain(0.15))
            if "%s=" % marker in "".join(out):
                break
        text = "".join(out)
        return text

    def close(self) -> None:
        try:
            self.ser.close()
        finally:
            self.fh.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-c", "--cmd", action="append", default=[])
    ap.add_argument("--wait", type=float, default=3.0)
    ap.add_argument("--pace", type=float, default=serialio.DEFAULT_PACE)
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--tag", default="devsh")
    ap.add_argument("--capture", type=float, default=0.0,
                    help="only listen: drain the console for N seconds and print it")
    ap.add_argument("--ctrl-c", action="store_true",
                    help="send one Ctrl-C (0x03) and drain it before the commands; "
                         "breaks a `>` continuation left by a truncated line")
    ap.add_argument("--break-ms", type=float, default=0.0,
                    help="send a real BREAK of N milliseconds (and nothing else)")
    ap.add_argument("--break-key", default="",
                    help="with --break-ms: the character to send inside the break window")
    ap.add_argument("--run", action="append", default=[], help="remote script via sh")
    ap.add_argument("--put", action="append", default=[], metavar="LOCAL:REMOTE",
                    help="push a small file as base64 (never an image; use devput)")
    args = ap.parse_args()
    # The device speaks UTF-8; a Windows console is often GBK and would raise
    # UnicodeEncodeError in the middle of a command's output (measured: a
    # sysrq reset lost its tail that way). Replace, never crash.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(errors="replace")
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    log = pathlib.Path("_local/evidence/serial") / ("%s-%s.raw" % (stamp, args.tag))
    dev = Dev(args.port, log, pace=args.pace)
    try:
        banner = dev.drain(0.6)
        if banner.strip():
            print("[wake] " + banner.strip()[-200:])
        if args.break_ms > 0:
            # The break goes out on the wire, then the key (if any) inside the
            # kernel's 5 s window; a capture follows so the answer is on record.
            print("[break] %.0f ms%s on %s -> %s"
                  % (args.break_ms, (" then %r" % args.break_key) if args.break_key else "",
                     args.port, log))
            text = dev.send_break(args.break_ms / 1000.0, args.break_key)
            rest = dev.drain(args.capture if args.capture > 0 else 1.5)
            body = (text + rest).strip()
            print(body[-6000:] if body else "[break] nothing on the console")
            return 0
        if args.capture > 0:
            # A capture is a listen, not a command: the port is owned for N
            # seconds and every byte goes to the raw log as it arrives, so a
            # panic that resets the device is still on disk when it reboots.
            print("[capture] %gs on %s -> %s" % (args.capture, args.port, log))
            text = dev.drain(args.capture)
            body = text.strip()
            print(body[-6000:] if body else "[capture] nothing on the console")
            return 0
        if args.ctrl_c:
            # A truncated line leaves the shell at a `>` continuation, where the
            # next line is swallowed into the same command (measured 2026-12-12:
            # a probe and its marker both landed there). One Ctrl-C aborts the
            # line and brings the prompt back; no newline, so the shell does not
            # run an empty command.
            dev.send("\x03")
            text = dev.drain(0.5)
            print("[ctrl-c] " + (text.strip()[-200:] or "sent"))
        for cmd in args.cmd:
            print("$ " + cmd)
            print(dev.run(cmd, wait=args.wait).strip())
        for spec in args.put:
            local, remote = spec.split(":", 1)
            data = pathlib.Path(local).read_bytes()
            b64 = base64.b64encode(data).decode("ascii")
            dev.run("rm -f %s.b64" % remote, wait=2)
            for i in range(0, len(b64), 160):
                chunk = b64[i:i + 160]
                dev.run("printf %%s '%s' >> %s.b64" % (chunk, remote), wait=1.2)
            out = dev.run("base64 -d %s.b64 > %s && echo PUSHOK && wc -c < %s" % (remote, remote, remote), wait=3)
            print("[put] %s -> %s" % (local, remote))
            print(out.strip())
        for remote in args.run:
            print("$ sh " + remote)
            print(dev.run("sh %s" % remote, wait=args.wait).strip())
    finally:
        dev.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
