"""serial_put - the verification answer, tested without COM6.

Every chunk succeeds only if the device's own hash and byte counts come back
in one answer. `parse_verify` is the whole of that reading; a wrong parse is
either a silent accept or an endless retry, so it is tested here rather than
first on a 32 MiB upload.
"""
import sys
import types
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

if "serial" not in sys.modules:
    stub = types.ModuleType("serial")
    stub.Serial = object
    sys.modules["serial"] = stub

import serial_put  # noqa: E402


SHA = "a" * 64


class ParseVerifyTests(unittest.TestCase):
    def test_the_full_answer_is_read(self):
        text = 'SHA=%s\nS=262144\nT=524288\nM1234\n' % SHA
        self.assertEqual(serial_put.parse_verify(text), (SHA, 262144, 524288))

    def test_a_missing_hash_is_a_question_mark_not_a_match(self):
        self.assertEqual(serial_put.parse_verify("S=1\nT=2\n"), ("?", 1, 2))

    def test_missing_counts_are_minus_one(self):
        self.assertEqual(serial_put.parse_verify("SHA=%s\n" % SHA), (SHA, -1, -1))

    def test_a_prompt_number_is_not_a_count(self):
        # The console writes prompt text into the stream; "~ # 349878" carries
        # no S= or T= and must not fill either field.
        text = "~ # 349878\nSHA=%s\nS=10\nT=20\n" % SHA
        self.assertEqual(serial_put.parse_verify(text), (SHA, 10, 20))

    def test_a_short_hash_is_not_a_hash(self):
        self.assertEqual(serial_put.parse_verify("SHA=abcd\n")[0], "?")


if __name__ == "__main__":
    unittest.main()
