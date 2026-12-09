"""Host tests for the hostapd -> v5logd wrapper."""

import os
import re
import shutil
import signal
import stat
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WRAPPER = ROOT / "src" / "v5wifi" / "v5hostapd.sh"
SH = shutil.which("sh")
MKFIFO = shutil.which("mkfifo")


def write_exe(path: Path, text: str) -> None:
    path.write_text(text, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


@unittest.skipIf(SH is None, "no POSIX sh available")
@unittest.skipIf(MKFIFO is None, "host userland lacks mkfifo")
class V5HostapdTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.pid = self.root / "hostapd.pid"
        self.v5ctl_log = self.root / "v5ctl.log"
        self.v5ctl = self.root / "v5ctl"
        write_exe(
            self.v5ctl,
            "#!/bin/sh\n"
            "printf '%s\\n' \"$*\" >> \"$V5CTL_LOG\"\n",
        )
        self.env = os.environ.copy()
        self.env.update(
            {
                "V5CTL": str(self.v5ctl),
                "V5CTL_LOG": str(self.v5ctl_log),
                "V5_HOSTAPD_RUNDIR": str(self.root / "run"),
            }
        )
        (self.root / "run").mkdir()

    def start(self, body: str):
        hostapd = self.root / "hostapd"
        write_exe(hostapd, "#!/bin/sh\n" + body)
        return subprocess.Popen(
            [
                SH,
                str(WRAPPER),
                "--pidfile",
                str(self.pid),
                "--src",
                "hostapd-test",
                "--",
                str(hostapd),
            ],
            env=self.env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

    def wait_pid(self, proc, timeout=3.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.pid.is_file() and self.pid.read_text().strip():
                return True
            if proc.poll() is not None:
                return False
            time.sleep(0.05)
        return False

    def test_lines_are_forwarded_and_pidfile_is_removed(self):
        proc = self.start('echo "line one"\necho "Failed to set thing"\nsleep 0.2\n')
        self.assertEqual(proc.wait(timeout=10), 0)
        self.assertFalse(self.pid.exists())
        text = self.v5ctl_log.read_text(encoding="utf-8")
        self.assertIn("line one", text)
        self.assertIn("--src hostapd-test", text)
        self.assertIn("--level warn", text)
        self.assertIn("v5hostapd: started", text)

    def test_term_kills_hostapd_and_removes_pidfile(self):
        proc = self.start("sleep 30\n")
        self.assertTrue(self.wait_pid(proc), "wrapper did not publish a pidfile")
        match = re.search(r"child=(\d+)", self.v5ctl_log.read_text(encoding="utf-8"))
        self.assertIsNotNone(match, "wrapper did not log its hostapd child")
        hostapd_pid = match.group(1)
        proc.send_signal(signal.SIGTERM)
        self.assertEqual(proc.wait(timeout=5), 0)
        self.assertFalse(self.pid.exists())
        self.assertFalse(Path("/proc", hostapd_pid).exists(), "hostapd child survived TERM")


if __name__ == "__main__":
    unittest.main()
