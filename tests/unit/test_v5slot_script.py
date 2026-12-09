"""Host execution tests for /usr/sbin/v5slot (ADR-0050).

Runs the real POSIX sh script against temporary partition backing files and
a stubbed mount/umount helper in PATH, proving:
- status decodes active slot, bootctrl bytes, fallback, and trial state;
- write-inactive targets strictly the inactive slot (a -> p38/p39, b -> p25/p26),
  verifies source SHA-256 + ANDROID!/cert1 + four-fold rootfs gate, refuses when
  mounted or in trial, and verifies full read-back SHA-256;
- switch verifies target slot boot + rootfs before updating p1@2060..2069 with
  read-back, and supports --trial;
- commit clears active TRY and removes the trial file;
- raw /dev/mmcblk0 is always refused.
"""
from __future__ import annotations

import hashlib
import os
import shutil
import stat
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "usr" / "sbin" / "v5slot"
SH = shutil.which("sh")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def make_fake_boot(size: int = 8192, with_magic: bool = True, with_cert: bool = True) -> bytes:
    buf = bytearray(size)
    if with_magic:
        buf[0:8] = b"ANDROID!"
    if with_cert:
        buf[512:517] = b"cert1"
    return bytes(buf)


def make_fake_squashfs(size: int = 8192) -> bytes:
    buf = bytearray(size)
    buf[0:4] = b"hsqs"
    struct.pack_into("<Q", buf, 40, size - 128)
    return bytes(buf)


class V5SlotScriptTests(unittest.TestCase):
    def setUp(self):
        if SH is None:
            self.skipTest("no POSIX sh available")
        self.tmp = Path(tempfile.mkdtemp(prefix="v5slot-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

        self.stubs = self.tmp / "stubs"
        self.stubs.mkdir()
        self.gate_tree = self.tmp / "gate-tree"
        self._populate_gate_tree(self.gate_tree, good=True)

        # Stub mount/umount so unprivileged host tests can exercise the real
        # four-fold rootfs gate logic in v5slot without root privileges.
        mount_stub = self.stubs / "mount"
        mount_stub.write_text(
            "#!/bin/sh\n"
            "# copy the configured gate tree into the target mountpoint\n"
            "eval \"target=\\$$#\"\n"
            "cp -a \"$V5T_GATE_SRC\"/. \"$target\"/\n",
            encoding="utf-8",
            newline="\n",
        )
        mount_stub.chmod(mount_stub.stat().st_mode | stat.S_IXUSR)

        umount_stub = self.stubs / "umount"
        umount_stub.write_text(
            "#!/bin/sh\n"
            "rm -rf \"$1\"/*\n",
            encoding="utf-8",
            newline="\n",
        )
        umount_stub.chmod(umount_stub.stat().st_mode | stat.S_IXUSR)

        losetup_stub = self.stubs / "losetup"
        losetup_stub.write_text(
            "#!/bin/sh\n"
            "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        losetup_stub.chmod(losetup_stub.stat().st_mode | stat.S_IXUSR)

        self.cmdline = self.tmp / "cmdline"
        self.cmdline.write_text("console=ttyS0 bootslot=a root=/dev/mmcblk0p26\n", encoding="utf-8")
        self.mounts = self.tmp / "mounts"
        self.mounts.write_text("", encoding="utf-8")
        self.upd = self.tmp / "upd"
        self.upd.mkdir()
        self.run_dir = self.tmp / "run"
        self.run_dir.mkdir()
        self.fallback = self.run_dir / "slot.fallback"
        self.fallback.write_text("none\n", encoding="utf-8")

        self.p1 = self.tmp / "p1"
        p1_blob = bytearray(4096)
        p1_blob[2060:2070] = bytes.fromhex("0f020100000e00010000")
        self.p1.write_bytes(bytes(p1_blob))

        self.p25 = self.tmp / "p25"
        self.p26 = self.tmp / "p26"
        self.p38 = self.tmp / "p38"
        self.p39 = self.tmp / "p39"
        for p in (self.p25, self.p38):
            p.write_bytes(make_fake_boot())
        for p in (self.p26, self.p39):
            p.write_bytes(make_fake_squashfs())

    def _populate_gate_tree(self, root: Path, good: bool = True, vendor_marker: bool = False):
        shutil.rmtree(root, ignore_errors=True)
        (root / "etc/init.d").mkdir(parents=True)
        (root / "etc/rc.d").mkdir(parents=True)
        if good:
            (root / "etc/init.d/rcS").write_text("#!/bin/sh\n", encoding="utf-8")
            (root / "etc/passwd").write_text("root:x:0:0\ntoor:x:0:0\n", encoding="utf-8")
            (root / "etc/shadow").write_text("root:*:0\ntoor:*:0\n", encoding="utf-8")
            (root / "etc/rc.d/S98v5boot").write_text("#!/bin/sh\n", encoding="utf-8")
        if vendor_marker:
            (root / "etc/rc.d/S99zmtk_boot_done").write_text("#!/bin/sh\n", encoding="utf-8")

    def run_v5slot(self, args: list[str], extra_env: dict[str, str] | None = None):
        env = os.environ.copy()
        env.update({
            "PATH": "%s:%s" % (self.stubs.as_posix(), env.get("PATH", "")),
            "V5_CMDLINE": self.cmdline.as_posix(),
            "V5_MOUNTS": self.mounts.as_posix(),
            "V5_P1": self.p1.as_posix(),
            "V5_P25": self.p25.as_posix(),
            "V5_P26": self.p26.as_posix(),
            "V5_P38": self.p38.as_posix(),
            "V5_P39": self.p39.as_posix(),
            "V5_UPDATE_DIR": self.upd.as_posix(),
            "V5_RUN_DIR": self.run_dir.as_posix(),
            "V5_FALLBACK_FILE": self.fallback.as_posix(),
            "V5_SLOT_MNT": (self.tmp / "mnt").as_posix(),
            "V5T_GATE_SRC": self.gate_tree.as_posix(),
        })
        if extra_env:
            env.update(extra_env)
        return subprocess.run([SH, str(SCRIPT)] + args, env=env, capture_output=True, text=True)

    def test_status_reports_active_slot_and_bootctrl(self):
        r = self.run_v5slot(["status"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("active_slot=a", r.stdout)
        self.assertIn("bootctrl=0f020100000e00010000", r.stdout)
        self.assertIn("slot_a=pri:0x0f try:0x02 succ:0x01", r.stdout)
        self.assertIn("fallback_from=none", r.stdout)
        self.assertIn("trial=none", r.stdout)

    def test_write_inactive_targets_slot_b_from_slot_a_and_verifies_readback(self):
        boot = self.tmp / "new-boot.img"
        rootfs = self.tmp / "new-rootfs.sq"
        boot_bytes = make_fake_boot(8192)
        rootfs_bytes = make_fake_squashfs(8192)
        boot.write_bytes(boot_bytes)
        rootfs.write_bytes(rootfs_bytes)
        r = self.run_v5slot([
            "write-inactive",
            "--boot", boot.as_posix(),
            "--rootfs", rootfs.as_posix(),
            "--boot-sha256", sha256_bytes(boot_bytes),
            "--rootfs-sha256", sha256_bytes(rootfs_bytes),
            "--yes",
        ])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.p38.read_bytes()[:len(boot_bytes)], boot_bytes)
        self.assertEqual(self.p39.read_bytes()[:len(rootfs_bytes)], rootfs_bytes)

    def test_write_inactive_refuses_when_trial_active_or_gate_fails(self):
        boot = self.tmp / "b.img"
        rootfs = self.tmp / "r.sq"
        boot.write_bytes(make_fake_boot())
        rootfs.write_bytes(make_fake_squashfs())
        args = [
            "write-inactive",
            "--boot", boot.as_posix(),
            "--rootfs", rootfs.as_posix(),
            "--boot-sha256", sha256_bytes(boot.read_bytes()),
            "--rootfs-sha256", sha256_bytes(rootfs.read_bytes()),
            "--yes",
        ]
        # 1. Refused when trial file is present (double-bad-slot guard).
        (self.upd / "trial").write_text("slot=a\npeer=b\ndeadline_s=600\n", encoding="utf-8")
        r = self.run_v5slot(args)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("trial", r.stderr)
        (self.upd / "trial").unlink()

        # 2. Refused when vendor S99zmtk_boot_done is present in rootfs.
        self._populate_gate_tree(self.gate_tree, good=True, vendor_marker=True)
        r = self.run_v5slot(args)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("four-fold rootfs gate failed", r.stderr)

    def test_switch_with_trial_and_commit(self):
        r = self.run_v5slot(["switch", "b", "--trial", "600", "--yes"])
        self.assertEqual(r.returncode, 0, r.stderr)
        bc = self.p1.read_bytes()[2060:2070].hex()
        self.assertEqual(bc, "0e000100000f00010000")
        trial_txt = (self.upd / "trial").read_text(encoding="utf-8")
        self.assertIn("slot=b", trial_txt)
        self.assertIn("peer=a", trial_txt)

        # Simulate booting into slot b with TRY_B=01 and committing.
        self.cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8")
        blob = bytearray(self.p1.read_bytes())
        blob[2066] = 0x01
        self.p1.write_bytes(bytes(blob))
        r = self.run_v5slot(["commit"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.p1.read_bytes()[2066], 0x00)
        self.assertFalse((self.upd / "trial").exists())

    def test_the_gate_mounts_under_the_run_dir_when_no_point_is_named(self):
        """The venue names V5_SLOT_MNT for every other test, so the default
        never ran on a host: it was under /mnt, a directory of the read-only
        rootfs until S30modem mounts a tmpfs there, and the panic budget's
        switch at S05 was refused on the box (2026-12-02). The default
        follows the run directory now - the tmpfs rcS mounts first - which
        the stub mount shows by recording where it was asked to mount."""
        record = self.tmp / "mounted-at"
        mount_stub = self.stubs / "mount"
        mount_stub.write_text(
            "#!/bin/sh\n"
            "for target; do :; done\n"
            'printf "%s\\n" "$target" >> "$V5T_MOUNTED_AT"\n'
            'cp -a "$V5T_GATE_SRC"/. "$target"/\n',
            encoding="utf-8",
            newline="\n",
        )
        r = self.run_v5slot(["switch", "b", "--yes"],
                            extra_env={"V5_SLOT_MNT": "", "V5T_MOUNTED_AT": record.as_posix()})
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.p1.read_bytes()[2060:2070].hex(), "0e000100000f00010000")
        mounted_at = Path(record.read_text(encoding="utf-8").strip())
        self.assertEqual(mounted_at.parent, self.run_dir,
                         "the gate must mount where the early boot can write")

    def test_refuses_raw_mmcblk0_device(self):
        r = self.run_v5slot(["status"], extra_env={"V5_P1": "/dev/mmcblk0"})
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("raw whole-disk", r.stderr)

    def test_switch_uncommitted_for_vendor_activation_and_guards(self):
        # 1. Refused without --allow-vendor-forensics
        r = self.run_v5slot(["switch", "b", "--uncommitted", "--yes"])
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--allow-vendor-forensics", r.stderr)

        # 2. Refused when combined with --trial
        r = self.run_v5slot(["switch", "b", "--uncommitted", "--allow-vendor-forensics", "--trial", "120", "--yes"])
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--trial", r.stderr)

        # 3. Switching a -> b uncommitted leaves target SUCC=0x00 and active SUCC=0x01
        r = self.run_v5slot(["switch", "b", "--uncommitted", "--allow-vendor-forensics", "--yes"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.p1.read_bytes()[2060:2070].hex(), "0e000100000f00000000")

        # 4. Switching b -> a uncommitted from slot b leaves slot a SUCC=0x00 and slot b SUCC=0x01
        self.cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8")
        r = self.run_v5slot(["switch", "a", "--uncommitted", "--allow-vendor-forensics", "--yes"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.p1.read_bytes()[2060:2070].hex(), "0f000000000e00010000")


if __name__ == "__main__":
    unittest.main()
