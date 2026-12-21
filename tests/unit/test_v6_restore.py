"""Host execution and refusal tests for validated V6 configuration restore (ADR-0061 decision 9 & 13)."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.needs('sh')


import gzip
import hashlib
import io
import os
import re
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RESTORE_BIN = ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files" / "usr" / "sbin" / "lg6151m-restore"
SH = shutil.which("sh")


def msys_path(path: Path | str) -> str:
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return f"/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


def build_tgz(out: Path, entries: list[tuple[tarfile.TarInfo, bytes | None]]) -> tuple[str, int, int]:
    tar_buf = io.BytesIO()
    with tarfile.open(fileobj=tar_buf, mode="w") as tf:
        for ti, data in entries:
            if data is None:
                tf.addfile(ti)
            else:
                tf.addfile(ti, io.BytesIO(data))
    raw_tar = tar_buf.getvalue()
    gz_bytes = gzip.compress(raw_tar)
    out.write_bytes(gz_bytes)
    return hashlib.sha256(gz_bytes).hexdigest(), len(raw_tar), len(entries)


def reg_info(name: str, data: bytes, mode: int = 0o777) -> tuple[tarfile.TarInfo, bytes]:
    ti = tarfile.TarInfo(name)
    ti.size = len(data)
    ti.mode = mode
    return ti, data


@unittest.skipIf(SH is None, "no POSIX sh available")
class V6RestoreTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="v6-restore-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

        self.upd = self.tmp / "upd"
        self.upd.mkdir()
        self.target = self.tmp / "target-root"
        self.target.mkdir()
        self.cmdline = self.tmp / "cmdline"
        self.cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8", newline="\n")
        self.release = self.tmp / "lg6151m-release"
        self.release.write_text('{"version": "6.0.0-alpha.2", "board": "fiberhome,lg6151m"}\n', encoding="utf-8", newline="\n")
        self.backup = self.upd / "sysupgrade.tgz"
        self.pending = self.upd / "pending"

    def _run(self) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env.update({
            "LG_COMMON_SH": msys_path(ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files" / "lib" / "lg6151m" / "common.sh"),
            "LG_UPDATE_DIR": msys_path(self.upd),
            "LG_CMDLINE": msys_path(self.cmdline),
            "LG_RELEASE": msys_path(self.release),
            "LG_RESTORE_ROOT": msys_path(self.target),
            "LG_BACKUP": msys_path(self.backup),
        })
        return subprocess.run([SH, msys_path(RESTORE_BIN)], env=env, capture_output=True, text=True, timeout=30)

    def _write_pending(self, sha: str, uncomp: int, members: int, *, slot: str = "b", version: str = "6.0.0-alpha.2") -> None:
        self.pending.write_text(
            f"mode=ab-apply\nversion={version}\ntarget_slot={slot}\npeer_slot=a\n"
            f"backup_sha256={sha}\nbackup_uncompressed_bytes={uncomp}\nbackup_members={members}\nphase=done\n",
            encoding="utf-8", newline="\n",
        )

    def test_valid_restore_applies_normalizes_and_marks_applied(self) -> None:
        sha, uncomp, count = build_tgz(self.backup, [
            reg_info("etc/config/testcfg", b"option restored '1'\n", mode=0o777),
            reg_info("root/.ssh/authorized_keys", b"ssh-ed25519 AAAA test\n", mode=0o644),
        ])
        self._write_pending(sha, uncomp, count)

        res = self._run()
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse(self.backup.exists())
        self.assertTrue((self.upd / "sysupgrade.tgz.applied").exists())

        cfg = self.target / "etc" / "config" / "testcfg"
        keys = self.target / "root" / ".ssh" / "authorized_keys"
        self.assertEqual(cfg.read_text(encoding="utf-8"), "option restored '1'\n")
        self.assertEqual(keys.read_text(encoding="utf-8"), "ssh-ed25519 AAAA test\n")
        if os.name != "nt":
            self.assertEqual(cfg.stat().st_mode & 0o777, 0o644)
            self.assertEqual(keys.stat().st_mode & 0o777, 0o600)

        # Second run is a clean one-shot no-op.
        res2 = self._run()
        self.assertEqual(res2.returncode, 0, res2.stderr)

    def test_refuses_traversal_absolute_symlink_device_outside_tree_and_wrong_hash(self) -> None:
        sym = tarfile.TarInfo("etc/evil_link")
        sym.type = tarfile.SYMTYPE
        sym.linkname = "/etc/passwd"

        hard = tarfile.TarInfo("etc/evil_hard")
        hard.type = tarfile.LNKTYPE
        hard.linkname = "etc/config/ok"

        dev = tarfile.TarInfo("etc/evil_dev")
        dev.type = tarfile.CHRTYPE
        dev.devmajor = 1
        dev.devminor = 3

        refusal_cases: list[tuple[str, list[tuple[tarfile.TarInfo, bytes | None]], bool]] = [
            ("dotdot", [reg_info("etc/../evil", b"x")], False),
            ("absolute", [reg_info("/etc/evil", b"x")], False),
            ("symlink", [(sym, None)], False),
            ("hardlink", [reg_info("etc/config/ok", b"ok"), (hard, None)], False),
            ("device_node", [(dev, None)], False),
            ("outside_boundary", [reg_info("usr/bin/backdoor", b"x")], False),
            ("root_outside_ssh", [reg_info("root/other.txt", b"x")], False),
            ("wrong_hash", [reg_info("etc/config/ok", b"x")], True),
        ]

        for label, entries, corrupt_sha in refusal_cases:
            with self.subTest(label):
                if (self.target / "etc").exists():
                    shutil.rmtree(self.target / "etc")
                sha, uncomp, count = build_tgz(self.backup, entries)
                self._write_pending("0" * 64 if corrupt_sha else sha, uncomp, count)
                res = self._run()
                self.assertNotEqual(res.returncode, 0, f"{label} should have been refused")
                self.assertTrue(self.backup.exists(), f"{label} backup must be left in place on refusal")
                self.assertFalse((self.upd / "sysupgrade.tgz.applied").exists())
                self.assertFalse((self.target / "etc" / "config" / "ok").exists())

    def test_refuses_oversized_backup_over_16mib(self) -> None:
        big_payload = b"A" * (16 * 1024 * 1024 + 1024)
        sha, uncomp, count = build_tgz(self.backup, [reg_info("etc/huge.bin", big_payload)])
        self._write_pending(sha, uncomp, count)
        res = self._run()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("exceeds 16777216 B", res.stderr)
        self.assertTrue(self.backup.exists())

    def test_refuses_wrong_slot_and_wrong_version(self) -> None:
        sha, uncomp, count = build_tgz(self.backup, [reg_info("etc/config/ok", b"x")])
        self._write_pending(sha, uncomp, count, slot="a")
        res_slot = self._run()
        self.assertNotEqual(res_slot.returncode, 0)
        self.assertIn("active slot b != pending target_slot a", res_slot.stderr)
        self.assertTrue(self.backup.exists())

        self._write_pending(sha, uncomp, count, slot="b", version="6.0.0-alpha.9")
        res_ver = self._run()
        self.assertNotEqual(res_ver.returncode, 0)
        self.assertIn("!= pending version", res_ver.stderr)
        self.assertTrue(self.backup.exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
