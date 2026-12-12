import base64
import os
import shutil
import subprocess
import sys
import tempfile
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
        # The line the decoder test exercises is the line the device gets.
        self.assertIn(lk_write.decode_shell("/mnt/w.b64", "/mnt/data/x.sh"),
                      lk_write.decode_command("x.sh"))

    def test_parse_md5(self):
        text = "d41d8cd98f00b204e9800998ecf8427e  /mnt/data/x\n"
        self.assertEqual(lk_write.parse_md5(text), "d41d8cd98f00b204e9800998ecf8427e")
        self.assertIsNone(lk_write.parse_md5("no hash"))


class DecodeTest(unittest.TestCase):
    """The decoder line: openssl first, BusyBox base64 second, awk where neither
    exists.

    V6's BusyBox has no openssl and no base64 (measured 2026-12-12), so a plan
    upload there produced an empty file and lk_flash vetoed it. The shell line
    is run here with a PATH that holds only the decoders a stand-in box has:
    the same line, the same `||` chain, no device.
    """

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)

    def _bin(self, names):
        """A PATH directory with exactly |names| available as commands."""
        where = self.dir / ("bin-" + ("-".join(names) or "empty"))
        where.mkdir(exist_ok=True)
        for name in names:
            target = where / name
            if name == "awk":
                # The real awk: the point is the program, not a stand-in.
                os.symlink(shutil.which("awk"), target)
            else:
                target.write_text("#!/bin/sh\necho %s\n" % name, encoding="utf-8")
                target.chmod(0o755)
        return where

    def _run(self, payload_b64, names):
        staging = self.dir / "payload.b64"
        staging.write_text(payload_b64, encoding="utf-8")
        dest = self.dir / "payload.bin"
        if dest.exists():
            dest.unlink()
        proc = subprocess.run(["/bin/sh", "-c", lk_write.decode_shell(str(staging), str(dest))],
                              env={"PATH": str(self._bin(names))},
                              capture_output=True, text=True, timeout=30)
        return dest, proc

    def test_openssl_is_tried_first(self):
        dest, _ = self._run("YWJj\n", ["openssl", "base64", "awk"])
        self.assertEqual(dest.read_bytes(), b"openssl\n")

    def test_base64_is_the_fallback_when_openssl_is_absent(self):
        dest, _ = self._run("YWJj\n", ["base64", "awk"])
        self.assertEqual(dest.read_bytes(), b"base64\n")

    def test_awk_decodes_when_neither_is_there(self):
        # Zeros, high bytes and every padding width, over the 76-column line
        # wrapping base64.encodebytes produces (the staging file's shape).
        payload = bytes([0, 1, 2, 65, 66, 67, 255, 254, 128, 10]) + bytes(range(200))
        encoded = base64.encodebytes(payload).decode("ascii")
        dest, proc = self._run(encoded, ["awk"])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(dest.read_bytes(), payload)

    def test_no_decoder_leaves_no_file_to_trust(self):
        dest, proc = self._run("YWJj\n", [])
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(dest.read_bytes(), b"")


if __name__ == "__main__":
    unittest.main()
