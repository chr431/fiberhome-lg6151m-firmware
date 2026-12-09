#!/usr/bin/env python3
"""serial_flash.py - write a signed 32 MiB boot image to p25 and prove it.

Why this exists: on 2026-11-10 a partial write left stale bytes in the tail of
p25, the whole-partition hash no longer matched the signed image, LK rejected
slot A and the device fell back to the vendor slot. This tool never reboots
until "sha256sum /dev/mmcblk0p25" equals the local image hash.

It writes only the non-zero prefix of the image (the rest of a signed image is
padding) and then zeroes the remainder of the partition, so the result is
byte-identical to the signed file.

The write needs --yes and holds the device lock: a boot partition is the one
write this console path can make, and it gets the same gate every other writer
in this directory already had (2026-11-21 audit: the TOOLS.tsv row claimed
"--yes" the code never asked for).

usage:
  serial_flash.py --image _local/build/p1-sgmii3/boot-sgmii3.img --yes [--reboot]
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import pathlib
import re
import subprocess
import sys
import time

import serialio

ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
LINE = 1000
PART = 33554432
LOCK = pathlib.Path(__file__).resolve().parents[2] / "tools" / "devkit" / "device_lock.py"


def image_shape(data: bytes) -> tuple[int, int, int]:
    """(non-zero prefix bytes, prefix KiB, tail KiB to zero) for a 32 MiB image.

    The writer sends only the non-zero prefix and zeroes the rest, so this
    arithmetic decides what goes on the wire; pure and host-tested (audit
    W7b's test gap), instead of only being proved by a real flash.
    """
    prefix = len(data.rstrip(b"\x00"))
    prefix_kb = (prefix + 1023) // 1024
    return prefix, prefix_kb, PART // 1024 - prefix_kb


class Link:
    def __init__(self, port: str):
        # Lazy: unit tests import this module for the argument gate and do not
        # need pyserial (the lk_console convention for the same reason).
        import serial

        self.ser = serial.Serial(port, 921600, timeout=0.02)
        self.ser.dtr = True
        self.ser.rts = True

    def write(self, data: bytes):
        self.ser.write(data)
        self.ser.flush()

    def pump(self, seconds: float) -> bytes:
        end = time.time() + seconds
        got = bytearray()
        while time.time() < end:
            chunk = self.ser.read(65536)
            if not chunk:
                continue
            serialio.answer_cursor(self.ser, chunk)
            got += chunk
        return bytes(got)

    def cmd(self, text: str, wait: float = 1.5) -> str:
        self.write(text.encode() + b"\r")
        return ANSI.sub("", self.pump(wait).decode("utf-8", "replace")).replace("\r", "\n")

    def close(self):
        self.ser.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", required=True)
    ap.add_argument("--remote", default="/data/v5/update/flash.img")
    ap.add_argument("--chunk", type=int, default=2097152)
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--reboot", action="store_true")
    ap.add_argument("--staged", action="store_true",
                    help="--remote already holds this image (staged over TCP, or left from "
                         "an earlier session): verify it and write p25, never stage a byte")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--yes", action="store_true",
                    help="write p25 (a boot partition) after the staged hash proves out")
    ap.add_argument("--owner", default="serial_flash",
                    help="device-lock owner while the partition is being written")
    args = ap.parse_args()

    data = pathlib.Path(args.image).read_bytes()
    if len(data) != PART:
        print("image is not 32 MiB: %d" % len(data), file=sys.stderr)
        return 2
    want = hashlib.sha256(data).hexdigest()
    prefix, prefix_kb, tail_kb = image_shape(data)
    print("image %s sha256=%s" % (args.image, want))
    print("non-zero prefix %d bytes (%d KiB), tail to zero %d KiB" % (prefix, prefix_kb, tail_kb))
    if args.dry_run:
        return 0
    if not args.yes:
        print("this writes /dev/mmcblk0p25: pass --yes (dry-run needs no --yes)",
              file=sys.stderr)
        return 2

    lock = subprocess.run([sys.executable, str(LOCK), "acquire",
                           "--owner", args.owner, "--purpose", "p25 console flash"],
                          capture_output=True, text=True)
    if lock.returncode != 0:
        print("device lock refused: %s" % (lock.stdout + lock.stderr).strip(), file=sys.stderr)
        return 2
    print("device lock held by %s" % args.owner)

    link = Link(args.port)
    try:
        link.pump(0.4)
        link.cmd("stty -echo 2>/dev/null; echo PREP", 1.2)
        if args.staged:
            # The console cannot carry 32 MiB (access.md section 1), so an image that is
            # already on the device - pushed over TCP, or left by an earlier session - is
            # the normal case, not the exception. What still has to be true is that the
            # file *is* this image: a stale stage is the one way this path can lie.
            out = link.cmd("sync; sha256sum %s" % args.remote, 20.0)
            m = re.search(r"\b([0-9a-f]{64})\b", out)
            print("staged %s sha256=%s" % (args.remote, m.group(1) if m else "?"))
            if not m or m.group(1) != want:
                print("STALE_STAGED_IMAGE: the device's %s is not this image" % args.remote,
                      file=sys.stderr)
                return 5
        else:
            link.cmd("rm -f %s %s.b64 %s.bin" % (args.remote, args.remote, args.remote), 1.0)
        limit = prefix_kb * 1024
        done = limit if args.staged else 0
        t0 = time.time()
        while done < limit:
            n = min(args.chunk, limit - done)
            piece = data[done:done + n]
            want_c = hashlib.sha256(piece).hexdigest()
            payload = base64.b64encode(piece)
            blob = b"".join(payload[i:i + LINE] + b"\n" for i in range(0, len(payload), LINE))
            ok = False
            for attempt in range(1, 6):
                link.cmd("rm -f %s.b64 %s.bin" % (args.remote, args.remote), 0.8)
                link.write(("head -c %d > %s.b64" % (len(blob), args.remote)).encode() + b"\r")
                link.pump(0.5)
                mv = memoryview(blob)
                for i in range(0, len(blob), 4096):
                    link.write(bytes(mv[i:i + 4096]))
                    if (i // 4096) % 16 == 15:
                        link.pump(0.004)
                time.sleep(0.3)
                if b"# " not in link.pump(0.7)[-64:]:
                    link.write(b"\x03")
                    link.pump(0.3)
                link.cmd("base64 -d %s.b64 > %s.bin" % (args.remote, args.remote), 3.0)
                link.cmd("dd if=%s.bin of=%s bs=1024 seek=%d conv=notrunc 2>/dev/null"
                         % (args.remote, args.remote, done // 1024), 3.0)
                if done == 0 and n == limit:
                    out = link.cmd("sha256sum %s" % args.remote, 5.0)
                else:
                    out = link.cmd("dd if=%s bs=1024 skip=%d count=%d 2>/dev/null | sha256sum"
                                   % (args.remote, done // 1024, max(1, n // 1024)), 5.0)
                m = re.search(r"\b([0-9a-f]{64})\b", out)
                ok = bool(m) and m.group(1) == want_c
                print("  stage %d/%d KiB attempt %d %s %.1f KiB/s"
                      % ((done + n) // 1024, limit // 1024, attempt, "OK" if ok else "MISMATCH",
                         (done + n) / max(1e-3, time.time() - t0) / 1024), flush=True)
                if ok:
                    break
            if not ok:
                print("staging failed at %d" % done, file=sys.stderr)
                return 3
            done += n
        print("writing p25 ...", flush=True)
        link.cmd("dd if=%s of=/dev/mmcblk0p25 bs=1024 conv=notrunc 2>&1 | tail -1" % args.remote, 25.0)
        if tail_kb > 0:
            print("zeroing %d KiB tail ..." % tail_kb, flush=True)
            link.cmd("dd if=/dev/zero of=/dev/mmcblk0p25 bs=1024 seek=%d count=%d conv=notrunc 2>&1 | tail -1"
                     % (prefix_kb, tail_kb), 30.0)
        out = link.cmd("sync; sha256sum /dev/mmcblk0p25", 30.0)
        m = re.search(r"\b([0-9a-f]{64})\b", out)
        got = m.group(1) if m else "?"
        print("p25 sha256=%s" % got)
        if got != want:
            print("MISMATCH: not rebooting (p25 != signed image)", file=sys.stderr)
            return 4
        print("P25_VERIFIED %s" % got)
        if args.reboot:
            link.cmd("reboot -f", 3.0)
            print("reboot issued")
        return 0
    finally:
        link.close()
        subprocess.run([sys.executable, str(LOCK), "release",
                        "--owner", args.owner], capture_output=True, text=True)
        print("device lock released")


if __name__ == "__main__":
    sys.exit(main())
