"""Host tests for tools/devkit/depot.py.

The venue is a temporary tree and a loopback server bound to port 0: no
device, no network beyond 127.0.0.1, and nothing left in the repository
(test-discipline R7). The tool's refusals are the point - a request can name
a file, never a location.
"""
from __future__ import annotations

import hashlib
import http.client
import os
import shutil
import socket
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import depot  # noqa: E402


class DepotTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="v5-depot-test-"))
        self.addCleanup(shutil.rmtree, str(self.root), True)
        self.serve = self.root / "serve"
        self.uploads = self.root / "uploads"
        self.serve.mkdir()
        self.uploads.mkdir()
        self.depot = depot.Depot(self.serve, upload_dir=self.uploads,
                                 host="127.0.0.1", port=0)
        self.port = self.depot.start()
        self.addCleanup(self.depot.stop)

    def request(self, method: str, path: str, body: bytes | None = None,
                port: int | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", port or self.port, timeout=10)
        try:
            conn.request(method, path, body=body)
            resp = conn.getresponse()
            return resp.status, resp.read(), resp.headers
        finally:
            conn.close()

    def test_get_returns_bytes_and_head_has_no_body(self):
        payload = bytes(range(256)) * 512
        (self.serve / "boot.img").write_bytes(payload)

        status, body, headers = self.request("GET", "/boot.img")
        self.assertEqual(status, 200)
        self.assertEqual(body, payload)
        self.assertEqual(int(headers["Content-Length"]), len(payload))

        status, body, headers = self.request("HEAD", "/boot.img")
        self.assertEqual(status, 200)
        self.assertEqual(body, b"")
        self.assertEqual(int(headers["Content-Length"]), len(payload))

        # The rest of the GET surface: a liveness word and the digest listing.
        status, body, _ = self.request("GET", "/ping")
        self.assertEqual(status, 200)
        self.assertEqual(body, b"depot")
        status, body, _ = self.request("GET", "/list")
        self.assertEqual(status, 200)
        name, size, digest = body.decode("utf-8").strip().split("\t")
        self.assertEqual(name, "boot.img")
        self.assertEqual(int(size), len(payload))
        self.assertEqual(digest, hashlib.sha256(payload).hexdigest())

        status, _, _ = self.request("GET", "/missing.img")
        self.assertEqual(status, 404)

    def test_no_escape_from_serve_dir(self):
        secret = b"SECRET-ABOVE-THE-SERVE-DIR" * 8
        (self.root / "secret").write_bytes(secret)
        (self.serve / "sub").mkdir()
        (self.serve / "sub" / "x").write_bytes(b"one-level-down")

        for path in ("/../secret", "/..%2Fsecret", "/a/b", "/sub/x"):
            status, body, _ = self.request("GET", path)
            self.assertEqual(status, 404, path)
            self.assertNotIn(secret[:16], body, path)
        status, body, _ = self.request("GET", "/sub/x")
        self.assertNotEqual(body, b"one-level-down")
        status, _, _ = self.request("HEAD", "/../secret")
        self.assertEqual(status, 404)

    def test_put_stores_byte_exact(self):
        payload = bytes(range(256)) * 300
        digest = hashlib.sha256(payload).hexdigest()
        status, body, _ = self.request("PUT", "/up/boot.img?sha256=" + digest,
                                       body=payload)
        self.assertEqual(status, 200)
        self.assertEqual((self.uploads / "boot.img").read_bytes(), payload)
        self.assertEqual(sorted(os.listdir(self.uploads)), ["boot.img"])

        record = self.depot.records[-1]
        self.assertEqual(record["method"], "PUT")
        self.assertEqual(record["status"], 200)
        self.assertEqual(record["bytes"], len(payload))
        self.assertEqual(record["sha256"], digest)

    def test_put_with_wrong_digest_is_refused(self):
        payload = b"the body the client actually sent " * 100
        wrong = hashlib.sha256(b"something else").hexdigest()
        status, body, _ = self.request("PUT", "/up/blob.bin?sha256=" + wrong,
                                       body=payload)
        self.assertEqual(status, 422)
        self.assertIn(wrong.encode("ascii"), body)
        self.assertIn(hashlib.sha256(payload).hexdigest().encode("ascii"), body)
        self.assertEqual(os.listdir(self.uploads), [])
        self.assertEqual(self.depot.records[-1]["status"], 422)

    def test_the_journal_has_an_answer_before_it_leaves(self):
        # 2026-12-03, CI: the entry was appended a few microseconds after the
        # response was written, and a reader on the answer's heel found the
        # journal empty. The guard notes a byte that left before its entry
        # existed, so this is decided at the write, not by a sleep.
        seen = []

        class Guarded:
            closed = False

            def __init__(self, inner, journal):
                self._inner, self._journal = inner, journal

            def write(self, data):
                if not self._journal:
                    seen.append("the answer left before the journal had it")
                self._inner.write(data)

            def flush(self):
                self._inner.flush()

            def close(self):
                self.closed = True
                self._inner.close()

        class Witness(depot._Handler):
            def setup(self):
                super().setup()
                self.wfile = Guarded(self.wfile, self.server.depot.records)

        uploads = self.root / "uploads-2"
        second = depot.Depot(self.serve, upload_dir=uploads, host="127.0.0.1", port=0)
        with mock.patch.object(depot, "_Handler", Witness):
            port = second.start()
        self.addCleanup(second.stop)

        payload = bytes(range(256)) * 64
        status, _, _ = self.request("PUT", "/up/state.txt", body=payload, port=port)
        self.assertEqual(status, 200)
        self.assertEqual((uploads / "state.txt").read_bytes(), payload)
        self.assertEqual(seen, [])
        record = second.records[-1]
        self.assertEqual((record["method"], record["status"], record["bytes"]),
                         ("PUT", 200, len(payload)))

    def test_stop_releases_port(self):
        port = self.port
        self.depot.stop()
        self.addCleanup(self.depot.stop)

        # A listener still holding the port would refuse this bind; no
        # SO_REUSEADDR, so a stale listener cannot hide behind it either.
        again = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(again.close)
        again.bind(("127.0.0.1", port))
        again.listen(1)
        self.assertEqual(again.getsockname()[1], port)


if __name__ == "__main__":
    unittest.main()
