"""tools/check/unit_run.py - the runner reports a module, even one it killed.

The gate's own failure mode is a crash: a module that overran its deadline
took the whole run down with a TypeError while the report was being built,
so the tree's result was lost behind a traceback. What these tests pin is
the report of a module that timed out - not the scheduling around it.
"""
from __future__ import annotations

import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import unit_run  # noqa: E402


class TimeoutReportTests(unittest.TestCase):
    def run_timed_out(self, output, stderr, timeout=1.0):
        """run_one() against a child that overran its deadline."""
        exc = subprocess.TimeoutExpired(cmd=["python3", "-m", "unittest"],
                                        timeout=timeout, output=output,
                                        stderr=stderr)
        with mock.patch.object(unit_run.subprocess, "run", side_effect=exc):
            return unit_run.run_one(ROOT, "test_anything", timeout)

    def test_a_killed_module_is_reported_not_raised(self):
        # the shape that crashed: an empty stdout half beside text on stderr
        result = self.run_timed_out(b"", "partial output\n")
        self.assertEqual(result["rc"], 124)
        self.assertIn("TIMEOUT after 1s", result["out"])
        self.assertIn("partial output", result["out"])

    def test_a_silent_module_still_reports_its_deadline(self):
        result = self.run_timed_out(None, None)
        self.assertEqual(result["rc"], 124)
        self.assertIn("TIMEOUT after 1s", result["out"])

    def test_the_text_half_is_kept_when_the_other_is_absent(self):
        result = self.run_timed_out("out\n", None)
        self.assertEqual(result["rc"], 124)
        self.assertTrue(result["out"].startswith("out\n"))


if __name__ == "__main__":
    unittest.main()
