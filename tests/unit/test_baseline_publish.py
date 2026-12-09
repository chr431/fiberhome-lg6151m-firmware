"""Host tests for tools/build/baseline_publish.py - the onboarding package.

The baseline is the one place where redistributable binaries are handed to a
clone; a missing or drifted input must stop the package, never ship a manifest
whose hashes describe another build.
"""
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import baseline_publish  # noqa: E402


class BaselinePublishTests(unittest.TestCase):
    def test_a_missing_base_image_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            rc = baseline_publish.main([
                "--repo", str(repo), "--id", "test",
                "--base-image", str(repo / "missing.squashfs"),
                "--base-version", "x", "--boot", str(repo / "missing.img"),
                "--generation", "g26", "--no-sign",
            ])
            self.assertEqual(rc, 2)

    def test_a_boot_image_is_required_too(self):
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            base = repo / "base.squashfs"
            base.write_bytes(b"base")
            rc = baseline_publish.main([
                "--repo", str(repo), "--id", "test",
                "--base-image", str(base), "--base-version", "x",
                "--boot", str(repo / "missing.img"), "--generation", "g26",
                "--no-sign",
            ])
            self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
