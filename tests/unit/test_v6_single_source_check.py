#!/usr/bin/env python3
"""Unit tests for tools/check/v6_single_source_check.py."""
from __future__ import annotations

import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

REGISTRY = (
    "# the overlay registry\n"
    "path\tkind\tsource\treason\n"
    "target/linux/mediatek/dts/board.dts\tcopy\tfile:openwrt/target/source.sh\t"
    "the board DT is copied from one tracked source\n"
    "package/theme\tfetch-unpack\tlock:theme-1.0\t"
    "the pinned theme is unpacked into package/\n"
    "version\twrite\tderived:version-from-pin\t"
    "the tree version is derived from the pin\n"
    "target/linux/mediatek/old/*old*\tremove\tpattern:*old*\t"
    "the foreign files are removed\n"
)

LOCK = (
    "name\turl\tref\tsha256\tlicense\tnotes\n"
    "theme-1.0\thttps://example.invalid/theme.tar.gz\tv1.0\t%s\tMIT\ttheme\n"
    % ("ab" * 32)
)


def load_module():
    spec = importlib.util.spec_from_file_location(
        "v6_single_source_check", ROOT / "tools" / "check" / "v6_single_source_check.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class V6SingleSourceCheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_module()

    def venue(self, registry: str = REGISTRY, source: bool = True) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        (root / "openwrt" / "target").mkdir(parents=True)
        (root / "openwrt" / "target" / "overlay.tsv").write_text(registry, encoding="utf-8")
        (root / "sources.lock").write_text(LOCK, encoding="utf-8")
        (root / "openwrt" / "feeds.lock").write_text(
            "feed\turl\tcommit\n", encoding="utf-8")
        if source:
            (root / "openwrt" / "target" / "source.sh").write_text(
                "#!/bin/sh\n", encoding="utf-8")
        return root

    def run_check(self, root: Path) -> tuple[str, int]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = self.mod.check(root)
        return out.getvalue(), rc

    def refused(self, root: Path, *fragments: str) -> str:
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1, printed)
        for fragment in fragments:
            self.assertIn(fragment, printed)
        return printed

    def test_named_sources_pass(self) -> None:
        printed, rc = self.run_check(self.venue())
        self.assertEqual(rc, 0, printed)
        self.assertIn("OK (4 rows, 2 files", printed)

    def test_rule_a_refuses_an_unregistered_file_under_target(self) -> None:
        root = self.venue()
        (root / "openwrt" / "target" / "stray.patch").write_text("x\n", encoding="utf-8")
        self.refused(root, "openwrt/target/stray.patch", "has no row")

    def test_rule_b_refuses_a_source_that_does_not_exist(self) -> None:
        registry = REGISTRY.replace("file:openwrt/target/source.sh",
                                    "file:openwrt/target/missing.sh")
        self.refused(self.venue(registry=registry, source=False),
                     "no such file: openwrt/target/missing.sh")

    def test_rule_b_refuses_an_empty_reason_and_unknown_source(self) -> None:
        registry = REGISTRY.replace("the tree version is derived from the pin", "")
        registry = registry.replace("derived:version-from-pin", "mystery:value")
        self.refused(self.venue(registry=registry),
                     "reason is empty", "not a source form this tool knows")

    def test_missing_empty_or_headerless_registry_is_refused(self) -> None:
        root = self.venue()
        (root / "openwrt" / "target" / "overlay.tsv").unlink()
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("openwrt/target/overlay.tsv: cannot read it", printed)

        root = self.venue(registry="")
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("empty", printed)

        root = self.venue(registry="path\tkind\nx\ty\n")
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("header must be", printed)


if __name__ == "__main__":
    unittest.main(verbosity=2)
