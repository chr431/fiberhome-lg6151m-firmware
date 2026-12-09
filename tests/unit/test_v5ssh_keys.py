"""tools/rootfs/usr/sbin/v5ssh-keys - the prod operator-key stager.

A prod image carries no baked login key (ADR-0058). The operator puts their
authorized_keys at /data/v5/etc/authorized_keys; v5ssh-keys mounts a tmpfs
over /etc/dropbear (the rootfs is read-only) and copies it before dropbear
starts. A dev image keeps its baked key when no operator file exists.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "rootfs" / "usr" / "sbin" / "v5ssh-keys"
SH = shutil.which("sh")


@unittest.skipIf(SH is None, "no POSIX sh available")
class SshKeysTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.src = self.base / "authorized_keys"
        self.dst = self.base / "dropbear"
        self.dst.mkdir()
        self.dst2 = self.base / "rootssh"
        self.dst2.mkdir()
        if hasattr(os, "geteuid") and os.geteuid() == 0:
            for d in (self.dst, self.dst2):
                self.addCleanup(lambda p=d: subprocess.run(["umount", str(p)], capture_output=True))

    def run_stager(self, src="", dst=None):
        self.src.write_text(src, encoding="utf-8") if src is not None else None
        env = {"PATH": "/usr/bin:/bin", "V5_SSH_KEYS_SRC": str(self.src),
               "V5_SSH_KEYS_DST": str(dst or self.dst),
               "V5_SSH_KEYS_DST2": str(self.dst2), "V5_LOG": "/dev/null"}
        return subprocess.run([SH, str(SCRIPT)], capture_output=True, text=True,
                              env=env, timeout=30)

    def test_stages_the_operator_key(self):
        keys = ("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA one\n"
                "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIB two\n")
        done = self.run_stager(keys)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual((self.dst / "authorized_keys").read_text(encoding="utf-8"), keys)
        self.assertEqual((self.dst2 / "authorized_keys").read_text(encoding="utf-8"), keys)

    def test_no_operator_key_leaves_the_destination_alone(self):
        (self.dst / "authorized_keys").write_text("baked\n", encoding="utf-8")
        (self.dst2 / "authorized_keys").write_text("baked\n", encoding="utf-8")
        self.src.unlink(missing_ok=True)
        done = self.run_stager(None)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual((self.dst / "authorized_keys").read_text(encoding="utf-8"), "baked\n")
        self.assertEqual((self.dst2 / "authorized_keys").read_text(encoding="utf-8"), "baked\n")

    def test_it_replaces_a_baked_key_when_the_operator_file_exists(self):
        (self.dst / "authorized_keys").write_text("baked\n", encoding="utf-8")
        (self.dst2 / "authorized_keys").write_text("baked\n", encoding="utf-8")
        done = self.run_stager("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA operator\n")
        self.assertEqual(done.returncode, 0, done.stderr)
        for path in (self.dst / "authorized_keys", self.dst2 / "authorized_keys"):
            text = path.read_text(encoding="utf-8")
            self.assertIn("operator", text)
            self.assertNotIn("baked", text)


if __name__ == "__main__":
    unittest.main()
