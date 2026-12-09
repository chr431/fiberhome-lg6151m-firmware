# The console flasher writes a boot partition, which makes it the one serial
# tool whose argument gate must hold before anything else happens: no port
# open, no lock taken, no byte staged. The tests below pin exactly that order
# - the refusal precedes every side effect - plus the dry-run path that needs
# no --yes. They never touch pyserial (the tool imports it lazily for this
# reason) and never touch a device.
import io
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import serial_flash  # noqa: E402

PART = serial_flash.PART


class SerialFlashGateTests(unittest.TestCase):
    def setUp(self):
        self.cwd = os.getcwd()
        self.tmp = tempfile.TemporaryDirectory()
        os.chdir(self.tmp.name)
        self.image = Path(self.tmp.name) / "boot.img"
        # A sparse-ish 32 MiB image with a small non-zero prefix, like a real
        # signed boot image whose tail is padding.
        blob = bytearray(PART)
        blob[0:16] = b"ANDROID!-padding"
        self.image.write_bytes(bytes(blob))

    def tearDown(self):
        os.chdir(self.cwd)
        self.tmp.cleanup()

    def run_main(self, argv):
        old = sys.argv
        sys.argv = ["serial_flash.py"] + argv
        out, err = io.StringIO(), io.StringIO()
        try:
            with redirect_stdout(out), redirect_stderr(err):
                code = serial_flash.main()
        finally:
            sys.argv = old
        return code, out.getvalue(), err.getvalue()

    def test_writing_p25_requires_yes(self):
        code, out, err = self.run_main(["--image", str(self.image), "--port", "FAKE"])
        self.assertEqual(code, 2)
        self.assertIn("--yes", err)
        # The refusal names the partition it refused to touch.
        self.assertIn("mmcblk0p25", err)

    def test_staged_verify_still_requires_yes(self):
        # --staged only skips the console upload; the write is the same.
        code, _, err = self.run_main(["--image", str(self.image), "--staged",
                                      "--port", "FAKE"])
        self.assertEqual(code, 2)
        self.assertIn("--yes", err)

    def test_dry_run_needs_no_yes(self):
        code, out, err = self.run_main(["--image", str(self.image), "--dry-run"])
        self.assertEqual(code, 0)
        self.assertIn("sha256=", out)
        self.assertEqual(err, "")

    def test_wrong_size_is_a_usage_error(self):
        small = Path(self.tmp.name) / "too-small.img"
        small.write_bytes(b"ANDROID!")
        code, _, err = self.run_main(["--image", str(small)])
        self.assertEqual(code, 2)
        self.assertIn("not 32 MiB", err)

    def test_the_gate_precedes_the_lock_and_the_port(self):
        # The refused run must not have asked device_lock for anything: the
        # tool's own output is the proof (no "device lock" line was printed
        # before the refusal).
        code, out, err = self.run_main(["--image", str(self.image), "--port", "FAKE"])
        self.assertEqual(code, 2)
        self.assertNotIn("device lock", out)

    def test_image_shape_is_the_prefix_and_the_zero_tail(self):
        # What goes on the wire is the non-zero prefix plus a zeroed tail; the
        # arithmetic is pure and is what a failed flash would otherwise teach.
        blob = bytearray(PART)
        blob[0:3000] = b"x" * 3000
        prefix, prefix_kb, tail_kb = serial_flash.image_shape(bytes(blob))
        self.assertEqual(prefix, 3000)
        self.assertEqual(prefix_kb, 3)  # rounded up to whole KiB
        self.assertEqual(tail_kb, PART // 1024 - 3)
        self.assertEqual(serial_flash.image_shape(bytes(PART))[:2], (0, 0))


if __name__ == "__main__":
    unittest.main()
