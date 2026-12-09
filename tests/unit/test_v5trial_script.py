"""Host unit tests for /usr/sbin/v5trial (ADR-0050 commit-or-rollback timer)."""
from __future__ import annotations

import os
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "rootfs" / "usr" / "sbin" / "v5trial"
SH = shutil.which("sh") or "/bin/sh"


@unittest.skipIf(SH is None, "no POSIX sh on this host")
class V5TrialScriptTests(unittest.TestCase):
    def setUp(self):
        self._td = tempfile.TemporaryDirectory(prefix="v5trial-test-")
        self.tmp = Path(self._td.name)
        self.trial = self.tmp / "trial"
        self.uptime = self.tmp / "uptime"
        self.cmdline = self.tmp / "cmdline"
        self.events = self.tmp / "events.log"

        self.v5slot_stub = self.tmp / "v5slot"
        self.v5slot_stub.write_text(
            "#!/bin/sh\n"
            'printf "v5slot %s\\n" "$*" >> "$V5T_EVENTS"\n'
            "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        self.v5slot_stub.chmod(self.v5slot_stub.stat().st_mode | stat.S_IXUSR)

        self.reboot_stub = self.tmp / "reboot"
        self.reboot_stub.write_text(
            "#!/bin/sh\n"
            'printf "reboot %s\\n" "$*" >> "$V5T_EVENTS"\n'
            "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        self.reboot_stub.chmod(self.reboot_stub.stat().st_mode | stat.S_IXUSR)

        self.cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8")
        self.uptime.write_text("120.45 200.00\n", encoding="utf-8")

    def tearDown(self):
        self._td.cleanup()

    def run_once(self, reboot=None):
        """One poll. `reboot` replaces the binary V5_REBOOT names; the venue's
        own `reboot` stays first on PATH, as /bin/reboot is on the box."""
        env = os.environ.copy()
        env.update({
            "V5_TRIAL_FILE": self.trial.as_posix(),
            "V5_UPTIME": self.uptime.as_posix(),
            "V5_CMDLINE": self.cmdline.as_posix(),
            "V5_V5SLOT": self.v5slot_stub.as_posix(),
            "V5_REBOOT": (reboot or self.reboot_stub).as_posix(),
            "V5_ONCE": "1",
            "V5T_EVENTS": self.events.as_posix(),
            "PATH": "%s:%s" % (self.tmp.as_posix(), env.get("PATH", "/usr/bin:/bin")),
        })
        return subprocess.run([SH, str(SCRIPT)], env=env, capture_output=True, text=True)

    def test_no_trial_file_does_nothing(self):
        r = self.run_once()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertFalse(self.events.exists())

    def test_trial_before_deadline_does_not_rollback(self):
        self.trial.write_text("slot=b\npeer=a\ndeadline_s=600\n", encoding="utf-8")
        self.uptime.write_text("300.00 100.00\n", encoding="utf-8")
        r = self.run_once()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue(self.trial.exists())
        self.assertFalse(self.events.exists())

    def test_trial_expired_rolls_back_and_reboots(self):
        self.trial.write_text("slot=b\npeer=a\ndeadline_s=600\n", encoding="utf-8")
        self.uptime.write_text("605.12 100.00\n", encoding="utf-8")
        r = self.run_once()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertFalse(self.trial.exists())
        ev = self.events.read_text(encoding="utf-8")
        self.assertIn("v5slot switch a --yes", ev)
        self.assertIn("reboot -f", ev)

    def test_an_absent_reboot_binary_falls_back_to_the_one_on_path(self):
        """The image links BusyBox's reboot at /bin/reboot and has no
        /sbin/reboot (measured on the box, 2026-12-02): the timer's default
        named the one that is not there, flipped bootctrl to the peer, and
        then stayed up on the expired slot."""
        self.trial.write_text("slot=b\npeer=a\ndeadline_s=600\n", encoding="utf-8")
        self.uptime.write_text("605.12 100.00\n", encoding="utf-8")
        r = self.run_once(reboot=self.tmp / "sbin" / "reboot")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertFalse(self.trial.exists())
        self.assertEqual(self.events.read_text(encoding="utf-8").splitlines()[-1:], ["reboot -f"],
                         "the box went down through the reboot the image has")

    def test_stale_trial_cleared_after_preloader_fallback(self):
        # Trial was for slot b, but we booted on slot a (Preloader fallback).
        self.cmdline.write_text("console=ttyS0 bootslot=a root=/dev/mmcblk0p26\n", encoding="utf-8")
        self.trial.write_text("slot=b\npeer=a\ndeadline_s=600\n", encoding="utf-8")
        self.uptime.write_text("900.00 100.00\n", encoding="utf-8")
        r = self.run_once()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertFalse(self.trial.exists())
        self.assertFalse(self.events.exists())


if __name__ == "__main__":
    unittest.main()
