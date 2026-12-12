#!/usr/bin/env python3
"""Unit tests for tools/check/wheelcheck.py."""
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


def load_module():
    spec = importlib.util.spec_from_file_location(
        "v5_wheelcheck", ROOT / "tools" / "check" / "wheelcheck.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class WheelcheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_module()

    def venue(self, files: dict[str, str]) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        for rel, body in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(body, encoding="utf-8")
        return root

    def run_check(self, root: Path) -> tuple[str, int]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = self.mod.check(root)
        return out.getvalue(), rc

    def test_clean_fixture_passes(self) -> None:
        root = self.venue({
            "src/v5webd/cred.c": "void v5cred_hash_pw(void) {}\n",
            "tools/build/build_services.sh": (
                'COMMON="src/common/lg_json.c"\n'
                '"$CC" -o "$OUT/v5webd" $COMMON src/v5webd/cred.c\n'
            ),
        })
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 0, printed)

    def test_hand_rolled_crypto_outside_allowlist_refused(self) -> None:
        for sym in ("sha256_block", "ct_equal", "hmac_key", "pbkdf2_sha256"):
            with self.subTest(sym=sym):
                root = self.venue({
                    "src/v5webd/evil.c": f"static void {sym}(void) {{}}\n",
                })
                printed, rc = self.run_check(root)
                self.assertNotEqual(rc, 0)
                self.assertIn(sym, printed)

    def test_allowlisted_v5hash_passes(self) -> None:
        root = self.venue({
            "src/common/lg_hash.c": "static void sha256_block(void) {}\n",
        })
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 0, printed)

    def test_new_double_json_binary_refused_legacy_allowed(self) -> None:
        root = self.venue({
            "tools/build/build_net.sh": (
                'COMMON="src/v5netd/netjson.c"\n'
                '"$CC" $COMMON src/common/lg_json.c -o "$OUT/v5uplink"\n'
                '"$CC" $COMMON src/common/lg_json.c -o "$OUT/v5newbin"\n'
            ),
        })
        printed, rc = self.run_check(root)
        self.assertNotEqual(rc, 0)
        self.assertIn("v5newbin", printed)
        self.assertNotIn("v5uplink", printed)


if __name__ == "__main__":
    unittest.main(verbosity=2)
