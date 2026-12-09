import argparse
import datetime
import os
import pathlib
import re
import serial
import sys
import time

import serialio


def main() -> None:
    ap = argparse.ArgumentParser(
        description=(
            "Wait for the device to (re)boot after a power cycle, then quiesce "
            "the NICs immediately and report whether userspace is healthy."
        )
    )
    ap.add_argument(
        "port",
        nargs="?",
        default=os.environ.get("LG_SERIAL", "COM6"),
        help="serial port (default: $LG_SERIAL or COM6)",
    )
    args = ap.parse_args()

    ser = serial.Serial(args.port, 921600, timeout=0.05)
    ser.dtr = True
    ser.rts = True
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    log = pathlib.Path("_local/evidence/serial/%s-powercycle.raw" % stamp)
    fh = log.open("wb")

    def pump(sec):
        end = time.time() + sec
        buf = bytearray()
        while time.time() < end:
            c = ser.read(65536)
            if c:
                serialio.answer_cursor(ser, c)
                fh.write(c)
                fh.flush()
                buf += c
        return bytes(buf)

    def send(t, pacing=serialio.DEFAULT_PACE):
        serialio.send_paced(ser, t, pacing)
        ser.write(b"\r")

    print("waiting for boot (up to 240s)...")
    t0 = time.time()
    acc = bytearray()
    booted = False
    while time.time() - t0 < 240:
        c = pump(0.5)
        acc += c
        txt = re.sub(rb"\x1b\[[0-9;?]*[A-Za-z]", b"", bytes(acc[-200000:])).decode("utf-8", "replace")
        # rcS writes V5_ROOTFS_READY straight to /dev/console (rootfs/etc/init.d/rcS:
        # "printf 'V5_ROOTFS_READY\n' > /dev/console"), so it is on the wire whether or
        # not the kernel console is quiet. The other two came from alpha.7's initramfs
        # and from v5netd before it was renamed; keep them for an older image, do not
        # rely on them. Measured 2026-11-18: "=== v5 boot" is a *log* line
        # (>> "$V5_LOG"), never a console line, and a healthy boot reported
        # "boot marker seen: False" for a whole day because of it.
        if "V5_ROOTFS_READY" in txt or "V5_BOOT_DONE" in txt or "netup:" in txt:
            booted = True
            break
    print("boot marker seen:", booted, "after %.0fs" % (time.time() - t0))
    time.sleep(1.0)
    send("ip link set eth0 down; ip link set eth1 down; echo QUIET")
    print(pump(4).decode("utf-8", "replace")[-300:])
    send("echo HEALTHY; ls / >/dev/null && echo LS_OK")
    print(pump(5).decode("utf-8", "replace")[-400:])
    fh.close()
    ser.close()


if __name__ == "__main__":
    main()
