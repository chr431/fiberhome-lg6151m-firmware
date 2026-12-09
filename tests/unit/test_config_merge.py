import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import config_merge  # noqa: E402


class ConfigMergeTests(unittest.TestCase):
    def test_numeric_values(self):
        self.assertEqual(config_merge.parse_value("64"), "64")
        self.assertEqual(config_merge.parse_value("0x1000"), "0x1000")
        self.assertEqual(config_merge.parse_value('"v5"'), '"v5"')

    def test_include_and_override(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "base").write_text("CONFIG_A=y\n# CONFIG_B is not set\n", encoding="utf-8")
            (root / "inc.conf").write_text("CONFIG_B=m\nCONFIG_C=64\n", encoding="utf-8")
            (root / "profile.conf").write_text("@include inc.conf\nCONFIG_A=n\n", encoding="utf-8")
            base = config_merge.read_base(root / "base")
            overlay = config_merge.read_fragment(root / "profile.conf")
            values = {**base.values, **overlay.values}
            self.assertEqual(values["CONFIG_A"], "n")
            self.assertEqual(values["CONFIG_B"], "m")
            self.assertEqual(values["CONFIG_C"], "64")

    def test_conflict_fails(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "p.conf").write_text("CONFIG_A=y\nCONFIG_A=n\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                config_merge.read_fragment(root / "p.conf")

    def test_include_cycle_fails(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "a.conf").write_text("@include b.conf\n", encoding="utf-8")
            (root / "b.conf").write_text("@include a.conf\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                config_merge.read_fragment(root / "a.conf")

    def test_verify_mismatch(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out = root / "out"
            out.write_text("CONFIG_A=y\n# CONFIG_B is not set\n", encoding="utf-8")
            requested = config_merge.Layer(values={"CONFIG_A": "y", "CONFIG_B": "n"})
            self.assertEqual(config_merge.verify(out, requested), [])
            requested.values["CONFIG_B"] = "y"
            self.assertTrue(config_merge.verify(out, requested))


if __name__ == "__main__":
    unittest.main()
