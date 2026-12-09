#!/usr/bin/env python3
"""serial_put.py - offset-addressed, verified serial upload of a large file.

Each chunk is decoded into a small staging file on the device and appended to
the target, then the device hashes exactly that chunk. Nothing depends on the
previous chunk, so a failed chunk is simply retried.

The console has no framing, so the only way to know a command finished is to
watch for a marker. The first version slept instead: eight commands per chunk
at 0.5-12 s each, roughly 30 s of dead time per 2 MiB chunk where the wire
carried 9 s of data. Measured 2026-11-18: 5.1 KiB/s, and a 256 KiB chunk
needed two attempts. Every wait here is now "read until the marker", and the
staging file is counted in lines rather than bytes so a blast that loses
characters still ends and can be measured (2026-11-18: a byte count left
head hungry, it ate the next command, and the tool hung instead of retrying).

The reader matters more than the blasting loop. A line-counting reader (head
-n) leaves the console hungry when a line is lost and then eats every following
command - measured 2026-11-18: five retries in a row disappeared into one
stuck head. A background reader is worse: two readers on one tty split the
stream, because the kernel gives each character to whichever reads first. So
the reader is a single foreground `cat`, ended by ^D (not in the base64
alphabet), and every attempt starts by clearing a leftover one.

Measured on the g16 boot image (loglevel=4, console quiet): a 256 KiB chunk in
one attempt at 20.8 KiB/s, and the full 15,994,880 B rootfs in 485 s (33 KiB/s),
sha256 equal at both ends. The console needed that cmdline change first - see
docs/access.md section 1 for the three things that had to be true together.

usage: serial_put.py --local f --remote /data/v5/f [--limit BYTES] [--chunk N]
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import os
import pathlib
import re
import sys
import time

import serial

import serialio

ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
LINE = 1000
# The console writes prompts into the same stream ("~ # 349878"), so every
# answer is asked for with a prefix: SHA=<hex>, S=<staged bytes>, T=<target bytes>.
SHA = re.compile(r"SHA=([0-9a-f]{64})")
SIZE_S = re.compile(r"\bS=(\d+)")
SIZE_T = re.compile(r"\bT=(\d+)")


class Link:
    def __init__(self, port: str, baud: int = 921600):
        self.ser = serial.Serial(port, baud, timeout=0.01, write_timeout=30)
        self.ser.dtr = True
        self.ser.rts = True

    def write(self, data: bytes) -> None:
        self.ser.write(data)
        self.ser.flush()

    def pump(self, seconds: float) -> bytes:
        end = time.time() + seconds
        buf = bytearray()
        while time.time() < end:
            chunk = self.ser.read(65536)
            if not chunk:
                continue
            serialio.answer_cursor(self.ser, chunk)
            buf += chunk
        return bytes(buf)

    def read_until(self, marker: bytes, timeout: float) -> bytes:
        """Read until the marker appears, or the deadline passes."""
        end = time.time() + timeout
        buf = bytearray()
        while time.time() < end:
            chunk = self.ser.read(65536)
            if not chunk:
                time.sleep(0.002)
                continue
            serialio.answer_cursor(self.ser, chunk)
            buf += chunk
            if marker in buf[-len(marker) - 96:]:
                return bytes(buf)
        return bytes(buf)

    def cmd(self, text: str, wait: float = 1.2) -> str:
        self.write(text.encode() + b"\r")
        return self.clean(self.pump(wait))

    def marked(self, text: str, marker: str, timeout: float) -> str:
        self.write(text.encode() + b"\r")
        return self.clean(self.read_until(marker.encode(), timeout))

    @staticmethod
    def clean(raw: bytes) -> str:
        return ANSI.sub("", raw.decode("utf-8", "replace")).replace("\r", "\n")

    def close(self) -> None:
        self.ser.close()


def parse_verify(text: str) -> tuple[str, int, int]:
    """The sha256 and the two byte counts out of an answer, or -1 for a gap."""
    sha = SHA.search(text)
    s = SIZE_S.search(text)
    t = SIZE_T.search(text)
    return (sha.group(1) if sha else "?",
            int(s.group(1)) if s else -1,
            int(t.group(1)) if t else -1)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--local", required=True)
    ap.add_argument("--remote", required=True)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--chunk", type=int, default=2097152)
    ap.add_argument("--pace-ms", type=int, default=0,
                    help="sleep this long after every 4096-byte write; the link has no "
                         "flow control, so a full-speed blast drops characters "
                         "(observed 2026-11-10: 349878/349878 for 256 KiB, short by ~800 B at 2 MiB)")
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--rtscts", action="store_true",
                    help="use hardware flow control; the device needs 'stty crtscts' on "
                         "the console tty first, and a hang means the cable has no CTS")
    ap.add_argument("--debug", action="store_true", help="print each answer the console gave")
    ap.add_argument("--baud", type=int, default=921600,
                    help="console rate; drop to 115200 when the link drops bytes")
    args = ap.parse_args()

    data = pathlib.Path(args.local).read_bytes()
    if args.limit:
        data = data[:args.limit]
    total = len(data)
    link = Link(args.port, args.baud)
    if args.rtscts:
        link.ser.rtscts = True
    t0 = time.time()
    stage = "/data/v5/stage-chunk.bin"
    stage_b64 = "/data/v5/stage-chunk.b64"
    marker = "M%d" % (os.getpid() & 0xFFFF)
    # The shell is asked for 'echo "M"<digits>': the echoed command line then
    # reads  M"1234 , which does not contain the marker, so a console with echo
    # still on cannot end a read early. Every command below uses `echo "M"<n>`.
    say = 'echo "M"%d' % (os.getpid() & 0xFFFF)
    try:
        link.pump(0.3)
        link.marked("stty -echo; %s" % say, marker, 2.0)
        link.marked("rm -f %s %s" % (stage, stage_b64), marker, 2.0)
        link.marked("rm -f %s" % args.remote, marker, 2.0)
        done = 0
        while done < total:
            n = min(args.chunk, total - done)
            piece = data[done:done + n]
            want = hashlib.sha256(piece).hexdigest()
            payload = base64.b64encode(piece)
            blob = b"".join(payload[i:i + LINE] + b"\n" for i in range(0, len(payload), LINE))
            ok = False
            for attempt in range(1, 6):
                # Clear a reader left behind by the previous attempt: a foreground head
                # that is still hungry eats this attempt's commands and every retry
                # after it (measured 2026-11-18: five attempts swallowed whole).
                link.write(b"\x03")
                link.pump(0.2)
                link.marked("rm -f %s %s; pkill -f 'cat >' 2>/dev/null; stty -echo"
                            % (stage, stage_b64), marker, 3.0)
                # Start the reader in the *background* and wait until it is provably
                # alive before the first byte. A foreground head still has the shell's
                # fork window in front of it, and whatever arrives in that window is
                # eaten by the shell or dropped by the tty - measured 2026-11-18: a
                # fixed ~529 bytes off the front of every blast, on a console that was
                # otherwise completely quiet.
                # A *background* reader competes with the shell for the same tty and the
                # kernel hands each character to whichever reads first - measured
                # 2026-11-18: two readers split the stream down the middle. So the reader
                # stays in the foreground, and the count is asked for with a cushion of
                # blank lines at the end: a few lost lines then still end the read
                # instead of leaving head hungry for a byte that never comes.
                # A single foreground reader, ended by EOF (^D) rather than a line count:
                # ^D is not in the base64 alphabet, so it cannot occur in the payload,
                # and a lost line no longer leaves the reader waiting for a byte that
                # never comes.
                link.write(("cat > %s" % stage_b64).encode() + b"\r")
                link.pump(0.15)
                mv = memoryview(blob)
                for i in range(0, len(blob), 4096):
                    link.write(bytes(mv[i:i + 4096]))
                    if args.pace_ms:
                        time.sleep(args.pace_ms / 1000.0)
                    elif (i // 4096) % 16 == 15:
                        link.pump(0.002)
                link.write(b"\x04")
                staged_answer = link.marked('echo "S=$(wc -c < %s)"; %s' % (stage_b64, say),
                                            marker, 20.0)
                if args.debug:
                    print("  staged answer: %r" % staged_answer[-300:], flush=True)
                _, staged, _ = parse_verify(staged_answer)
                if staged != len(blob):
                    print("  b64 %d/%d bytes" % (staged, len(blob)), flush=True)
                    continue
                # One round trip: decode, hash the piece, append it, prove the
                # target grew, then say so.
                answer = link.marked(
                    'base64 -d %s > %s; echo "SHA=$(sha256sum %s | cut -c1-64)"; '
                    'echo "S=$(wc -c < %s)"; cat %s >> %s; echo "T=$(wc -c < %s)"; %s'
                    % (stage_b64, stage, stage, stage, stage, args.remote, args.remote, say),
                    marker, 120.0)
                if args.debug:
                    print("  verify answer: %r" % answer[-300:], flush=True)
                got, _staged, grown = parse_verify(answer)
                if got != want:
                    print("  decode %s (want %s)" % (got[:12], want[:12]), flush=True)
                    continue
                ok = grown == done + n
                print("  %d/%d KiB attempt %d %s  %.1f KiB/s" % (
                    (done + n) // 1024, total // 1024, attempt,
                    "OK" if ok else "MISMATCH",
                    (done + n) / max(0.001, time.time() - t0) / 1024), flush=True)
                if ok:
                    break
            if not ok:
                print("chunk at %d keeps failing" % done, file=sys.stderr)
                return 2
            done += n
        link.marked("rm -f %s %s" % (stage, stage_b64), marker, 2.0)
        link.marked("stty echo", marker, 2.0)
        out = link.marked("sha256sum %s; %s" % (args.remote, say), marker, 60.0)
        m = re.search(r"\b([0-9a-f]{64})\b", out)
        print("final %s" % (m.group(1) if m else "?"))
        print("want  %s" % hashlib.sha256(data).hexdigest())
        return 0
    finally:
        link.close()


if __name__ == "__main__":
    sys.exit(main())
