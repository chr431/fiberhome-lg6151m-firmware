#!/usr/bin/env python3
"""The V6 kernel profile: the fragments are the profile, and a build must match.

ADR-0065 settles one field profile plus the carried hardening, merged
fail-closed into the target config before every kernel build. This is the
nightly tier's half: `v6_image_audit --kernel-profile` judges a built `.config`
against the fragments and refuses a departure, in a venue the test builds itself.
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "build" / "v6_image_audit.py"

PROFILE = (
    "CONFIG_USB_MTU3=y\n"
    "# CONFIG_USB_MTU3_HOST is not set\n"
    "CONFIG_USB_MTU3_GADGET=y\n"
)
HARDENING = (
    "CONFIG_STACKPROTECTOR_STRONG=y\n"
    "CONFIG_BUG_ON_DATA_CORRUPTION=y\n"
)


class V6KernelProfileTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.profile = self.root / "config-6.18-lg6151m.fragment"
        self.hardening = self.root / "config-6.18-hardening.fragment"
        self.config = self.root / "kernel.config"
        self.profile.write_text(PROFILE, encoding="utf-8")
        self.hardening.write_text(HARDENING, encoding="utf-8")

    def build(self, text: str) -> None:
        self.config.write_text(text, encoding="utf-8")

    def run_tool(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(TOOL), "--kernel-profile",
             "--kernel-config-file", str(self.config),
             "--fragments", str(self.profile), str(self.hardening)],
            capture_output=True, text=True, timeout=20)

    def test_a_config_that_matches_the_fragments_passes(self) -> None:
        self.build(PROFILE + HARDENING)
        res = self.run_tool()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("kernel profile OK", res.stdout)

    def test_a_symbol_the_fragment_sets_but_the_build_lacks_is_refused(self) -> None:
        """The build that skipped the hardening fragment is exactly this case."""
        self.build(PROFILE + "CONFIG_STACKPROTECTOR_STRONG=y\n")
        res = self.run_tool()
        self.assertEqual(res.returncode, 1, res.stdout)
        self.assertIn("CONFIG_BUG_ON_DATA_CORRUPTION: config-6.18-hardening.fragment sets y",
                      res.stdout)
        self.assertIn("no such symbol", res.stdout)

    def test_a_value_the_build_changed_is_refused(self) -> None:
        self.build((PROFILE + HARDENING).replace(
            "CONFIG_BUG_ON_DATA_CORRUPTION=y", "# CONFIG_BUG_ON_DATA_CORRUPTION is not set"))
        res = self.run_tool()
        self.assertEqual(res.returncode, 1, res.stdout)
        self.assertIn("sets y, the built .config has n", res.stdout)

    def test_a_symbol_this_kernel_does_not_define_is_not_a_deviation(self) -> None:
        """`is not set` for a symbol the kernel dropped is satisfied vacuously -
        the two USB_MTU3 lines in the tracked profile are that case."""
        self.build("CONFIG_USB_MTU3=y\nCONFIG_USB_MTU3_GADGET=y\n" + HARDENING)
        res = self.run_tool()
        self.assertEqual(res.returncode, 0, res.stdout)

    def test_the_tracked_fragments_do_not_contradict_each_other(self) -> None:
        """Three fragments, one profile: zero overlaps and zero conflicts (ADR-0065)."""
        seen: dict[str, tuple[str, str]] = {}
        for name in (
            "config-6.18-mt6990.fragment",
            "config-6.18-lg6151m.fragment",
            "config-6.18-hardening.fragment",
        ):
            path = ROOT / "openwrt" / "target" / name
            self.assertTrue(path.is_file(), name)
            for line in path.read_text(encoding="utf-8").splitlines():
                line = line.strip()
                if not line or line.startswith("#") and "is not set" not in line:
                    continue
                symbol, _, value = line.partition("=")
                if "is not set" in line:
                    symbol, value = line.split("is not set")[0].lstrip("# ").strip(), "n"
                if symbol in seen:
                    self.fail(f"duplicate kernel symbol {symbol}: {seen[symbol]} vs ({name}, {value})")
                seen[symbol] = (name, value)
        self.assertGreater(len(seen), 600, "the profile looks incomplete")


if __name__ == "__main__":
    unittest.main()
