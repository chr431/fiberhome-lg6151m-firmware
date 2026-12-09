"""Host tests for tools/build/verify_repro.py."""
from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import verify_repro  # noqa: E402


class VerifyReproTests(unittest.TestCase):
    def test_identical_artifacts_pass(self):
        with tempfile.TemporaryDirectory() as td:
            a = Path(td) / "a"
            b = Path(td) / "b"
            a.mkdir()
            b.mkdir()
            (a / "rootfs-5.0.0.squashfs").write_bytes(b"squashfs-bytes")
            (b / "rootfs-5.0.0.squashfs").write_bytes(b"squashfs-bytes")
            (a / "sbom.spdx.json").write_bytes(b"{}\n")
            (b / "sbom.spdx.json").write_bytes(b"{}\n")
            self.assertEqual(verify_repro.main(["--a", str(a), "--b", str(b)]), 0)

    def test_different_bytes_fail_closed(self):
        with tempfile.TemporaryDirectory() as td:
            a = Path(td) / "a"
            b = Path(td) / "b"
            a.mkdir()
            b.mkdir()
            (a / "rootfs-5.0.0.squashfs").write_bytes(b"squashfs-a")
            (b / "rootfs-5.0.0.squashfs").write_bytes(b"squashfs-b")
            self.assertEqual(verify_repro.main(["--a", str(a), "--b", str(b)]), 1)

    def test_empty_dirs_fail_closed(self):
        with tempfile.TemporaryDirectory() as td:
            a = Path(td) / "a"
            b = Path(td) / "b"
            a.mkdir()
            b.mkdir()
            self.assertEqual(verify_repro.main(["--a", str(a), "--b", str(b)]), 1)


if __name__ == "__main__":
    unittest.main()
