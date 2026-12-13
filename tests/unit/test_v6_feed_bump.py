#!/usr/bin/env python3
"""Unit tests for tools/build/v6_feed_bump.py."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "build" / "v6_feed_bump.py"
FEEDS_LOCK = ROOT / "openwrt" / "feeds.lock"


def _pinned_commits() -> dict[str, str]:
    out: dict[str, str] = {}
    for line in FEEDS_LOCK.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        feed, _url, commit = line.split("\t")
        if feed == "feed":
            continue
        out[feed] = commit
    return out


class V6FeedBumpTests(unittest.TestCase):
    def test_report_current_offline_fixture(self) -> None:
        pins = _pinned_commits()
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fixture = td_path / "fixture.json"
            out = td_path / "report.json"
            fixture.write_text(json.dumps(pins), encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(TOOL), "--report", "--offline-fixture", str(fixture), "--json", str(out)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            doc = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(doc["feed_count"], len(pins))
            self.assertEqual(doc["drift_count"], 0)

    def test_report_detects_drift_and_fail_on_drift(self) -> None:
        pins = _pinned_commits()
        first_feed = next(iter(pins))
        pins[first_feed] = "0" * 40
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fixture = td_path / "fixture.json"
            out = td_path / "report.json"
            fixture.write_text(json.dumps(pins), encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(TOOL), "--report", "--offline-fixture", str(fixture), "--json", str(out), "--fail-on-drift"],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 1)
            doc = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(doc["drift_count"], 1)

    def test_missing_feed_in_fixture_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fixture = Path(td) / "fixture.json"
            fixture.write_text("{}", encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(TOOL), "--report", "--offline-fixture", str(fixture)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 2)


if __name__ == "__main__":
    unittest.main()
