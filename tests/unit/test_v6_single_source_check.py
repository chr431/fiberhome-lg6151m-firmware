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

    def venue(self, registry: str = REGISTRY, source: bool = True,
              mt6990_patch: str = "9815-spmi.patch",
              mt76_patch: str = "998-mt7996.patch") -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        (root / "openwrt" / "target" / "mt6990" / "patches-6.18").mkdir(parents=True)
        (root / "openwrt" / "target" / "mt76" / "patches").mkdir(parents=True)
        (root / "openwrt" / "target" / "overlay.tsv").write_text(registry, encoding="utf-8")
        if mt6990_patch:
            (root / "openwrt" / "target" / "mt6990" / "patches-6.18" / mt6990_patch).write_text(
                "--- a/x\n+++ b/x\n", encoding="utf-8")
        if mt76_patch:
            (root / "openwrt" / "target" / "mt76" / "patches" / mt76_patch).write_text(
                "--- a/y\n+++ b/y\n", encoding="utf-8")
        (root / "VERSION").write_text("6.0.0-alpha.1.dev.1\n", encoding="utf-8")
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
        printed, rc = self.run_check(self.venue(
            registry=REGISTRY
            + "target/linux/mediatek/patches-6.18\tcopy-dir\tdir:openwrt/target/mt6990/patches-6.18\tmt6990 patches\n"
            + "package/kernel/mt76/patches\tcopy-dir\tdir:openwrt/target/mt76/patches\tmt76 patches\n"
        ))
        self.assertEqual(rc, 0, printed)
        self.assertIn("OK (6 rows, 4 files", printed)
        self.assertIn("2 kernel patch(es)", printed)

    def test_rule_a_refuses_an_unregistered_file_under_target(self) -> None:
        root = self.venue()
        (root / "openwrt" / "target" / "stray.patch").write_text("x\n", encoding="utf-8")
        self.refused(root, "openwrt/target/stray.patch", "has no row")
        # a second copy is the same defect in the shape a stale duplicate takes
        root = self.venue()
        (root / "openwrt" / "target" / "copy.sh").write_bytes(
            (root / "openwrt" / "target" / "source.sh").read_bytes())
        self.refused(root, "byte-identical to openwrt/target/copy.sh: one fact, one place")
        # a static subtarget config-6.18 under openwrt/target is forbidden (must be synthesized)
        root = self.venue()
        (root / "openwrt" / "target" / "config-6.18").write_text("CONFIG_FOO=y\n", encoding="utf-8")
        self.refused(root, "static subtarget config-6.18 is forbidden")
        # defconfig must not declare CONFIG_KERNEL_* symbols (ADR-0065)
        root = self.venue()
        (root / "openwrt" / "configs").mkdir(parents=True)
        (root / "openwrt" / "configs" / "lg6151m-v6.defconfig").write_text(
            "CONFIG_TARGET_mediatek=y\nCONFIG_KERNEL_SLUB_DEBUG=y\n", encoding="utf-8")
        self.refused(root, "CONFIG_KERNEL_SLUB_DEBUG belongs in kernel fragments")
        # overlapping kernel fragments must be refused
        dup_reg = (
            REGISTRY
            + "target/linux/mediatek/mt6990/config-6.18\tmerge-config-fail-closed\tfile:openwrt/target/a.frag\ta\n"
            + "target/linux/mediatek/mt6990/config-6.18\tmerge-config-fail-closed\tfile:openwrt/target/b.frag\tb\n"
        )
        root = self.venue(registry=dup_reg)
        (root / "openwrt" / "target" / "a.frag").write_text("CONFIG_FOO=y\n", encoding="utf-8")
        (root / "openwrt" / "target" / "b.frag").write_text("CONFIG_FOO=y\n", encoding="utf-8")
        self.refused(root, "duplicate kernel symbol CONFIG_FOO")

    def test_rule_b_refuses_a_source_that_does_not_exist(self) -> None:
        registry = REGISTRY.replace("file:openwrt/target/source.sh",
                                    "file:openwrt/target/missing.sh")
        self.refused(self.venue(registry=registry, source=False),
                     "no such file: openwrt/target/missing.sh")
        # duplicate and out-of-range kernel patch numbering must be refused
        root = self.venue()
        pdir = root / "openwrt" / "target" / "mt6990" / "patches-6.18"
        (pdir / "9815-second.patch").write_text("--- a/z\n+++ b/z\n", encoding="utf-8")
        (pdir / "972a-legacy.patch").write_text("--- a/w\n+++ b/w\n", encoding="utf-8")
        self.refused(root, "duplicate numeric prefix 9815", "does not match 9800..9999 naming rule")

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

        root = self.venue()
        (root / "openwrt" / "target" / "mt6990" / "patches-6.18" / "9815-spmi.patch").unlink()
        (root / "openwrt" / "target" / "mt6990" / "patches-6.18").rmdir()
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("openwrt/target/mt6990/patches-6.18: missing patch directory", printed)

        root = self.venue(registry="")
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("empty", printed)

        root = self.venue(registry="path\tkind\nx\ty\n")
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("header must be", printed)

        # a second VERSION is a version that will drift from the one the build reads
        root = self.venue()
        (root / "docs").mkdir()
        (root / "docs" / "VERSION").write_text("6.0.0-alpha.2.dev.1\n", encoding="utf-8")
        self.refused(root, "VERSION: the tree must carry exactly one VERSION file at the root",
                     "docs/VERSION")


if __name__ == "__main__":
    unittest.main(verbosity=2)
