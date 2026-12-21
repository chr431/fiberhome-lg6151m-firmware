import pytest

pytestmark = pytest.mark.needs('sh')

import base64
import hashlib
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
        command = lk_write.decode_command("x.sh")
        self.assertNotIn("of=/dev", command)
        self.assertIn("md5sum /mnt/data/x.sh", command)
        # Every line the device gets is one of the short decode lines.
        self.assertEqual(command.splitlines(),
                         lk_write.decode_lines(lk_write.STAGING, "/mnt/data/x.sh"))

    def test_parse_md5(self):
        text = "d41d8cd98f00b204e9800998ecf8427e  /mnt/data/x\n"
        self.assertEqual(lk_write.parse_md5(text), "d41d8cd98f00b204e9800998ecf8427e")
        self.assertIsNone(lk_write.parse_md5("no hash"))


class DecodeTest(unittest.TestCase):
    """The decoder lines: openssl first, BusyBox base64 second, awk where neither
    exists - each a short line, and the awk program a file on the box.

    V6's BusyBox has no openssl and no base64 (measured 2026-12-12), so a plan
    upload there needs the awk decoder. Its one-line form was 582 characters,
    and the raw shell cut it at ~500, leaving the shell at a `>` continuation
    (2026-12-12, evidence 59). These tests run the short lines through /bin/sh
    with a PATH that holds only the decoders a stand-in box has, and assert
    every emitted line's length against the measured limit with margin.
    """

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)

    def _bin(self, names):
        """A PATH with the shell's helpers (mkdir, rm, md5sum) plus |names|."""
        where = self.dir / ("bin-" + ("-".join(names) or "empty"))
        where.mkdir(exist_ok=True)
        for name in list(names) + ["mkdir", "rm", "md5sum"]:
            target = where / name
            if name == "awk":
                # The real awk: the point is the program, not a stand-in.
                if not target.exists():
                    os.symlink(shutil.which("awk"), target)
            elif name in ("mkdir", "rm", "md5sum"):
                if not target.exists():
                    os.symlink(shutil.which(name), target)
            else:
                target.write_text("#!/bin/sh\necho %s\n" % name, encoding="utf-8")
                target.chmod(0o755)
        return where

    def _stage(self, path):
        """The staging lines, run exactly as send_file runs them."""
        script = "\n".join(lk_write.awk_stage_lines(str(path)))
        return subprocess.run(["/bin/sh", "-c", script],
                              env={"PATH": str(self._bin([]))},
                              capture_output=True, text=True, timeout=30)

    def _run(self, payload_b64, names):
        staging = self.dir / "payload.b64"
        staging.write_text(payload_b64, encoding="utf-8")
        dest = self.dir / "payload.bin"
        if dest.exists():
            dest.unlink()
        awk_file = self.dir / "decoder.awk"
        self._stage(awk_file)
        script = "\n".join(lk_write.decode_lines(str(staging), str(dest), str(awk_file)))
        proc = subprocess.run(["/bin/sh", "-c", script],
                              env={"PATH": str(self._bin(names))},
                              capture_output=True, text=True, timeout=30)
        return dest, proc

    def test_every_emitted_line_stays_under_the_limit(self):
        # The raw shell loses the tail beyond ~500 characters (lk_bootctrl.py
        # records the 2026-11-12 measurement); 400 is the margin, with a
        # 122-character relative path - longer than anything the tool is given.
        long_remote = "v5/" + "d" * 110 + "/" + "f" * 5 + ".sh"
        lines = lk_write.decode_lines(lk_write.STAGING,
                                      lk_write.data_path(long_remote))
        for line in lines:
            self.assertLessEqual(len(line), lk_write.LINE_LIMIT, line)
        for index, chunk in enumerate(lk_write.AWK_B64_LINES):
            line = lk_write.awk_append(index, chunk)
            self.assertLessEqual(len(line), lk_write.LINE_LIMIT, line)

    def test_the_staging_appends_rebuild_the_program(self):
        staged = self.dir / "staged.awk"
        proc = self._stage(staged)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(staged.read_text(encoding="utf-8"),
                         "\n".join(lk_write.AWK_B64_LINES) + "\n")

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

    def test_the_vectors_proved_on_the_box(self):
        # The same vectors exercised on the real box read-only (2026-12-12).
        for encoded, want in (("AAECQUJD//6ACg==\n", bytes.fromhex("000102414243fffe800a")),
                              ("QQ==\n", b"A"), ("QUI=\n", b"AB"), ("YWJj\n", b"abc")):
            dest, proc = self._run(encoded, ["awk"])
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(dest.read_bytes(), want)

    def test_no_decoder_leaves_nothing_to_trust(self):
        dest, proc = self._run("YWJj\n", [])
        self.assertEqual(dest.read_bytes(), b"")
        self.assertIn("d41d8cd98f00b204e9800998ecf8427e", proc.stdout)


class SendFileSequenceTest(unittest.TestCase):
    """send_file's glue: short decode lines, awk staged only when it is needed,
    and the md5 on its own line (the line the 2026-12-12 truncation ate)."""

    class _Con:
        def __init__(self, data, has_bytes):
            self.data = data
            self.has_bytes = has_bytes
            self.paced_calls = []
            self.confirmed_calls = []

        def paced(self, text, wait=2.0, until=None):
            self.paced_calls.append(text)
            if text.startswith("md5sum "):
                return "%s  %s\n" % (hashlib.md5(self.data).hexdigest(),
                                     text.split(" ", 1)[1])
            if "echo NE_$?" in text:
                return "NE_0\n" if self.has_bytes else "NE_1\n"
            return ""

        def confirmed(self, cmd, marker, wait=2.5, tries=3):
            self.confirmed_calls.append((cmd, marker))
            return True

    def _send(self, has_bytes):
        data = b"#!/bin/sh\necho hi\n"
        con = self._Con(data, has_bytes)
        with tempfile.NamedTemporaryFile(suffix=".sh") as fh:
            fh.write(data)
            fh.flush()
            ok = lk_write.send_file(con, Path(fh.name), "v5/tmp/x.sh", 0.1)
        return ok, con

    def test_a_working_decoder_never_stages_the_awk_program(self):
        ok, con = self._send(has_bytes=True)
        self.assertTrue(ok)
        self.assertFalse([c for c in con.confirmed_calls if "__WAK" in c[0]])
        self.assertNotIn("awk -f", "\n".join(con.paced_calls))
        self.assertTrue(con.paced_calls[-1].startswith("md5sum "))

    def test_no_decoder_stages_the_program_then_decodes(self):
        ok, con = self._send(has_bytes=False)
        self.assertTrue(ok)
        staged = [c for c in con.confirmed_calls if "__WAK" in c[1]]
        self.assertEqual(len(staged), len(lk_write.AWK_B64_LINES))
        self.assertTrue(any("awk -f" in call for call in con.paced_calls))
        self.assertTrue(con.paced_calls[-1].startswith("md5sum "))

    def test_every_line_sent_to_the_console_is_short(self):
        for has_bytes in (True, False):
            _, con = self._send(has_bytes=has_bytes)
            for call in con.paced_calls + [c[0] for c in con.confirmed_calls]:
                for line in call.splitlines():
                    self.assertLessEqual(len(line), lk_write.LINE_LIMIT, line)


if __name__ == "__main__":
    unittest.main()
