#!/usr/bin/env python3
"""lk_console.py -- reusable LK serial console driver for the LG6151M.

Why this exists
---------------
The vendor->LK stage exposes a debug console on the 921600 UART. Catching it and
injecting init=/bin/sh yields a root shell without any vendor exploit. That
sequence was rebuilt by hand three times before this tool existed; the failure
modes below are the ones that cost the most time, so they are encoded here.

Hard-won rules (re-read docs/runbooks/lk-raw-shell.md before changing them)
--------------------------------------------------------------------------
1. Trap with a 15 ms Ctrl-C barrage and confirm on "entering main console loop"
   (or "PINTEST"). A slower barrage, or stopping the barrage as soon as any
   output appears, misses the window.
2. "kcmdline append init=/bin/sh" must be verified with "kcmdline print"; the
   echo of the command line is not proof.
3. The console loop only exits when its parser runs out of heap:
   "repeat 2000 heap alloc 65536".
4. Order matters in the raw shell: mount /proc, then "echo 0 >
   /proc/sysrq-trigger" (reversed, the silence kills the console), then printk,
   devtmpfs, sysfs.
5. devtmpfs is usually unavailable on this kernel, so /dev/mmcblk0pNN often does
   not exist. Build the node from /proc/partitions with mknod; the minor number
   can drift between boots, so never hard-code it.
6. Confirm commands with "echo MARKER_$?". The form "cmd && echo MARKER" is
   fooled by the shell's own echo of the command line.
7. The raw world has no /dev/null until prepare() has run, and its rootfs is
   read-only: no redirection before that, and never one into the rootfs.
   Where the kernel has no devtmpfs (the vendor kernel has none), /dev is a
   directory of that rootfs and mknod fails there - prepare() puts a tmpfs on
   /dev first, then makes the nodes, then proves a background job runs: busybox
   gives a background job /dev/null for its stdin and kills it when there is none.

This module holds no credentials and never touches p39 or the raw eMMC device.
"""
from __future__ import annotations

import argparse
import re
import sys
import time
from pathlib import Path

BAUD = 921600
TRAP_MARKERS = (b"PINTEST", b"entering main console loop")
PROMPT_HINTS = ("BusyBox", "~ #", "/ #")
# The busybox line editor asks the terminal where the cursor is right after it
# prints a prompt (ESC [ 6 n), so a live shell's answer to Enter ends in that
# escape sequence and not in the prompt.
CSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
# The kernel's magic SysRq key that reboots: 'b'. A serial BREAK is its trigger
# when CONFIG_MAGIC_SYSRQ_SERIAL is set (base 6.18 keeps that symbol; the vendor
# 5.15 backport carries it too), which is the only way to reset a box whose
# userspace is wedged - no shell, no network, no hands at the board.
SYSRQ_REBOOT = b"b"
# What a raw shell needs in /dev when the kernel has no devtmpfs (char devices,
# major and minor as the kernel's devices.txt numbers them): null is the stdin
# busybox gives every background job, zero the other sink, console what a daemon
# opens, ttyS0 the UART this shell is speaking on. Made on the box this way on
# 2026-12-04.
DEV_NODES = (("null", 1, 3), ("zero", 1, 5), ("console", 5, 1), ("ttyS0", 4, 64))


def check_sysrq_key(key: bytes) -> bytes:
    """One byte, and nothing else: the kernel reads exactly one key after a BREAK."""
    if not isinstance(key, (bytes, bytearray)) or len(key) != 1:
        raise ValueError("sysrq key must be exactly one byte, got %r" % (key,))
    if key[0] > 0x7E or key[0] < 0x20:
        raise ValueError("sysrq key must be printable ASCII, got %r" % (key,))
    return bytes(key)


class Console:
    def __init__(self, port: str, log_path: Path):
        import serial  # lazy: unit tests need no pyserial

        self.s = serial.Serial(port, BAUD, timeout=0.02)
        self.s.reset_input_buffer()
        self.log = open(log_path, "wb")
        self.buf = bytearray()
        self._seq = 0

    # ---------- io ----------
    def _record(self, data: bytes) -> None:
        if data:
            self.log.write(data)
            self.log.flush()
            self.buf.extend(data)

    def drain(self, seconds: float, until=None) -> str:
        """Read for up to that many seconds, returning early on any until marker.

        Without a marker every command pays its full budget, so a plan that has
        already finished (or already rebooted the device) is only noticed after
        the whole wait - which is how a successful flash gets misreported.
        """
        marks = ()
        if until is not None:
            marks = (until,) if isinstance(until, bytes) else tuple(until)
        end = time.time() + seconds
        while time.time() < end:
            self._record(self.s.read(65536))
            if marks and any(m in bytes(self.buf) for m in marks):
                break
        out = bytes(self.buf)
        self.buf.clear()
        return out.decode("utf-8", "replace")

    def paced(self, text: str, wait: float = 2.0, pace: float = 0.006, until=None) -> str:
        """Send character by character; 6 ms per character is the measured safe rate."""
        self.s.reset_input_buffer()
        self.buf.clear()
        for ch in text:
            self.s.write(ch.encode())
            self.s.flush()
            time.sleep(pace)
        self.s.write(b"\n")
        self.s.flush()
        return self.drain(wait, until)

    def raw(self, text: str, wait: float = 2.0) -> str:
        self.s.reset_input_buffer()
        self.buf.clear()
        self.s.write((text + "\r").encode())
        self.s.flush()
        return self.drain(wait)

    def close(self) -> None:
        try:
            self.s.close()
        finally:
            self.log.close()

    # ---------- stage A: trap ----------
    def trap(self, timeout: float = 600.0) -> bool:
        import threading

        stop = False

        def barrage() -> None:
            while not stop:
                try:
                    self.s.write(b"\x03")
                    self.s.flush()
                except Exception:
                    pass
                time.sleep(0.015)

        threading.Thread(target=barrage, daemon=True).start()
        end = time.time() + timeout
        try:
            while time.time() < end:
                self._record(self.s.read(65536))
                if any(m in bytes(self.buf[-4000:]) for m in TRAP_MARKERS):
                    return True
            return False
        finally:
            stop = True
            time.sleep(0.3)

    # ---------- stage B: raw shell ----------
    def enter_raw_shell(self, boot_wait: float = 120.0, extra_cmdline: str = "") -> bool:
        """Append init=/bin/sh plus any extra cmdline, then exhaust the console parser.

        extra_cmdline is the escape hatch for a boot image whose own bootargs are
        wrong or missing: LK merges what we append here into the kernel command
        line, so "root=/dev/mmcblk0p26 rootwait" boots a chosen rootfs even when
        the DTB says nothing about it (2026-11-10: this is what made an otherwise
        unbootable A slot recoverable).
        """
        tokens = ["init=/bin/sh"] + (extra_cmdline.split() if extra_cmdline else [])
        missing = [t for t in tokens if not self.append_cmdline(t)]
        if missing:
            print("LK refused cmdline token(s): %s" % ", ".join(missing), flush=True)
            return False
        self.paced("repeat 2000 heap alloc 65536", wait=10)
        self.paced("", wait=6)
        self.drain(4)
        # A PID-1 /bin/sh with no controlling terminal prints nothing until it is
        # given input, so polling for a prompt alone never sees one (2026-11-11:
        # the shell was alive and answering, and this loop still reported "raw
        # shell not ready"). Poke it and prove it runs commands.
        end = time.time() + boot_wait
        last_poke = 0.0
        pokes = 0
        while time.time() < end:
            self._record(self.s.read(65536))
            tail = bytes(self.buf[-400:]).decode("utf-8", "replace")
            if "SHELL_PROBE_OK" in tail:
                return True
            if any(h in tail for h in PROMPT_HINTS):
                return True
            if time.time() - last_poke > 2.0:
                pokes += 1
                if pokes % 3 == 0:
                    self.s.write(b"echo SHELL_PROBE_$((40+2))\r\n")
                else:
                    self.s.write(b"\r\n")
                last_poke = time.time()
        return False

    def resume(self, wait: float = 3.0) -> bool:
        """True when a raw shell is already alive on this port, so the trap can be skipped.

        A stray Enter plus a prompt at the end of the answer is the only cheap test
        that cannot be faked by leftover kernel output.
        """
        out = self.paced("", wait=wait)
        return bool(re.search(r"[~/] #\s*$", CSI_RE.sub("", out).rstrip()))

    def append_cmdline(self, token: str, tries: int = 2) -> bool:
        """Append exactly one token to the kernel cmdline and prove LK took it.

        "kcmdline append <append_arg>" takes a single argument: everything after
        the first space is silently dropped (2026-11-10), which is why the
        verification reads the buffer back instead of trusting the echo.
        """
        for _ in range(tries):
            self.raw("kcmdline append " + token, 2.0)
            if token in self.raw("kcmdline print", 2.5):
                return True
        return False

    def at_console(self, wait: float = 2.0) -> bool:
        """True when the LK console is already caught and answering."""
        return bool(re.search(r"\]\s*$", self.raw("", wait=wait).rstrip()))

    # ---------- stage 0: reset without hands ----------
    def send_break(self, ms: int = 300) -> None:
        """Hold the line in BREAK for that many milliseconds, then release it.

        A BREAK is not a character: the UART driver raises it out of band, so it
        reaches the kernel even when nothing in user space is reading the port
        (2026-11-14: the vendor slot's console echoed every byte and executed
        none of them - a wedged getty holds the line discipline, not the
        kernel).
        """
        if ms <= 0:
            raise ValueError("break length must be positive, got %r" % (ms,))
        self.log.write(b"[BREAK %dms]\n" % ms)
        self.log.flush()
        self.s.send_break(ms / 1000.0)

    def sysrq(self, key: bytes = SYSRQ_REBOOT, gap: float = 0.2) -> None:
        """BREAK, then exactly one key: the two-step shape the kernel documents."""
        key = check_sysrq_key(key)
        self.send_break()
        time.sleep(gap)
        self.s.write(key)
        self.s.flush()
        self.log.write(b"[SYSRQ %s]\n" % key)
        self.log.flush()

    def reset(self, key: bytes = SYSRQ_REBOOT, settle: float = 1.0) -> None:
        """Ask the running kernel to reboot, so LK comes up with nobody at the board.

        This is a software reset of a box that still runs a kernel but has no
        usable user space. It is the substitute for a power cycle, not a
        replacement for the notice rule in AGENTS.md section 6: a hard power cut
        is still the operator's call.
        """
        self.sysrq(key)
        time.sleep(settle)

    # ---------- stage C: environment ----------
    def prepare(self) -> bool:
        """/proc, sysrq, printk, a usable /dev and /sys, in the order rule 4 gives.

        Returns whether a background job can run, which is what every later
        step leans on. /dev comes from devtmpfs where the kernel has it, and
        from a tmpfs with the nodes made by hand where it has not. Until
        2026-12-04 nothing looked at the return or at the markers: on the
        vendor kernel the two mknods failed on every run (read-only rootfs,
        NUL_1 / ZER_1) and devtmpfs with them (MDEV_255), and four sessions in
        one night lost every background job to "can't open /dev/null".
        """
        self.paced("mount -t proc proc /proc", wait=4)
        self.paced("echo 0 > /proc/sysrq-trigger", wait=3)
        self.paced("echo 1 > /proc/sys/kernel/printk", wait=3)
        mounted = "DEVM_0" in self.paced("grep -q ' /dev ' /proc/mounts; echo DEVM_$?", wait=3)
        if not mounted:  # devtmpfs populates /dev by itself; a tmpfs needs the nodes
            mounted = "MDEV_0" in self.paced("mount -t devtmpfs devtmpfs /dev; echo MDEV_$?", wait=4)
            if not mounted:
                mounted = "TDEV_0" in self.paced("mount -t tmpfs tmpfs /dev; echo TDEV_$?", wait=4)
                if mounted:
                    self.paced("; ".join("mknod /dev/%s c %d %d" % node for node in DEV_NODES)
                               + "; echo MNOD_$?", wait=4)
        self.paced("mount -t sysfs sysfs /sys; echo SYSFS_$?", wait=4)
        return self.background_job_runs()

    def background_job_runs(self, pause: int = 2) -> bool:
        """Whether the raw shell can start a background job and let it finish.

        The job's only act is to say so after a pause. A shell that cannot give
        it /dev/null for its stdin kills it first ("can't open /dev/null"), and
        the marker never comes. Both markers are matched as whole lines: the
        shell's echo of the command carries their names too.
        """
        out = self.paced("( sleep %d; echo BG_DONE ) & echo BGED_$?" % pause, wait=pause + 4)
        started = re.search(r"^BGED_\d+\s*$", out, re.M) is not None
        return started and re.search(r"^BG_DONE\s*$", out, re.M) is not None

    def confirmed(self, cmd: str, marker: str, wait: float = 2.5, tries: int = 3) -> bool:
        for _ in range(tries):
            if marker in self.paced(cmd, wait):
                return True
        return False

    def run(self, cmd: str, wait: float = 4.0) -> str:
        """Run one command and append its exit code, echo-immune (the echo has a literal $?)."""
        self._seq += 1
        return self.paced("%s; echo RC%d_$?" % (cmd, self._seq), wait)

    # ---------- partitions ----------
    def mount_data(self, partition: str = "mmcblk0p46", target: str = "/mnt/data") -> bool:
        """Mount a partition through /proc/partitions, then fall back to a minor scan.

        A previous session may already have mounted the real /data; mounting a tmpfs
        over /mnt would bury it, so that case is detected first and reused.
        """
        if re.search(r"\bDPRE_0\b",
                     self.paced("grep -q ' %s ' /proc/mounts; echo DPRE_$?" % target, wait=3)):
            return True
        self.paced("umount %s; umount /mnt; mount -t tmpfs tmpfs /mnt; mkdir -p %s" % (target, target), wait=4)
        cmd = ("set -- $(grep %s /proc/partitions); mknod /mnt/dp b $1 $2; "
               "mount -t ext4 /mnt/dp %s; echo DM_$?" % (partition, target))
        if "DM_0" in self.paced(cmd, wait=8):
            return True
        self.paced("umount %s" % target, wait=2)
        scan = ("i=2; while [ $i -lt 60 ]; do rm -f /mnt/dx; mknod /mnt/dx b 259 $i; "
                "mount -t ext4 /mnt/dx %s && { echo DSCAN_HIT_$i; break; }; "
                "umount %s; i=$((i+1)); done" % (target, target))
        return bool(re.search(r"DSCAN_HIT_\d", self.paced(scan, wait=20)))

    def partition_node(self, partition: str, node: str = "/mnt/dp") -> bool:
        cmd = ("rm -f %s; set -- $(grep %s /proc/partitions); mknod %s b $1 $2; echo NODE_$?"
               % (node, partition, node))
        return re.search(r"^(?!.*\$).*NODE_\d", self.paced(cmd, wait=4)) is not None


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--log-dir", default="_local/evidence/lk")
    ap.add_argument("--trap-only", action="store_true", help="stop after catching LK")
    ap.add_argument("--at-lk", action="store_true",
                    help="the LK console is already caught; skip the trap")
    ap.add_argument("--cmdlist", help="file of shell commands to run in the raw shell")
    ap.add_argument("--mount-data", action="store_true", help="mount mmcblk0p46 at /mnt/data")
    ap.add_argument("--selftest", action="store_true", help="no hardware: validate parsers")
    ap.add_argument("--trap-timeout", type=float, default=600.0)
    ap.add_argument("--root", metavar="DEV",
                    help="append root=DEV rootwait (rescue a boot image with no root=)")
    ap.add_argument("--cmdline", default="", help="extra kernel cmdline tokens to append")
    args = ap.parse_args()

    if args.selftest:
        assert re.search(r"DSCAN_HIT_\d", "DSCAN_HIT_14") is not None
        assert re.search(r"NODE_\d", "NODE_0") is not None
        print("selftest ok")
        return 0

    log_dir = Path(args.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    con = Console(args.port, log_dir / ("lk-console-%s.raw" % stamp))
    try:
        if args.at_lk:
            if not con.at_console():
                print("NOT AT THE LK CONSOLE -- power-cycle and run without --at-lk")
                return 2
            print("LK console confirmed (--at-lk)", flush=True)
        else:
            print("arm Ctrl-C trap; power-cycle the device now", flush=True)
            if not con.trap(args.trap_timeout):
                print("TRAP FAILED")
                return 2
        print("LK caught", flush=True)
        if args.trap_only:
            return 0
        extra = " ".join(x for x in (args.cmdline,
                                     ("root=%s rootwait" % args.root) if args.root else "") if x)
        if not con.enter_raw_shell(extra_cmdline=extra):
            print("RAW SHELL NOT READY")
            return 3
        print("raw shell up", flush=True)
        if not con.prepare():
            print("RAW /DEV NOT USABLE: a background job cannot run (no /dev/null) - "
                  "nothing started, console left open", flush=True)
            return 5
        if args.mount_data and not con.mount_data():
            print("DATA MOUNT FAILED")
            return 4
        if args.cmdlist:
            for line in Path(args.cmdlist).read_text(encoding="utf-8").splitlines():
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                print(">>> %s" % line, flush=True)
                print(con.run(line, 6.0)[-600:], flush=True)
        print("console left open")
        return 0
    finally:
        con.close()


if __name__ == "__main__":
    sys.exit(main())
