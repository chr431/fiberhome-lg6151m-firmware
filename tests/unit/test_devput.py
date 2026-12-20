import hashlib
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import devput  # noqa: E402


class DevputTests(unittest.TestCase):
    def test_sha256_file_matches_hashlib(self):
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "f.bin")
            data = os.urandom(70000)
            with open(path, "wb") as fh:
                fh.write(data)
            self.assertEqual(devput.sha256_file(path), hashlib.sha256(data).hexdigest())

    def test_send_stream_copies_everything(self):
        import io
        a, b = socket.socketpair()
        self.addCleanup(a.close)
        self.addCleanup(b.close)
        payload = os.urandom(3 * devput.CHUNK + 7)
        got = {}

        def reader():
            buf = bytearray()
            while True:
                block = b.recv(devput.CHUNK)
                if not block:
                    break
                buf += block
            got["data"] = bytes(buf)

        t = threading.Thread(target=reader, daemon=True)
        t.start()
        nbytes, digest = devput.send_stream(io.BytesIO(payload), a)
        a.close()
        t.join(timeout=10)
        self.assertEqual(nbytes, len(payload))
        self.assertEqual(digest, hashlib.sha256(payload).hexdigest())
        self.assertEqual(got["data"], payload)

    def test_push_loopback(self):
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "blob.bin")
            payload = os.urandom(2 * devput.CHUNK + 99)
            with open(path, "wb") as fh:
                fh.write(payload)
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.addCleanup(srv.close)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            srv.listen(1)
            port = srv.getsockname()[1]
            got = {}

            def accept():
                conn, _ = srv.accept()
                with conn:
                    buf = bytearray()
                    while True:
                        block = conn.recv(devput.CHUNK)
                        if not block:
                            break
                        buf += block
                    got["data"] = bytes(buf)

            t = threading.Thread(target=accept, daemon=True)
            t.start()
            nbytes, digest = devput.push("127.0.0.1", port, path)
            t.join(timeout=10)
            self.assertEqual(nbytes, len(payload))
            self.assertEqual(got["data"], payload)
            self.assertEqual(digest, hashlib.sha256(payload).hexdigest())

    def test_device_hash_syncs_before_it_reads(self):
        # A hash read through the page cache cannot see unflushed data, and the
        # file this tool fills is meant to survive a power cut. Measured
        # 2026-11-14: a 32 MiB boot image hashed correctly and lost its last
        # 8 MiB to the mains socket's power cycle.
        seen = []

        def fake(text, wait=6.0):
            seen.append(text)
            return "VD%sDV  /data/x\n" % ("ab" * 32)

        original = devput.serial_cmd
        devput.serial_cmd = fake
        try:
            digest = devput.device_sha256("/data/x")
        finally:
            devput.serial_cmd = original
        self.assertEqual(digest, "ab" * 32)
        self.assertIn("sync", seen[0])
        self.assertLess(seen[0].index("sync"), seen[0].index("sha256sum"))

    def test_the_verify_answer_cannot_be_an_echo(self):
        # Measured 2026-11-18: with the sed-prefixed answer the transcript's own
        # echoed command could be parsed as the digest, and the tool reported
        # "device digest mismatch: echo" - a false accusation about the media.
        # The answer is now VD<hex>DV wrapped by awk on the device: the echo
        # carries quotes and a space where the hex must be, so it cannot match,
        # and an old-style "V:echo" line is ignored rather than parsed.
        digest_hex = "cd" * 32
        trap = ("$ sync; sha256sum /data/x | sed s/^/V:/\r\n"
                "V:echo\r\n"
                "$ sync; sha256sum /data/x | awk '{print \"VD\" $1 \"DV\"}'\r\n"
                "VD%sDV\r\n" % digest_hex)

        def fake(text, wait=6.0):
            return trap

        original = devput.serial_cmd
        devput.serial_cmd = fake
        try:
            digest = devput.device_sha256("/data/x")
        finally:
            devput.serial_cmd = original
        self.assertEqual(digest, digest_hex)

    def test_silence_is_silence_not_a_digest(self):
        # Three attempts, then None: a lost console line is reported as a lost
        # line, never promoted into a "mismatch".
        def fake(text, wait=6.0):
            return "\r\n"

        original = devput.serial_cmd
        devput.serial_cmd = fake
        try:
            self.assertIsNone(devput.device_sha256("/data/x"))
        finally:
            devput.serial_cmd = original

    def test_skip_if_match_needs_no_listener_when_the_remote_matches(self):
        # A rerun after a failed session finds the image still staged on /data,
        # and the kick was the top stage failure of 2026-11-18 - so a remote that
        # already hashes right must return 0 without ever starting one.
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "blob.bin")
            payload = os.urandom(5000)
            with open(path, "wb") as fh:
                fh.write(payload)
            want = hashlib.sha256(payload).hexdigest()

            def fake(text, wait=6.0):
                assert "nc -l" not in text, "a matching remote must not need a kick"
                return "VD%sDV\n" % want

            argv = sys.argv
            sys.argv = [devput.__file__, "--local", path,
                        "--remote", "/data/v5/update/blob.bin", "--skip-if-match"]
            original = devput.serial_cmd
            devput.serial_cmd = fake
            try:
                rc = devput.main()
            finally:
                devput.serial_cmd = original
                sys.argv = argv
            self.assertEqual(rc, 0)

    def test_skip_if_match_with_a_differing_remote_still_sends(self):
        # A different (or absent) remote hash is not a verdict: the tool falls
        # through toward the normal send. Here the kick is never confirmed, so
        # the tool stops at its listener failure without touching a socket.
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "blob.bin")
            payload = os.urandom(5000)
            with open(path, "wb") as fh:
                fh.write(payload)

            def fake(text, wait=6.0):
                if "sha256sum" in text:
                    return "VD%sDV\n" % ("11" * 32)
                return ""  # no KICK_OK: the console never confirms a listener

            argv = sys.argv
            sys.argv = [devput.__file__, "--local", path,
                        "--remote", "/data/v5/update/blob.bin", "--skip-if-match"]
            original = devput.serial_cmd
            devput.serial_cmd = fake
            try:
                with tempfile.TemporaryFile(mode="w+") as sink:
                    saved, sys.stdout = sys.stdout, sink
                    try:
                        rc = devput.main()
                    finally:
                        sys.stdout = saved
            finally:
                devput.serial_cmd = original
                sys.argv = argv
            self.assertEqual(rc, 5)

    def test_connect_retries_until_the_listener_appears(self):
        # A refused connection 8 s after the kick is not a closed port, it is a
        # listener that is not up yet: measured 2026-11-14, the first kick of a
        # 13 MiB image was refused and the same command 20 s later worked. So
        # the connect retries until its deadline instead of failing once.
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "late.bin")
            payload = os.urandom(1000)
            with open(path, "wb") as fh:
                fh.write(payload)
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.addCleanup(srv.close)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            srv.listen(1)
            port = srv.getsockname()[1]

            def accept_late():
                time.sleep(0.7)
                conn, _ = srv.accept()
                with conn:
                    buf = bytearray()
                    while True:
                        block = conn.recv(devput.CHUNK)
                        if not block:
                            break
                        buf += block

            t = threading.Thread(target=accept_late, daemon=True)
            t.start()
            # Join before addCleanup(srv.close) runs (LIFO) so accept() cannot throw EBADF.
            self.addCleanup(t.join, 2.0)
            nbytes, digest = devput.push("127.0.0.1", port, path, connect_deadline=10.0)
            self.assertEqual(nbytes, len(payload))
            self.assertEqual(digest, hashlib.sha256(payload).hexdigest())

    def test_connect_deadline_zero_fails_fast(self):
        # With no deadline the old behaviour stays: one attempt, then the error,
        # so a caller that wants a fast failure is not forced to wait.
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(srv.close)
        srv.bind(("127.0.0.1", 0))
        port = srv.getsockname()[1]  # bound, never listening
        started = time.time()
        with self.assertRaises(OSError):
            devput.connect("127.0.0.1", port, connect_timeout=1.0)
        self.assertLess(time.time() - started, 5.0)

    def test_refuses_paths_outside_data(self):
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "x.bin")
            with open(path, "wb") as fh:
                fh.write(b"x")
            out = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "devkit" / "devput.py"),
                 "--local", path, "--remote", "/etc/shadow"],
                capture_output=True, text=True)
            self.assertNotEqual(out.returncode, 0)
            self.assertIn("/data", out.stderr)

    def test_a_box_whose_gui_owns_80_is_refused_before_the_kick(self):
        # ADR-0029 made 80 the redirect; ADR-0039 made it the plane itself. In
        # either mode an nc listener cannot bind it, so the probe reads the
        # published fact and names the tool that works, instead of kicking a
        # listener that cannot start and then blaming the connect.
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "blob.bin")
            with open(path, "wb") as fh:
                fh.write(b"x" * 100)
            asked = []

            def fake(text, wait=6.0):
                asked.append(text)
                return "GUI_OWNS_80" if "web.transport" in text else ""

            argv = sys.argv
            sys.argv = [devput.__file__, "--local", path,
                        "--remote", "/data/v5/update/blob.bin", "--kick"]
            original = devput.serial_cmd
            devput.serial_cmd = fake
            try:
                with self.assertRaises(SystemExit) as caught:
                    devput.main()
            finally:
                devput.serial_cmd = original
                sys.argv = argv
            self.assertIn("push.py", str(caught.exception))
            self.assertIn("web.transport=http", str(caught.exception))
            self.assertTrue(any("web.transport" in t for t in asked),
                            "the probe asks the fact, not the port")


if __name__ == "__main__":
    unittest.main()
