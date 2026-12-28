"""Host unit test for lg6151m-modemd: the supervised-redial decision.

Runs tests/unit/c/run_lg6151m_modemd_tests.sh and requires zero failures. The C
test holds the whole redial policy: which observation re-runs the bring-up
chain (a registration that returned after a loss, a registered modem whose
bearer never got an address), how often it may try, and when it must stand
down - so the device only has to be trusted with the modem.
"""

import pytest

pytestmark = pytest.mark.needs('cc')

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

from _c_suite import CSuite

ROOT = Path(__file__).resolve().parents[2]


class ModemdRedialTest(CSuite):
    def test_policy(self):
        self.assert_suite("tests/unit/c/run_lg6151m_modemd_tests.sh", "test_modem_keep: ")

    def test_flight_mode_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            out_dir = tmp_path / "build"
            bin_path = out_dir / "lg6151m-modemd"
            build = subprocess.run(
                ["make", "-s", "-C", str(ROOT / "src"), f"OUT={out_dir}", str(bin_path)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(build.returncode, 0, build.stderr)

            run_flag = tmp_path / "run" / "flight-mode"
            persist_flag = tmp_path / "etc" / "flight-mode"
            env = {
                **os.environ,
                "LG_FLIGHT_FLAG": str(run_flag),
                "LG_PERSIST_FLIGHT_FLAG": str(persist_flag),
            }

            def run_cmd(*args: str) -> subprocess.CompletedProcess[str]:
                return subprocess.run(
                    [str(bin_path), "flight-mode", *args],
                    capture_output=True, text=True, env=env, timeout=10,
                )

            st = run_cmd("status")
            self.assertEqual(st.returncode, 0, st.stderr)
            self.assertEqual(st.stdout.strip(), "flight-mode=off run=0 persist=0")

            on_run = run_cmd("on")
            self.assertEqual(on_run.returncode, 0, on_run.stderr)
            self.assertTrue(run_flag.exists())
            self.assertEqual(run_cmd("status").stdout.strip(), "flight-mode=on run=1 persist=0")

            off_run = run_cmd("off")
            self.assertEqual(off_run.returncode, 0, off_run.stderr)
            self.assertFalse(run_flag.exists())
            self.assertEqual(off_run.stdout.strip(), "flight-mode=off")

            on_persist = run_cmd("on", "--persist")
            self.assertEqual(on_persist.returncode, 0, on_persist.stderr)
            self.assertTrue(persist_flag.exists())
            self.assertEqual(run_cmd("status").stdout.strip(), "flight-mode=on run=0 persist=1")

            off_no_persist = run_cmd("off")
            self.assertEqual(off_no_persist.returncode, 0, off_no_persist.stderr)
            self.assertTrue(persist_flag.exists())
            self.assertIn("pass --persist to clear", off_no_persist.stderr)
            self.assertEqual(off_no_persist.stdout.strip(), "flight-mode=on")

            off_persist = run_cmd("off", "--persist")
            self.assertEqual(off_persist.returncode, 0, off_persist.stderr)
            self.assertFalse(persist_flag.exists())
            self.assertEqual(run_cmd("status").stdout.strip(), "flight-mode=off run=0 persist=0")

            bad = run_cmd("bogus")
            self.assertEqual(bad.returncode, 2)


if __name__ == "__main__":
    unittest.main()
