import io
import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import device_lock  # noqa: E402


class DeviceLockTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self._old_local = os.environ.get("V5_LOCAL_DIR")
        os.environ["V5_LOCAL_DIR"] = self.tmp.name
        self._old_stale = device_lock.STALE_SEC
        self._old_sleep = device_lock.time.sleep
        device_lock.STALE_SEC = 900

    def tearDown(self):
        device_lock.STALE_SEC = self._old_stale
        device_lock.time.sleep = self._old_sleep
        if self._old_local is None:
            os.environ.pop("V5_LOCAL_DIR", None)
        else:
            os.environ["V5_LOCAL_DIR"] = self._old_local

    def call(self, fn, *args, **kwargs):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = fn(*args, **kwargs)
        return rc, buf.getvalue()

    def backdate(self, seconds):
        path = device_lock.owner_file()
        stamp = time.time() - seconds
        os.utime(path, (stamp, stamp))

    def test_status_free_then_held(self):
        rc, out = self.call(device_lock.status)
        self.assertEqual(rc, 0)
        self.assertIn("FREE", out)
        rc, out = self.call(device_lock.acquire, "lead", "slot switch")
        self.assertEqual(rc, 0)
        self.assertIn("ACQUIRED", out)
        rc, out = self.call(device_lock.status)
        self.assertIn("lead", out)
        self.assertIn("slot switch", out)

    def test_second_owner_is_busy(self):
        device_lock.acquire("lead", "slot switch")
        rc, out = self.call(device_lock.acquire, "wifi", "probe")
        self.assertEqual(rc, 2)
        self.assertIn("BUSY", out)
        self.assertEqual(device_lock.read_owner()["owner"], "lead")

    def test_same_owner_reacquire(self):
        device_lock.acquire("lead", "slot switch")
        rc, out = self.call(device_lock.acquire, "lead", "again")
        self.assertEqual(rc, 0)
        self.assertIn("ALREADY-OWNED", out)

    def test_release_requires_owner(self):
        device_lock.acquire("lead", "slot switch")
        rc, out = self.call(device_lock.release, "wifi")
        self.assertEqual(rc, 2)
        self.assertIn("REFUSED", out)
        rc, out = self.call(device_lock.release, "lead")
        self.assertEqual(rc, 0)
        self.assertIn("RELEASED", out)
        self.assertFalse(device_lock.lock_dir().is_dir())

    def test_touch_requires_owner(self):
        device_lock.acquire("lead", "slot switch")
        before = device_lock.owner_file().stat().st_mtime
        time.sleep(0.01)
        rc, _ = self.call(device_lock.touch, "wifi")
        self.assertEqual(rc, 2)
        rc, out = self.call(device_lock.touch, "lead")
        self.assertEqual(rc, 0)
        self.assertIn("TOUCHED", out)
        self.assertGreaterEqual(device_lock.owner_file().stat().st_mtime, before)

    def test_stale_takeover_needs_reason(self):
        device_lock.time.sleep = lambda _s: None  # skip the double-read delay
        device_lock.STALE_SEC = 60
        device_lock.acquire("lead", "long job")
        self.backdate(600)
        rc, out = self.call(device_lock.acquire, "wifi", "probe")
        self.assertEqual(rc, 2)
        self.assertIn("takeover needs --reason", out)
        self.assertEqual(device_lock.read_owner()["owner"], "lead")

    def test_stale_takeover_with_reason_is_recorded(self):
        device_lock.time.sleep = lambda _s: None
        device_lock.STALE_SEC = 60
        device_lock.acquire("lead", "long job")
        self.backdate(600)
        rc, out = self.call(device_lock.acquire, "wifi", "probe", 0, "lead session gone")
        self.assertEqual(rc, 0)
        self.assertIn("ACQUIRED", out)
        self.assertEqual(device_lock.read_owner()["owner"], "wifi")
        history = device_lock.history_file().read_text(encoding="utf-8")
        self.assertIn("TAKEOVER by=wifi from=lead", history)
        self.assertIn("lead session gone", history)

    def test_fresh_lock_is_not_stale(self):
        device_lock.time.sleep = lambda _s: None
        device_lock.STALE_SEC = 900
        device_lock.acquire("lead", "slot switch")
        rc, out = self.call(device_lock.acquire, "wifi", "probe", 0, "take it")
        self.assertEqual(rc, 2)
        self.assertIn("BUSY", out)

    def test_run_holds_and_releases(self):
        buf = io.StringIO()
        old_argv = sys.argv
        sys.argv = [
            "device_lock.py",
            "run",
            "--owner",
            "lead",
            "--purpose",
            "smoke",
            "--",
            sys.executable,
            "-c",
            "print('RAN')",
        ]
        try:
            with redirect_stdout(buf):
                rc = device_lock.main()
        finally:
            sys.argv = old_argv
        self.assertEqual(rc, 0)
        self.assertFalse(device_lock.lock_dir().is_dir())

    def test_run_refuses_when_held(self):
        device_lock.acquire("wifi", "probe")
        old_argv = sys.argv
        sys.argv = ["device_lock.py", "run", "--owner", "lead", "--", sys.executable, "-c", "print(1)"]
        try:
            with redirect_stdout(io.StringIO()):
                rc = device_lock.main()
        finally:
            sys.argv = old_argv
        self.assertEqual(rc, 2)
        self.assertEqual(device_lock.read_owner()["owner"], "wifi")

    def hold_as(self, owner, pid, token="tok"):
        """Write a holder row directly, as another session would have left it."""
        device_lock.lock_dir().mkdir(parents=True, exist_ok=True)
        stamp = device_lock.now()
        device_lock.owner_file().write_text(
            json.dumps(
                {
                    "owner": owner,
                    "purpose": "other session",
                    "pid": pid,
                    "token": token,
                    "time": stamp,
                    "last_seen": stamp,
                }
            ),
            encoding="utf-8",
        )

    def live_pid(self):
        child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"])
        self.addCleanup(lambda: (child.terminate(), child.wait())[1])
        return child.pid

    def test_same_owner_live_other_process_is_busy(self):
        # audit W8.4: the same --owner name is not the same session
        self.hold_as("lead", self.live_pid())
        rc, out = self.call(device_lock.acquire, "lead", "again")
        self.assertEqual(rc, 2)
        self.assertIn("not the same session", out)
        self.assertNotEqual(device_lock.read_owner()["pid"], os.getpid())

    def test_same_owner_dead_pid_reclaims(self):
        child = subprocess.Popen([sys.executable, "-c", "pass"])
        child.wait()
        self.hold_as("lead", child.pid)
        rc, out = self.call(device_lock.acquire, "lead", "again")
        self.assertEqual(rc, 0)
        self.assertIn("ALREADY-OWNED", out)
        self.assertEqual(device_lock.read_owner()["pid"], os.getpid())
        self.assertTrue(device_lock.read_owner().get("token"))

    def test_release_of_a_live_other_session_needs_its_token(self):
        lock_token = "".join(["abc", "123"])
        self.hold_as("lead", self.live_pid(), lock_token)
        rc, out = self.call(device_lock.release, "lead")
        self.assertEqual(rc, 2)
        self.assertIn("--token", out)
        self.assertTrue(device_lock.lock_dir().is_dir())
        rc, out = self.call(device_lock.release, "lead", lock_token)
        self.assertEqual(rc, 0)
        self.assertFalse(device_lock.lock_dir().is_dir())

    def test_unreadable_lock_has_unknown_age_and_is_stale(self):
        class Unreadable:
            def stat(self, *_a, **_k):
                raise OSError("unreadable")

            def is_dir(self):
                return True

        fake = Unreadable()
        with mock.patch.object(device_lock, "owner_file", return_value=fake), mock.patch.object(
            device_lock, "lock_dir", return_value=fake
        ):
            self.assertIsNone(device_lock.age_seconds())
        with mock.patch.object(device_lock, "lock_dir", return_value=fake), mock.patch.object(
            device_lock, "read_owner", return_value={"owner": "lead", "purpose": "x"}
        ), mock.patch.object(device_lock, "age_seconds", return_value=None):
            rc, out = self.call(device_lock.status)
        self.assertEqual(rc, 0)
        self.assertIn("age=unknown", out)
        self.assertIn("stale=YES", out)

    def test_ledger_write_failure_is_loud_and_does_not_block(self):
        blocker = Path(self.tmp.name) / "ledger-is-a-directory"
        blocker.mkdir()
        err = io.StringIO()
        with mock.patch.object(device_lock, "history_file", return_value=blocker), redirect_stderr(err):
            self.assertFalse(device_lock.record("ACQUIRE owner=x"))
        self.assertIn("WARN device_lock", err.getvalue())
        with mock.patch.object(device_lock, "history_file", return_value=blocker), redirect_stderr(
            io.StringIO()
        ):
            rc, out = self.call(device_lock.acquire, "lead", "p")
        self.assertEqual(rc, 0)
        self.assertIn("ACQUIRED", out)

    def test_heartbeat_failure_stops_and_is_recorded(self):
        old = device_lock.HEARTBEAT_SEC
        device_lock.HEARTBEAT_SEC = 0.01
        self.addCleanup(setattr, device_lock, "HEARTBEAT_SEC", old)
        device_lock.acquire("lead", "long job")
        with mock.patch.object(device_lock, "touch", return_value=2), redirect_stderr(io.StringIO()):
            heartbeat = device_lock.Heartbeat("lead")
            with heartbeat:
                time.sleep(0.1)
        self.assertIn("could not refresh", heartbeat.failed)
        self.assertFalse(heartbeat.thread.is_alive())
        self.assertIn("HEARTBEAT-FAIL", device_lock.history_file().read_text(encoding="utf-8"))

    def test_run_names_a_failed_heartbeat(self):
        class FakeHeartbeat:
            failed = "heartbeat could not refresh the lock"

            def __init__(self, _owner):
                pass

            def __enter__(self):
                return self

            def __exit__(self, *_exc):
                return False

        old_argv = sys.argv
        sys.argv = [
            "device_lock.py",
            "run",
            "--owner",
            "lead",
            "--purpose",
            "smoke",
            "--",
            sys.executable,
            "-c",
            "print('RAN')",
        ]
        try:
            with mock.patch.object(device_lock, "Heartbeat", FakeHeartbeat), redirect_stdout(
                io.StringIO()
            ), redirect_stderr(io.StringIO()):
                rc = device_lock.main()
        finally:
            sys.argv = old_argv
        self.assertEqual(rc, 2)

    def test_owner_file_shape(self):
        device_lock.acquire("lead", "slot switch")
        payload = json.loads(device_lock.owner_file().read_text(encoding="utf-8"))
        for key in ("owner", "purpose", "pid", "time", "last_seen"):
            self.assertIn(key, payload)
        self.assertEqual(payload["owner"], "lead")


if __name__ == "__main__":
    unittest.main()
