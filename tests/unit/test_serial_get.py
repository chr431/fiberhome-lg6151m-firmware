"""serial_get - the chunk framing, tested without COM6.

The console has no framing, so SS<idx> / EE<idx><sha> is the contract that
decides whether a 32 MiB read is the device's bytes or a prompt-littered
guess. This test imports the tool behind a stub pyserial (it imports serial at
module scope) and exercises the pure parser.
"""
import base64
import hashlib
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

import serial_get  # noqa: E402


class ParseChunkTests(unittest.TestCase):
    def test_the_framed_payload_survives_prompt_noise(self):
        payload = b"hello device"
        b64 = base64.b64encode(payload).decode()
        sha = hashlib.sha256(payload).hexdigest()
        # The real wire: the console echoes the command line first, the payload
        # follows, and the closer line answers with the hash.
        text = ("~ # echo SS1; f 0 1 | base64 -w0; echo; echo EE1$(...)\n"
                "SS1\n%s\nEE1%s\n" % (b64, sha))
        parsed = serial_get.parse_chunk(text, 1)
        self.assertEqual(parsed, (payload, sha))

    def test_a_prompt_word_between_payload_and_closer_does_not_corrupt(self):
        # "echo" is valid base64; filtering characters across the region would
        # splice it into the blob (this is the retry path's own noise).
        payload = b"0123456789abcdef"
        b64 = base64.b64encode(payload).decode()
        text = "\nSS1\n%s\necho\nEE1deadbeef\n" % b64
        self.assertEqual(serial_get.parse_chunk(text, 1)[0], payload)

    def test_a_missing_opener_or_closer_is_none(self):
        self.assertIsNone(serial_get.parse_chunk("SS1\nAAAA\n", 1))
        self.assertIsNone(serial_get.parse_chunk("AAAA\nEE1abc\n", 1))
        self.assertIsNone(serial_get.parse_chunk("", 1))

    def test_only_the_indexed_chunk_is_read(self):
        # A retry reuses the stream; chunk 1's frame must not be read as 2's.
        text = "SS1\nYQ==\nEE1aa\nSS2\nYg==\nEE2bb\n"
        self.assertEqual(serial_get.parse_chunk(text, 2)[0], b"b")

    def test_no_sha_after_the_closer_is_an_empty_answer(self):
        parsed = serial_get.parse_chunk("\nSS1\nYQ==\nEE1", 1)
        self.assertEqual(parsed, (b"a", ""))


if __name__ == "__main__":
    unittest.main()
