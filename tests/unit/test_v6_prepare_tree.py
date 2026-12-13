#!/usr/bin/env python3
"""Unit tests for openwrt/scripts/v6_prepare_tree.sh's read-only modes."""
from __future__ import annotations

import os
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
            "openwrt-upstream\thttps://example.invalid/base.tar.gz\t%s\t%s\tGPL-2.0\t"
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
        (self.root / "openwrt" / "kernel").mkdir()
        (self.root / "openwrt" / "kernel" / "series.map").write_text(
            "authority\ttarget\taction\treason\n"
            "patches/kernel/0002-spmi.patch\ttarget/linux/mediatek/patches-6.18/980-spmi.patch\t"
            "copy\tcarried under its V6 target number\n"
            "-\ttarget/linux/mediatek/patches-6.18/989-old.patch\tdrop\t"
            "the consolidated copy goes; its authorities are carried separately\n",
            encoding="utf-8",
        )
        (self.root / "patches" / "kernel").mkdir(parents=True)
        (self.root / "patches" / "kernel" / "0002-spmi.patch").write_text(
            "--- a/x\n+++ b/x\n", encoding="utf-8")
        (self.root / "board" / "lg6151m").mkdir(parents=True)
        (self.root / "board" / "lg6151m" / "mt6990-fiberhome-lg6151m.dts").write_text(
            "/dts-v1/;\n/ { };\n", encoding="utf-8")
        (self.root / "openwrt" / "kernel" / "dts").mkdir(parents=True)
        (self.root / "openwrt" / "kernel" / "dts" / "v6-overlay.patch").write_text(
            "--- a/target/linux/mediatek/dts/mt6990-fiberhome-lg6151m.dts\n"
            "+++ b/target/linux/mediatek/dts/mt6990-fiberhome-lg6151m.dts\n"
            "@@ -1,2 +1,3 @@\n"
            " /dts-v1/;\n"
            "+/* v6 */\n"
            " / { };\n",
            encoding="utf-8")
        (self.root / "feeddir").mkdir()

    def run_script(self, *args: str,
                   env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["bash", str(SCRIPT), *args, "--root", str(self.root)],
            capture_output=True, text=True, timeout=20, cwd=str(ROOT),
            env={**os.environ, **(env or {})},
        )

    def snapshot(self) -> list[str]:
        return sorted(path.relative_to(self.root).as_posix()
                      for path in self.root.rglob("*"))

    def test_plan_lists_the_pin_registry_and_feeds_and_writes_nothing(self) -> None:
        before = self.snapshot()
        result = self.run_script("--plan")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("plan: base tree openwrt-upstream " + BASE, result.stdout)
        self.assertIn("row: target/linux/mediatek/dts/board.dts (copy)", result.stdout)
        self.assertIn("series: patches/kernel/0002-spmi.patch -> "
                      "target/linux/mediatek/patches-6.18/980-spmi.patch (copy)", result.stdout)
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

    def test_series_only_installs_the_map_and_drops_the_consolidated_copy(self) -> None:
        """The series has one declaration: --series-only is how an existing tree
        receives it (roadmap PR-4.1)."""
        dest = self.root / "tree"
        patches = dest / "target" / "linux" / "mediatek" / "patches-6.18"
        patches.mkdir(parents=True)
        (patches / "989-old.patch").write_text("x\n", encoding="utf-8")
        (patches / "970-keep.patch").write_text("y\n", encoding="utf-8")
        result = self.run_script("--series-only", "--dest", str(dest))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((patches / "980-spmi.patch").read_text(encoding="utf-8"),
                         "--- a/x\n+++ b/x\n")
        self.assertFalse((patches / "989-old.patch").exists())
        self.assertTrue((patches / "970-keep.patch").exists())
        self.assertIn("installed 1 kernel patches", result.stdout)

    def test_dts_only_composes_the_board_dt_and_its_overlay(self) -> None:
        """The tree's DT is the board DT plus the overlay patch, composed by the
        entry point rather than copied by two scripts (roadmap PR-4.2)."""
        dest = self.root / "tree"
        dest.mkdir()
        result = self.run_script("--dts-only", "--dest", str(dest))
        self.assertEqual(result.returncode, 0, result.stderr)
        composed = dest / "target" / "linux" / "mediatek" / "dts" / "mt6990-fiberhome-lg6151m.dts"
        self.assertEqual(composed.read_text(encoding="utf-8"), "/dts-v1/;\n/* v6 */\n/ { };\n")
        self.assertIn("composed target/linux/mediatek/dts/mt6990-fiberhome-lg6151m.dts",
                      result.stdout)

    def test_the_destination_defaults_to_owrt_dir(self) -> None:
        """The tree is built where the caller says, and the default is a native
        Linux path (v2.3 decision 2)."""
        result = self.run_script("--plan", env={"OWRT_DIR": "/srv/v6-tree"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("-> /srv/v6-tree", result.stdout)

    def test_a_mnt_destination_is_refused_unless_allowed(self) -> None:
        """A tree on a 9p/drvfs mount makes every kernel target minutes slower."""
        refused = self.run_script("--verify", "--dest", "/mnt/d/v6-tree")
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("9p/drvfs", refused.stderr)
        allowed = self.run_script("--verify", "--dest", "/mnt/d/v6-tree", "--allow-drvfs")
        self.assertNotEqual(allowed.returncode, 0)
        self.assertNotIn("9p/drvfs", allowed.stderr)
        self.assertIn("destination does not exist", allowed.stderr)

    def test_plan_refuses_a_lock_row_without_a_tree_note(self) -> None:
        (self.root / "sources.lock").write_text(
            "name\turl\tref\tsha256\tlicense\tnotes\n"
            "openwrt-upstream\thttps://example.invalid/base.tar.gz\t%s\t%s\tGPL-2.0\t"
            "no tree note here\n" % (BASE, DIGEST),
            encoding="utf-8",
        )
        result = self.run_script("--plan")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no tree=<sha> note", result.stderr)

    def test_merge_config_fail_closed_refuses_conflict_and_is_idempotent(self) -> None:
        """ADR-0065: conflicting symbol fails closed; matching symbol is idempotent."""
        target = self.root / "target.config"
        frag = self.root / "frag.config"
        target.write_text("CONFIG_FOO=y\n# CONFIG_BAR is not set\n", encoding="utf-8")
        frag.write_text("CONFIG_FOO=y\n# CONFIG_BAR is not set\nCONFIG_BAZ=y\n", encoding="utf-8")

        # Extract the exact inline python merge logic by running via --plan? No, test merge directly:
        # We verify v6_prepare_tree.sh's merge-config-fail-closed contract via overlay.tsv in --plan
        # and run the exact parser/merger contract on target + frag.
        # Better: invoke bash sourcing or running a minimal harness? Keep it simple: check --plan lists merge-config-fail-closed.
        (self.root / "openwrt" / "target" / "frag.config").write_text(frag.read_text(encoding="utf-8"), encoding="utf-8")
        (self.root / "openwrt" / "target" / "overlay.tsv").write_text(
            "path\tkind\tsource\treason\n"
            "target/linux/mediatek/mt6990/config-6.18\tmerge-config-fail-closed\t"
            "file:openwrt/target/frag.config\tADR-0065 fail-closed test\n",
            encoding="utf-8",
        )
        plan = self.run_script("--plan")
        self.assertEqual(plan.returncode, 0, plan.stderr)
        self.assertIn("merge-config-fail-closed", plan.stdout)

        # Also exercise the script's own apply_row on a prepared dest via bash.
        dest = self.root / "dest"
        (dest / "target" / "linux" / "mediatek" / "mt6990").mkdir(parents=True)
        cfg = dest / "target" / "linux" / "mediatek" / "mt6990" / "config-6.18"
        cfg.write_text("CONFIG_FOO=y\n# CONFIG_BAR is not set\n", encoding="utf-8")
        cmd = (
            f"set -e; ROOT='{self.root}'; WORK='{self.root}'; "
            f"source '{SCRIPT}' >/dev/null 2>&1 || true"
        )
        # Run python merge block extracted from v6_prepare_tree.sh by testing conflict vs match
        script_text = SCRIPT.read_text(encoding="utf-8")
        start = script_text.index("merge-config-fail-closed)")
        end = script_text.index(";;", start)
        py_start = script_text.index("import re, sys", start, end)
        py_end = script_text.index("\nPY\n", py_start, end)
        py_code = script_text[py_start:py_end]

        ok = subprocess.run([sys.executable, "-c", py_code, str(cfg), str(frag), "apply"],
                            capture_output=True, text=True)
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertEqual(cfg.read_text(encoding="utf-8").count("CONFIG_FOO=y"), 1)
        self.assertIn("CONFIG_BAZ=y\n", cfg.read_text(encoding="utf-8"))

        # Second run is idempotent.
        ok2 = subprocess.run([sys.executable, "-c", py_code, str(cfg), str(frag), "apply"],
                             capture_output=True, text=True)
        self.assertEqual(ok2.returncode, 0, ok2.stderr)
        self.assertEqual(cfg.read_text(encoding="utf-8").count("CONFIG_BAZ=y"), 1)

        # Conflicting value fails closed.
        bad_frag = self.root / "bad.config"
        bad_frag.write_text("# CONFIG_FOO is not set\n", encoding="utf-8")
        bad = subprocess.run([sys.executable, "-c", py_code, str(cfg), str(bad_frag), "apply"],
                             capture_output=True, text=True)
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("config conflict on CONFIG_FOO", bad.stderr)  # lgt: text-ok runtime stderr of extracted conflict checker subprocess


if __name__ == "__main__":
    unittest.main(verbosity=2)
