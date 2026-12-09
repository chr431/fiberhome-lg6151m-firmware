import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import p26_gate  # noqa: E402


class P26GateTests(unittest.TestCase):
    def test_pass(self):
        files = {
            "rcs": b"#!/bin/sh\n",
            "passwd": b"root:x\ntoor:x\n",
            "shadow": b"root:!\ntoor:!\n",
        }
        result = p26_gate.evaluate(files, ["S98v5boot"], [])
        self.assertTrue(result["pass"])

    def test_missing_rcs(self):
        files = {"rcs": None, "passwd": b"toor:x\n", "shadow": b"toor:!\n"}
        result = p26_gate.evaluate(files, ["S98v5boot"], [])
        self.assertFalse(result["pass"])
        self.assertFalse(result["checks"]["rcs"])

    def test_missing_toor_shadow(self):
        files = {"rcs": b"x", "passwd": b"toor:x\n", "shadow": b"root:!\n"}
        result = p26_gate.evaluate(files, ["S98v5boot"], [])
        self.assertFalse(result["pass"])
        self.assertFalse(result["checks"]["toor_shadow"])

    def test_s99_present_fails(self):
        files = {"rcs": b"x", "passwd": b"toor:x\n", "shadow": b"toor:!\n"}
        result = p26_gate.evaluate(files, ["S98v5boot", "S99zmtk_boot_done"], [])
        self.assertFalse(result["pass"])
        self.assertFalse(result["checks"]["s99_absent"])

    def test_collect_root(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "etc/init.d").mkdir(parents=True)
            (root / "etc/rc.d").mkdir(parents=True)
            (root / "etc/init.d/rcS").write_text("x", encoding="utf-8")
            (root / "etc/passwd").write_text("toor:x\n", encoding="utf-8")
            (root / "etc/shadow").write_text("toor:!\n", encoding="utf-8")
            (root / "etc/rc.d/S98v5boot").write_text("x", encoding="utf-8")
            files, rcd, _ = p26_gate.collect(root, None)
            self.assertTrue(p26_gate.evaluate(files, rcd, [])["pass"])


if __name__ == "__main__":
    unittest.main()
