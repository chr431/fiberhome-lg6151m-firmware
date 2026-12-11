#!/usr/bin/env python3
"""Unit tests for openwrt/scripts/v6_prepare_tree.sh's read-only modes."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "openwrt" / "scripts" / "v6_prepare_tree.sh"

BASE = "a40df9a5afb46716dea799acea69f17480df4d82"
TREE = "34e5db28f590e267eaa784c6e18ab2ef8fa5b152"
DIGEST = "68e1be16009a98baf6577b8522f42cca5fe2fe8d7b189ee6eccf0833c1c131a3"
PACKAGES = "8042af2ba8fa9a827734fe5484d5c114c11cf10e"
LUCI = "091aa6e870937e44f49c8f0a5e335cdfd4be555b"
ROUTING = "ea8633da9c461a9bdc62a0323439d31180762e03"


class V6PrepareTreeTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / "openwrt" / "target").mkdir(parents=True)
        (self.root / "sources.lock").write_text(
            "name\turl\tref\tsha256\tlicense\tnotes\n"
            "openwrt-mt6990\thttps://example.invalid/base.tar.gz\t%s\t%s\tGPL-2.0\t"
            "test pin; tree=%s\n" % (BASE, DIGEST, TREE),
            encoding="utf-8",
        )
        (self.root / "openwrt" / "feeds.lock").write_text(
            "feed\turl\tcommit\n"
            "packages\thttps://example.invalid/packages.git\t%s\n"
            "luci\thttps://example.invalid/luci.git\t%s\n"
            "routing\thttps://example.invalid/routing.git\t%s\n"
            % (PACKAGES, LUCI, ROUTING),
            encoding="utf-8",
        )
        (self.root / "openwrt" / "target" / "overlay.tsv").write_text(
            "path\tkind\tsource\treason\n"
            "target/linux/mediatek/dts/board.dts\tcopy\tfile:openwrt/target/source.sh\t"
            "the board DT is copied from one tracked source\n"
            "version\twrite\tderived:version-from-pin\t"
            "the tree version is derived from the pin\n",
            encoding="utf-8",
        )
        (self.root / "feeddir").mkdir()

    def run_script(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["bash", str(SCRIPT), *args, "--root", str(self.root)],
            capture_output=True, text=True, timeout=20, cwd=str(ROOT),
        )

    def snapshot(self) -> list[str]:
        return sorted(path.relative_to(self.root).as_posix()
                      for path in self.root.rglob("*"))

    def test_plan_lists_the_pin_registry_and_feeds_and_writes_nothing(self) -> None:
        before = self.snapshot()
        result = self.run_script("--plan")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("plan: base tree openwrt-mt6990 " + BASE, result.stdout)
        self.assertIn("row: target/linux/mediatek/dts/board.dts (copy)", result.stdout)
        self.assertIn("src-git packages https://example.invalid/packages.git^" + PACKAGES,
                      result.stdout)
        self.assertIn("no local feed", result.stdout)
        self.assertIn("nothing was written", result.stdout)
        self.assertEqual(self.snapshot(), before)

    def test_plan_names_a_local_feed_when_one_is_given(self) -> None:
        result = self.run_script("--plan", "--feed", str(self.root / "feeddir"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("src-link lg6151m " + str(self.root / "feeddir"), result.stdout)

    def test_from_zero_refuses_a_destination_that_already_exists(self) -> None:
        dest = self.root / "dest"
        dest.mkdir()
        result = self.run_script("--from-zero", "--dest", str(dest))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("destination already exists", result.stderr)
        self.assertTrue(dest.is_dir())

    def test_plan_refuses_a_lock_row_without_a_tree_note(self) -> None:
        (self.root / "sources.lock").write_text(
            "name\turl\tref\tsha256\tlicense\tnotes\n"
            "openwrt-mt6990\thttps://example.invalid/base.tar.gz\t%s\t%s\tGPL-2.0\t"
            "no tree note here\n" % (BASE, DIGEST),
            encoding="utf-8",
        )
        result = self.run_script("--plan")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no tree=<sha> note", result.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
