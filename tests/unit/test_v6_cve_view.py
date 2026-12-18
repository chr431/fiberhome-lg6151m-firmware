#!/usr/bin/env python3
"""Unit tests for tools/build/v6_cve_view.py and tools/check/cvecheck.py --v6-view."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "build" / "v6_cve_view.py"
CVECHECK = ROOT / "tools" / "check" / "cvecheck.py"


def _sample_audit(path: Path) -> None:
    doc = {
        "schema": "lg6151m.v6.image_audit.v1",
        "sections": {
            "licenses": {
                "entries": [
                    {"name": "busybox", "version": "1.37.0-r1", "licenses": ["GPL-2.0-only"]},
                    {"name": "lg6151m-slot", "version": "1.0.0-r1", "licenses": ["GPL-2.0-only"]},
                    {"name": "luci-theme-aurora", "version": "1.4.4-r20261209", "licenses": ["Apache-2.0"]},
                ]
            }
        },
    }
    path.write_text(json.dumps(doc), encoding="utf-8")


class V6CveViewTests(unittest.TestCase):
    def test_generates_sorted_tsv_and_check_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            audit = td_path / "audit.json"
            out = td_path / "v6-cve-view.tsv"
            _sample_audit(audit)

            res = subprocess.run(
                [sys.executable, str(TOOL), "--audit", str(audit), "--out", str(out)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            lines = out.read_text(encoding="utf-8").splitlines()
            self.assertEqual(lines[0], "package\tversion\tlicenses\tsource_pin")
            self.assertEqual(len(lines), 4)
            self.assertIn("busybox\t1.37.0-r1\tGPL-2.0-only\topenwrt-upstream", lines[1])
            self.assertIn("lg6151m-slot\t1.0.0-r1\tGPL-2.0-only\trepo-feed", lines[2])
            self.assertIn("luci-theme-aurora\t1.4.4-r20261209\tApache-2.0\tluci-theme-aurora-1e0488f3", lines[3])

            chk = subprocess.run(
                [sys.executable, str(TOOL), "--audit", str(audit), "--out", str(out), "--check"],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(chk.returncode, 0, chk.stderr)

    def test_check_fails_on_empty_audit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            audit = Path(td) / "empty.json"
            audit.write_text(json.dumps({"sections": {}}), encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(TOOL), "--audit", str(audit), "--check"],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(res.returncode, 0)

    def test_cvecheck_accepts_valid_v6_view_and_rejects_empty(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            audit = td_path / "audit.json"
            out = td_path / "v6-cve-view.tsv"
            _sample_audit(audit)
            subprocess.run(
                [sys.executable, str(TOOL), "--audit", str(audit), "--out", str(out)],
                check=True, capture_output=True,
            )

            res = subprocess.run(
                [sys.executable, str(CVECHECK), "--root", str(ROOT), "--v6-view", str(out)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("v6-view OK (3 packages)", res.stdout)

            bad = td_path / "bad.tsv"
            bad.write_text("package\tversion\tlicenses\tsource_pin\n", encoding="utf-8")
            bad_res = subprocess.run(
                [sys.executable, str(CVECHECK), "--root", str(ROOT), "--v6-view", str(bad)],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(bad_res.returncode, 0)


if __name__ == "__main__":
    unittest.main()
