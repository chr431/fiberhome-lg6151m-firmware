"""tools/build/module_closure.py - a shipped module set must close.

The defect it exists for: g18's first flash shipped five WiFi modules, the carry
layer had made `RFKILL_FULL` a module, `cfg80211.ko` needed seven `rfkill_*`
symbols and no `rfkill.ko` was shipped - so `modprobe mt7996e` failed with
`Unknown symbol rfkill_alloc` and the radio never came up (2026-11-25). With
`CONFIG_MODVERSIONS` off nothing at build time noticed.

The analysis is pure, so the venue is a dict: exports per module, what each
module defines, what each module needs.
"""
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import module_closure  # noqa: E402

SYMVERS = "\n".join([
    "0x00000000\tkmalloc\tsome/obj\tEXPORT_SYMBOL\t",
    "0x00000000\tregister_netdev\tvmlinux\tEXPORT_SYMBOL\t",
    "0x00000000\tieee80211_alloc_hw\tnet/mac80211/mac80211\tEXPORT_SYMBOL\t",
]) + "\n"


class ParseTests(unittest.TestCase):
    def test_a_symbol_can_have_several_providers(self):
        providers = module_closure.parse_symvers(SYMVERS + "0x0\tkmalloc\tvmlinux\tEXPORT_SYMBOL\t\n")
        self.assertEqual(providers["kmalloc"], {"some/obj", "vmlinux"})

    def test_the_module_column_is_the_provider(self):
        providers = module_closure.parse_symvers(SYMVERS)
        self.assertIn("vmlinux", providers["register_netdev"])
        self.assertEqual(providers["ieee80211_alloc_hw"], {"net/mac80211/mac80211"})


class AnalyseTests(unittest.TestCase):
    def test_a_symbol_from_vmlinux_is_resolved(self):
        missing = module_closure.analyse(
            {"register_netdev": {"vmlinux"}},
            {"a.ko": {"a_export"}},
            {"a.ko": {"register_netdev"}})
        self.assertEqual(missing, {})

    def test_a_symbol_from_another_shipped_module_is_resolved(self):
        missing = module_closure.analyse(
            {},
            {"a.ko": {"a_export"}, "b.ko": set()},
            {"b.ko": {"a_export"}})
        self.assertEqual(missing, {})

    def test_a_symbol_from_a_module_that_does_not_ship_is_a_hole(self):
        # The g18 shape: rfkill_alloc is exported by net/rfkill/rfkill, which is
        # not in the shipped set, and cfg80211 needs it.
        missing = module_closure.analyse(
            {"rfkill_alloc": {"net/rfkill/rfkill"}},
            {"cfg80211.ko": {"cfg80211_export"}},
            {"cfg80211.ko": {"rfkill_alloc", "cfg80211_export"}})
        self.assertEqual(missing, {"cfg80211.ko": ["rfkill_alloc"]})

    def test_a_module_that_closes_reports_nothing(self):
        missing = module_closure.analyse(
            {"rfkill_alloc": {"vmlinux"}},
            {"cfg80211.ko": set()},
            {"cfg80211.ko": {"rfkill_alloc"}})
        self.assertEqual(missing, {})


if __name__ == "__main__":
    unittest.main()
