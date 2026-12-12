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
            "src/common\nsrc/lg6151m-fan\npatches/kernel\nboard/lg6151m\n",
            encoding="utf-8",
        )
        (self.root / "src" / "common").mkdir(parents=True)
        (self.root / "src" / "lg6151m-fan").mkdir(parents=True)
        (self.root / "patches" / "kernel").mkdir(parents=True)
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
        self.assertIn("path component 'v5_helper.sh' contains 'v5'", res.stderr)

    def test_refuses_v5_identifier_in_platform_src(self) -> None:
        (self.root / "src" / "lg6151m-fan" / "fan.c").write_text(
            "int v5_fan_speed(void) { return 1; }\n", encoding="utf-8"
        )
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("forbidden V5 identifier 'v5_fan_speed'", res.stderr)

    def test_refuses_v5_filename_in_patches(self) -> None:
        (self.root / "patches" / "kernel" / "0001-v5-fix.patch").write_text("", encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("path component '0001-v5-fix.patch' contains 'v5'", res.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
