"""serialio - the console handshake and pacing, tested without a port."""
import sys
import types
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import serialio  # noqa: E402


class FakePort:
    def __init__(self):
        self.written = bytearray()
        self.flushes = 0

    def write(self, data):
        self.written.extend(data)

    def flush(self):
        self.flushes += 1


class CursorTests(unittest.TestCase):
    def test_a_query_is_answered_once_with_the_terminal_reply(self):
        port = FakePort()
        self.assertTrue(serialio.answer_cursor(port, b"prompt\x1b[6nrest"))
        self.assertEqual(bytes(port.written), b"\x1b[1;1R")
        self.assertEqual(port.flushes, 1)

    def test_no_query_means_no_bytes(self):
        port = FakePort()
        self.assertFalse(serialio.answer_cursor(port, b"nothing here"))
        self.assertEqual(bytes(port.written), b"")
        self.assertEqual(port.flushes, 0)

    def test_a_caller_that_logs_the_wire_gets_the_reply_through_its_writer(self):
        port = FakePort()
        seen = []
        self.assertTrue(serialio.answer_cursor(port, b"\x1b[6n", seen.append))
        self.assertEqual(seen, [b"\x1b[1;1R"])
        self.assertEqual(bytes(port.written), b"", "the logging writer owns the write")


class PacingTests(unittest.TestCase):
    def test_pacing_writes_every_character_and_sleeps_between(self):
        port = FakePort()
        slept = []
        real_sleep = serialio.time.sleep
        serialio.time.sleep = lambda s: slept.append(s)
        try:
            serialio.send_paced(port, "ab", pace=0.006)
        finally:
            serialio.time.sleep = real_sleep
        self.assertEqual(bytes(port.written), b"ab")
        self.assertEqual(slept, [0.006, 0.006])
        self.assertEqual(port.flushes, 2)


if __name__ == "__main__":
    unittest.main()
