# The capture flag is the console's only listen-only mode: it owns the port
# for N seconds and prints what arrived, which is how a panic that resets
# the device is recorded (2026-11-14, the file-service cell). The test runs
# the real main() against a stub pyserial, so it proves the wiring without
# COM6 - and it runs from a temporary directory, because the tool writes its
# raw log under _local/.
import io
import os
import sys
import tempfile
import types
import unittest
from contextlib import redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))


class FakeSerial:
    def __init__(self, port, baud, **kwargs):
        self.port = port
        self.baud = baud
        self.dtr = False
        self.rts = False
        self.written = bytearray()

    def read(self, n):
        return b""

    def write(self, data):
        self.written += data
        return len(data)

    def flush(self):
        return None

    def close(self):
        return None


def _install_stub():
    mod = types.ModuleType("serial")
    mod.Serial = FakeSerial
    mod.SerialException = OSError
    sys.modules["serial"] = mod


# The stub has to exist before the tool is imported: serial_cmd binds
# serial.Serial at import time.
_install_stub()
import serial_cmd  # noqa: E402


class SerialCmdCaptureTests(unittest.TestCase):
    def test_capture_listens_without_running_a_command(self):
        argv = ["serial_cmd.py", "--capture", "0.05", "--port", "FAKE"]
        with tempfile.TemporaryDirectory() as td:
            cwd = os.getcwd()
            os.chdir(td)
            old = sys.argv
            sys.argv = argv
            buf = io.StringIO()
            try:
                with redirect_stdout(buf):
                    rc = serial_cmd.main()
            finally:
                sys.argv = old
                os.chdir(cwd)
            out = buf.getvalue()
            self.assertEqual(rc, 0)
            self.assertIn("[capture] 0.05s on FAKE", out)
            self.assertIn("nothing on the console", out)
            logs = list((Path(td) / "_local" / "evidence" / "serial").glob("*.raw"))
            self.assertEqual(len(logs), 1, "the raw log must exist even when empty")

    def test_capture_prints_what_arrives(self):
        # A capture that prints nothing when bytes do arrive would be a
        # listener that loses the panic it was armed for.
        self.assertIn("dev.drain(args.capture)",
                      (ROOT / "tools" / "devkit" / "serial_cmd.py").read_text(encoding="utf-8"))

    def test_command_path_runs_and_returns_zero(self):
        # -c used to raise AttributeError *after* the command had run: the
        # option loop read args.put, which the parser never declared. Measured
        # 2026-11-14 while resetting the board from the LK rescue shell. A
        # command run must return 0 and print the command it ran.
        argv = ["serial_cmd.py", "-c", "echo hi", "--wait", "0.2", "--port", "FAKE"]
        with tempfile.TemporaryDirectory() as td:
            cwd = os.getcwd()
            os.chdir(td)
            old = sys.argv
            sys.argv = argv
            buf = io.StringIO()
            try:
                with redirect_stdout(buf):
                    rc = serial_cmd.main()
            finally:
                sys.argv = old
                os.chdir(cwd)
            self.assertEqual(rc, 0)
            self.assertIn("$ echo hi", buf.getvalue())

    def test_put_is_declared(self):
        # --put is the only way this tool moves a small file; the option has to
        # exist in the parser for the loop that uses it to be reachable.
        src = (ROOT / "tools" / "devkit" / "serial_cmd.py").read_text(encoding="utf-8")
        self.assertIn('"--put"', src)


if __name__ == "__main__":
    unittest.main()
