import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import lk_write  # noqa: E402


class LKWriteTests(unittest.TestCase):
    def test_selftest(self):
        self.assertEqual(lk_write.selftest(), 0)

    def test_b64_roundtrip(self):
        payload = bytes(range(256)) * 3
        lines = lk_write.b64_lines(payload)
        import base64
        self.assertEqual(base64.decodebytes(("\n".join(lines) + "\n").encode()), payload)
        self.assertTrue(all(len(line) <= 76 for line in lines))

    def test_marker_is_echo_immune(self):
        # the echoed command line only ever contains the literal "$?"
        self.assertEqual(lk_write.marker(3), "echo __WOK3_$?")
        self.assertTrue(lk_write.echoes_marker("echo __WOK3_$?\r\n", 3))
        self.assertFalse(lk_write.echoes_marker("__WOK3_0\r\n", 3))

    def test_confirmed_line_uses_semicolon_not_and(self):
        cmd = lk_write.confirmed_line(9, "AAAA")
        self.assertIn(">>/mnt/w.b64", cmd)
        self.assertIn("echo __WOK9_$?", cmd)
        self.assertNotIn("&&", cmd)

    def test_safe_remote(self):
        self.assertEqual(lk_write.safe_remote("gw/v2.sh"), "gw/v2.sh")
        for bad in ["/etc/passwd", "../x", "a/../../b", "", "d/"]:
            with self.assertRaises(ValueError):
                lk_write.safe_remote(bad)

    def test_data_path_and_no_block_device(self):
        self.assertEqual(lk_write.data_path("v5/x.sh"), "/mnt/data/v5/x.sh")
        self.assertNotIn("of=/dev", lk_write.decode_command("x.sh"))
        self.assertIn("md5sum /mnt/data/x.sh", lk_write.decode_command("x.sh"))

    def test_parse_md5(self):
        text = "d41d8cd98f00b204e9800998ecf8427e  /mnt/data/x\n"
        self.assertEqual(lk_write.parse_md5(text), "d41d8cd98f00b204e9800998ecf8427e")
        self.assertIsNone(lk_write.parse_md5("no hash"))


if __name__ == "__main__":
    unittest.main()
