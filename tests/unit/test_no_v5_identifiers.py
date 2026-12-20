#!/usr/bin/env python3
"""Unit and refusal tests for tools/check/no_v5_identifiers.py (ADR-0062)."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "check" / "no_v5_identifiers.py"


class NoV5IdentifiersTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / "openwrt").mkdir()
        (self.root / "openwrt" / "platform-paths.txt").write_text(
            "src/common\nsrc/lg6151m-fan\nopenwrt/target/mt6990/patches-6.18\nboard/lg6151m\n",
            encoding="utf-8",
        )
        (self.root / "src" / "common").mkdir(parents=True)
        (self.root / "src" / "lg6151m-fan").mkdir(parents=True)
        (self.root / "openwrt" / "target" / "mt6990" / "patches-6.18").mkdir(parents=True)
        (self.root / "board" / "lg6151m").mkdir(parents=True)
        (self.root / "src" / "common" / "lg_util.c").write_text(
            "int lg_ok(void) { return 0; }\n", encoding="utf-8"
        )
        (self.root / "openwrt" / "README.md").write_text(
            "V5 prose is allowed in README.\n", encoding="utf-8"
        )

    def run_gate(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--root", str(self.root)],
            capture_output=True, text=True, timeout=15,
        )

    def test_clean_venue_passes(self) -> None:
        res = self.run_gate()
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("no_v5_identifiers: OK", res.stdout)

    def test_refuses_v5_filename_in_openwrt(self) -> None:
        (self.root / "openwrt" / "v5_helper.sh").write_text("#!/bin/sh\n", encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("path component 'v5_helper.sh' carries a V5 name", res.stderr)

    def test_refuses_v5_identifier_in_platform_src(self) -> None:
        (self.root / "src" / "lg6151m-fan" / "fan.c").write_text(
            "int v5_fan_speed(void) { return 1; }\n", encoding="utf-8"
        )
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("forbidden V5 identifier 'v5_fan_speed'", res.stderr)

    def test_every_managed_path_refuses_a_v5_name(self) -> None:
        """One case per path the gate judges (PR-6.6): a name written back into
        any of them turns it red, and a build generation like `dev5` does not."""
        cases = {
            "openwrt/kernel/v5-fix.patch": "path component 'v5-fix.patch'",
            "board/lg6151m/v5_board.dts": "path component 'v5_board.dts'",
            "tools/v5tool.py": "path component 'v5tool.py'",
            "tests/unit/v5_case.py": "path component 'v5_case.py'",
            ".github/workflows/v5.yml": "path component 'v5.yml'",
        }
        for name, expected in cases.items():
            with self.subTest(path=name):
                target = self.root / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("x\n", encoding="utf-8")
                res = self.run_gate()
                self.assertNotEqual(res.returncode, 0, name)
                self.assertIn(expected, res.stderr)
                target.unlink()
        makefile = self.root / "Makefile"
        makefile.write_text("v5_target:\n\t@true\n", encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("forbidden V5 identifier 'v5_target'", res.stderr)
        makefile.unlink()
        generation = self.root / "tests" / "data" / "trace-dev5.tsv"
        generation.parent.mkdir(parents=True, exist_ok=True)
        generation.write_text("x\n", encoding="utf-8")
        self.assertEqual(self.run_gate().returncode, 0, "dev5 is a build, not a V5 name")


if __name__ == "__main__":
    unittest.main(verbosity=2)
