#!/usr/bin/env python3
"""P1.5/LK p26 rootfs maintenance helper.

This is an experimental, explicitly gated raw-shell tool for the E2 bad-rootfs
drill and p26 restore. It never writes p39 or raw /dev/mmcblk0, never changes
bootctrl, and defaults to a dry-run plan. A real action requires --yes.
"""
from __future__ import annotations

import argparse
import re
import sys
import time
from dataclasses import dataclass
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lk_bootctrl import Link  # noqa: E402

P26 = "/dev/mmcblk0p26"
P26_ALT = "/mnt/p26"
P39 = "/dev/mmcblk0p39"
P46 = "/dev/mmcblk0p46"
BACKUP_ROOT = "/data/v5/rollback/"
SHA256 = re.compile(r"^[0-9a-f]{64}$")
SAFE_PATH = re.compile(r"^/data/v5/rollback/[A-Za-z0-9._/-]+$")


def marker_ok(text: str, marker: str) -> bool:
    """Exactly "<marker>_0", on its own line.

    The gate used to ask `"_0" in text`, which an earlier check's marker still
    sitting in the serial buffer could satisfy - the raw shell has no
    /dev/null, and a stale `RCS_0` makes the `toor` check pass without running
    its grep. The host twin (p26_gate.evaluate) judges parsed facts; this is
    the device-side equivalent for one marker (audit W7b, 2026-11-21).
    """
    return re.search(r"(?m)^[ \t]*%s_0[ \t\r]*$" % re.escape(marker), text) is not None


@dataclass
class Plan:
    action: str
    backup: str
    expect: str
    resume: bool
    reboot: bool


def safe_target(target: str) -> str:
    if target not in {P26, P26_ALT}:
        raise ValueError("target must be p26 (/dev/mmcblk0p26 or /mnt/p26)")
    return target


def safe_backup(path: str) -> str:
    if not SAFE_PATH.match(path) or ".." in path.split("/"):
        raise ValueError("backup must be under /data/v5/rollback/ with a simple name")
    return path


def corrupt_command(target: str) -> str:
    target = safe_target(target)
    cmd = "dd if=/dev/zero of=%s bs=1M count=1 conv=notrunc" % target
    assert "p26" in cmd
    return cmd


def restore_command(target: str, backup: str) -> str:
    target = safe_target(target)
    backup = safe_backup(backup)
    return "dd if=%s of=%s bs=1M" % (backup, target)


def hash_command(target: str) -> str:
    return "sha256sum %s" % safe_target(target)


def p39_hash_command() -> str:
    # Read-only: p39 must never appear in a write command.
    return "sha256sum /mnt/p39"


def parse_hash(text: str) -> str | None:
    for line in text.splitlines():
        digest = line.strip().split()[0] if line.strip() else ""
        if SHA256.match(digest):
            return digest
    return None


def plan_text(plan: Plan) -> str:
    return "\n".join([
        "LK p26 plan",
        "  action: %s" % plan.action,
        "  backup: %s" % plan.backup,
        "  target: %s" % P26,
        "  expect: %s" % (plan.expect or "-"),
        "  resume: %s" % plan.resume,
        "  reboot: %s" % plan.reboot,
        "  dry-run: yes (add --yes to execute)",
    ])


def ensure_raw(link: Link) -> str:
    link.command("mount -t proc proc /proc", 2)
    link.command("mount -t devtmpfs devtmpfs /dev", 2)
    # The minimal raw-shell /dev may be an empty read-only directory; put a
    # writable tmpfs on it before creating null/zero/urandom for dd.
    link.command("mount -t tmpfs tmpfs /dev", 2)
    link.command("mknod /dev/null c 1 3", 1)
    link.command("mknod /dev/zero c 1 5", 1)
    link.command("mknod /dev/urandom c 1 9", 1)
    # Always put a fresh tmpfs on /mnt and create both block nodes there.
    # This avoids /mnt being wiped after one node is created, and avoids the
    # raw shell's dynamic major/minor assumptions.
    link.command("mkdir -p /mnt", 1)
    link.command("mount -t tmpfs tmpfs /mnt", 2)
    link.command("rm -f /mnt/p26 /mnt/p39", 1)
    link.command("set -- $(grep mmcblk0p26 /proc/partitions); mknod /mnt/p26 b $1 $2", 2)
    link.command("set -- $(grep mmcblk0p39 /proc/partitions); mknod /mnt/p39 b $1 $2", 2)
    return P26_ALT


def ensure_data(link: Link) -> bool:
    # Use $? so command echo cannot contain the success marker.
    out = link.command("[ -d /data/v5/rollback ]; echo DIR_$?", 2)
    if "DIR_0" in out:
        return True
    link.command("mkdir -p /data /mnt", 1)
    link.command("rm -f /mnt/d46", 1)
    out = link.command(
        "set -- $(grep mmcblk0p46 /proc/partitions); "
        "mknod /mnt/d46 b $1 $2; mount -t ext4 /mnt/d46 /data; echo DM_$?",
        5,
    )
    if "DM_0" not in out:
        return False
    link.command("mkdir -p /data/v5/rollback", 1)
    return True


def hash_of(link: Link, target: str, wait: float = 4) -> str | None:
    out = link.command(hash_command(target), wait)
    return parse_hash(out)


def run_action(link: Link, plan: Plan, target: str) -> int:
    if plan.action == "p39":
        out = link.command(p39_hash_command(), 8)
        got = parse_hash(out)
        print("p39 sha256: %s" % got)
        if plan.expect:
            ok = got == plan.expect
            print("p39 verify: %s" % ("OK" if ok else "FAIL"))
            return 0 if ok else 4
        return 0
    if plan.action == "verify":
        got = hash_of(link, target)
        print("p26 sha256: %s" % got)
        if plan.expect:
            ok = got == plan.expect
            print("verify: %s" % ("OK" if ok else "FAIL"))
            return 0 if ok else 4
        return 0
    if plan.action == "corrupt":
        print("CORRUPT p26: writing 1 MiB of zeros; this is the E2 injection")
        link.send(corrupt_command(target), 0.006)
        time.sleep(1)
        print(link.drain(3))
        link.command("sync", 2)
        return 0
    if not ensure_data(link):
        print("DATA MOUNT FAILED -- refusing backup/restore")
        return 3
    if plan.action == "backup":
        print("backup: %s" % plan.backup)
        link.command("mkdir -p %s" % BACKUP_ROOT, 2)
        cmd = "dd if=%s of=%s bs=1M; echo DD_$?" % (target, plan.backup)
        link.command(cmd, 30)
        before = hash_of(link, target)
        after = hash_of(link, plan.backup)
        print("p26=%s backup=%s" % (before, after))
        return 0 if before and before == after else 4
    if plan.action == "restore":
        print("RESTORE p26 from %s" % plan.backup)
        out = link.command("[ -f %s ]; echo BAK_$?" % plan.backup, 2)
        if "BAK_0" not in out:
            print("BACKUP NOT FOUND -- refusing restore")
            return 3
        link.send(restore_command(target, plan.backup), 0.006)
        time.sleep(10)
        link.command("sync", 10)
        got = hash_of(link, target, wait=30)
        print("p26 sha256: %s" % got)
        if plan.expect:
            ok = got == plan.expect
            print("restore verify: %s" % ("OK" if ok else "FAIL"))
            return 0 if ok else 4
        return 0
    if plan.action == "gate":
        link.command("mkdir -p /mnt/p26mnt", 1)
        out = link.command("mount -t squashfs -o ro %s /mnt/p26mnt; echo MOUNT_$?" % target, 4)
        print(out[-300:])
        if "MOUNT_0" not in out:
            return 4
        checks = [
            ("rcs", "RCS", "[ -e /mnt/p26mnt/etc/init.d/rcS ]; echo RCS_$?"),
            ("toor_passwd", "PW", "grep -q '^toor:' /mnt/p26mnt/etc/passwd; echo PW_$?"),
            ("toor_shadow", "SH", "grep -q '^toor:' /mnt/p26mnt/etc/shadow; echo SH_$?"),
            ("s98", "S98", "ls /mnt/p26mnt/etc/rc.d/S98* >/dev/null; echo S98_$?"),
            ("s99_absent", "S99", "[ ! -e /mnt/p26mnt/etc/rc.d/S99zmtk_boot_done ]; echo S99_$?"),
        ]
        ok = True
        for name, marker, cmd in checks:
            r = link.command(cmd, 2)
            good = marker_ok(r, marker)
            print("%s %s" % ("PASS" if good else "FAIL", name))
            ok = ok and good
        link.command("umount /mnt/p26mnt", 2)
        return 0 if ok else 4
    raise ValueError("unknown action")


def selftest() -> int:
    assert safe_target(P26) == P26
    assert "count=1" in corrupt_command(P26)
    assert "if=/data/v5/rollback/x.bin" in restore_command(P26, "/data/v5/rollback/x.bin")
    assert parse_hash("ba6da0b4f43dd1919240b83def2b833b24417d7e5640c410eb93b9a6e69b0c5b  x") == "ba6da0b4f43dd1919240b83def2b833b24417d7e5640c410eb93b9a6e69b0c5b"
    assert p39_hash_command() == "sha256sum /mnt/p39"
    assert "of=" not in p39_hash_command()
    for bad in ["/dev/mmcblk0p39", "/dev/mmcblk0", "/dev/mmcblk0p25"]:
        try:
            safe_target(bad)
            raise AssertionError("accepted unsafe target")
        except ValueError:
            pass
    for bad in ["/tmp/x", "/data/v5/rollback/../x", "/data/v5/rollback/"]:
        try:
            safe_backup(bad)
            raise AssertionError("accepted unsafe backup")
        except ValueError:
            pass
    print("lk_rootfs selftest: OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--action", choices=["verify", "p39", "backup", "corrupt", "restore", "gate"])
    ap.add_argument("--backup", default="/data/v5/rollback/rootfs_a.pre-p0.2.20261108.bin")
    ap.add_argument("--expect-sha256", default="")
    ap.add_argument("--resume", action="store_true")
    ap.add_argument("--reboot", action="store_true")
    ap.add_argument("--yes", action="store_true")
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--log-dir", default="_local/evidence/lk")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    if not args.action:
        ap.error("--action is required")
    plan = Plan(args.action, safe_backup(args.backup), args.expect_sha256, args.resume, args.reboot)
    if plan.expect and not SHA256.match(plan.expect):
        ap.error("--expect-sha256 must be 64 lowercase hex chars")
    if not args.yes:
        print(plan_text(plan))
        return 0
    log_dir = Path(args.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    link = Link(args.port, log_dir / ("lk_rootfs-%s-%s.raw" % (plan.action, stamp)))
    try:
        if not plan.resume:
            print("arm Ctrl-C trap; power-cycle the device now")
            if not link.trap():
                print("TRAP FAILED")
                return 2
            if not link.enter_raw_shell():
                print("RAW SHELL NOT READY")
                return 3
        else:
            print("resume: expect a live raw shell")
        target = ensure_raw(link)
        print("target: %s" % target)
        rc = run_action(link, plan, target)
        if rc == 0 and plan.reboot:
            print("rebooting")
            link.command("echo b > /proc/sysrq-trigger", 2)
        return rc
    finally:
        link.close()


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except ValueError as exc:
        print("lk_rootfs: FAIL %s" % exc, file=sys.stderr)
        raise SystemExit(1) from exc
