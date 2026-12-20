"""Host unit tests for tools/check/linkcheck.py."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "check" / "linkcheck.py"


def run_check(root: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, str(SCRIPT), "--root", str(root)],
                          capture_output=True, text=True)


class LinkcheckTests(unittest.TestCase):
    def test_valid_relative_link_passes(self):
        with tempfile.TemporaryDirectory() as td:
            r = Path(td)
            (r / "docs").mkdir()
            (r / "docs" / "b.md").write_text("# B\n", encoding="utf-8")
            (r / "docs" / "a.md").write_text("# A\n\nSee [B](b.md).\n", encoding="utf-8")
            proc = run_check(r)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_dead_link_and_local_link_fail(self):
        with tempfile.TemporaryDirectory() as td:
            r = Path(td)
            (r / "docs").mkdir()
            (r / "docs" / "a.md").write_text("# A\n\n[Missing](missing.md) [Local](../_local/x.md)\n",
                                             encoding="utf-8")
            proc = run_check(r)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("broken link", proc.stdout)
            self.assertIn("_local/", proc.stdout)

    def test_absolute_and_line_ref_fail(self):
        with tempfile.TemporaryDirectory() as td:
            r = Path(td)
            (r / "docs").mkdir()
            (r / "docs" / "a.md").write_text("# A\n\nC:\\foo\\bar foo.md:12\n", encoding="utf-8")
            proc = run_check(r)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("absolute Windows path", proc.stdout)
            self.assertIn("line-number reference", proc.stdout)


if __name__ == "__main__":
    unittest.main()
