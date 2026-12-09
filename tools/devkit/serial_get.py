#!/usr/bin/env python3
"""serial_get.py - pull a byte range from a device block device over COM6.

Short commands only: the BusyBox line editor truncates long lines, so the
device gets a helper function and one compact command per chunk.

usage: serial_get.py --dev /dev/mmcblk0p38 --size 1048576 --out out.bin
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import pathlib
import re
import sys
import time

import serial

import serialio

ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/="


def parse_chunk(text: str, idx: int) -> tuple[bytes, str] | None:
    """The chunk's bytes and the device's sha256, or None when the framing is gone.

    The console has no framing of its own: SS<idx> opens the payload and
    EE<idx><sha> closes it. Pure so the shape is host-tested instead of first on
    a 32 MiB read (audit W7b's test gap).
    """
    head = "\nSS%d\n" % idx
    tail = "\nEE%d" % idx
    if head not in text or tail not in text:
        return None
    body = text.split(head, 1)[1].split(tail, 1)[0]
    # base64 -w0 emits one line. Take the longest line that is pure base64
    # rather than filtering characters across the whole region: a prompt word
    # such as "echo" is itself valid base64 and would be spliced into the blob
    # (the retry path in particular leaves prompt text here).
    best = ""
    for line in body.splitlines():
        line = line.strip()
        if line and all(ch in B64 for ch in line) and len(line) >= len(best):
            best = line
    blob = base64.b64decode(best + "=" * (-len(best) % 4))
    rest = text.split(tail, 1)[1].split()
    return blob, (rest[0].strip() if rest else "")


class Link:
    def __init__(self, port: str, pace: float = serialio.DEFAULT_PACE):
        self.ser = serial.Serial(port, 921600, timeout=0.02)
        self.ser.dtr = True
        self.ser.rts = True
        self.pace = pace

    def send(self, text: str) -> None:
        for ch in text:
            self.ser.write(ch.encode())
            time.sleep(self.pace)
        self.ser.flush()

    def read_until(self, needle: bytes, timeout: float) -> bytes:
        buf = bytearray()
        end = time.time() + timeout
        while time.time() < end:
            chunk = self.ser.read(65536)
            if not chunk:
                continue
            serialio.answer_cursor(self.ser, chunk)
            buf += chunk
            if needle in buf:
                break
        return bytes(buf)

    def close(self) -> None:
        self.ser.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dev", default="/dev/mmcblk0p38")
    ap.add_argument("--size", type=int, default=1048576)
    ap.add_argument("--skip-kb", type=int, default=0)
    ap.add_argument("--out", required=True)
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--chunk", type=int, default=131072)
    args = ap.parse_args()

    out = pathlib.Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    if out.exists():
        out.unlink()
    link = Link(args.port)
    done = 0
    t0 = time.time()
    try:
        link.send("\r")
        link.read_until(b"# ", 4.0)
        link.send("f() { dd if=%s bs=1024 skip=$1 count=$2 2>/dev/null; }; echo FNOK$((1))\r" % args.dev)
        link.read_until(b"FNOK1", 6.0)
        idx = 0
        while done < args.size:
            n = min(args.chunk, args.size - done)
            skip_kb = args.skip_kb + done // 1024
            text = ""
            for attempt in range(3):
                idx += 1
                cmd = ("echo SS$((%d)); f %d %d | base64 -w0; echo; "
                       "echo EE$((%d))$(f %d %d | sha256sum | cut -d' ' -f1)"
                       % (idx, skip_kb, n // 1024, idx, skip_kb, n // 1024))
                link.send(cmd + "\r")
                data = link.read_until(("EE%d" % idx).encode(), 90.0 + n / 900.0)
                text = ANSI.sub("", data.decode("utf-8", "replace")).replace("\r", "\n")
                if ("\nSS%d\n" % idx) in text and ("\nEE%d" % idx) in text:
                    break
                print("  retry chunk %d (attempt %d)" % (done, attempt + 1), file=sys.stderr)
                text = ""
            parsed = parse_chunk(text, idx)
            if parsed is None:
                print("chunk failed at offset %d" % done, file=sys.stderr)
                return 2
            blob, want = parsed
            if len(blob) != n or hashlib.sha256(blob).hexdigest() != want:
                print("mismatch at %d: len=%d want_len=%d" % (done, len(blob), n), file=sys.stderr)
                return 3
            with out.open("ab") as fh:
                fh.write(blob)
            done += n
            print("  %d/%d KiB  %.1f KiB/s" % (done // 1024, args.size // 1024,
                                               done / max(0.001, time.time() - t0) / 1024), flush=True)
    finally:
        link.close()
    print("done: %s %d bytes sha256=%s" % (out, out.stat().st_size,
                                           hashlib.sha256(out.read_bytes()).hexdigest()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
