"""Tests for tools/build/wifi_overlay.py (the image's WiFi/firewall overlay)."""
import hashlib
import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOL = REPO / "tools" / "build" / "wifi_overlay.py"
CFG = REPO / "configs" / "wifi"


def load_tool():
    spec = importlib.util.spec_from_file_location("wifi_overlay", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha(text: bytes) -> str:
    return hashlib.sha256(text).hexdigest()


class InventoryTest(unittest.TestCase):
    def setUp(self):
        self.tool = load_tool()

    def test_inventory_is_the_single_owner_of_firmware_identity(self):
        rows = self.tool.firmware_rows(REPO)
        self.assertGreaterEqual(len(rows), 10)
        names = [r["name"] for r in rows]
        self.assertEqual(len(names), len(set(names)), "duplicate firmware name")
        for row in rows:
            self.assertTrue(row["path"].startswith("/lib/firmware/mediatek/mt7996/"))
            self.assertEqual(len(row["sha256"]), 64)
            int(row["bytes"])

    def test_hostapd_templates_carry_no_secret(self):
        for path in sorted(CFG.glob("*.conf")):
            text = path.read_text(encoding="utf-8")
            for key in ("wpa_psk=", "wpa_passphrase=", "sae_password="):
                self.assertNotIn(key, text, f"{path.name} carries {key}")

    def test_size_and_hash_mismatches_fail_closed(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            probe = root / "blob"
            probe.write_bytes(b"abcd")
            good = sha(b"abcd")
            self.assertEqual(self.tool.verified_source(root, "blob", 4, good), probe)
            with self.assertRaises(self.tool.OverlayError):
                self.tool.verified_source(root, "blob", 5, good)
            with self.assertRaises(self.tool.OverlayError):
                self.tool.verified_source(root, "blob", 4, "0" * 64)
            with self.assertRaises(self.tool.OverlayError):
                self.tool.verified_source(root, "missing", 4, good)

    def test_selftest_runs_without_local_artifacts(self):
        self.assertEqual(self.tool.selftest(), 0)


# CI materializes _local for the leak terms, so the directory alone is not proof
# that the source-built hostapd exists; gate on the artifact itself.
_SOURCE_BUILT_HOSTAPD = REPO / "_local" / "build" / "source-built-wifi" / "hostapd" / "hostapd"


@unittest.skipUnless(_SOURCE_BUILT_HOSTAPD.is_file(),
                     "no source-built hostapd on this host")
class LocalArtifactsTest(unittest.TestCase):
    def setUp(self):
        self.tool = load_tool()

    def test_plan_verifies_every_pinned_input(self):
        items = self.tool.plan(REPO)
        dests = [i["dest"] for i in items]
        self.assertIn("usr/sbin/hostapd", dests)
        self.assertIn("usr/sbin/nft", dests)
        self.assertIn("lib/firmware/regulatory.db", dests)
        self.assertIn("lib/firmware/regulatory.db.p7s", dests)
        # No vendor userspace any more (2026-11-16): v5wifid replaces iw and
        # comes from tools/build/build_net.sh through --bin-dir, not from here.
        self.assertNotIn("usr/sbin/iw", dests)
        self.assertNotIn("usr/lib/libnl-tiny.so.1", dests)
        self.assertFalse([d for d in dests if d.startswith("usr/lib/")],
                         "the overlay must stage no library: the image is static")
        module = [d for d in dests if d.endswith("mt7996e.ko")]
        self.assertEqual(len(module), 1)
        self.assertIn("6.18.44-v5", module[0])
        for item in items:
            self.assertEqual(hashlib.sha256(item["src"].read_bytes()).hexdigest(),
                             item["sha256"])


if __name__ == "__main__":
    unittest.main()
