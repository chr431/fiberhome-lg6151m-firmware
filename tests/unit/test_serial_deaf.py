import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import serial_deaf  # noqa: E402


class SerialDeafTests(unittest.TestCase):
    def test_write_status_atomic(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "status.json"
            serial_deaf.write_status(path, {"phase": "open", "deaf_events": 0})
            self.assertEqual(json.loads(path.read_text(encoding="utf-8"))["phase"], "open")
            serial_deaf.write_status(path, {"phase": "deaf", "deaf_events": 1})
            self.assertEqual(json.loads(path.read_text(encoding="utf-8"))["deaf_events"], 1)

    def test_port_present_missing(self):
        self.assertFalse(serial_deaf.port_present("COM_DOES_NOT_EXIST"))


if __name__ == "__main__":
    unittest.main()
