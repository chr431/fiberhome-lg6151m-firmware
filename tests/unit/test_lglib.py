"""Unit tests for tools/lglib shared helpers."""
from __future__ import annotations

import hashlib
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

from lglib.hashing import file_digest, md5_file, sha256_bytes, sha256_file  # noqa: E402


class HashingTests(unittest.TestCase):
    def test_file_and_bytes_digests_match_hashlib(self) -> None:
        payload = b"lg6151m-lglib-test-" * 100
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "sample.bin"
            p.write_bytes(payload)
            self.assertEqual(sha256_bytes(payload), hashlib.sha256(payload).hexdigest())
            self.assertEqual(sha256_file(p, chunk=17), hashlib.sha256(payload).hexdigest())
            self.assertEqual(md5_file(p, chunk=19), hashlib.md5(payload).hexdigest())
            self.assertEqual(file_digest(p, "sha256"), hashlib.sha256(payload).hexdigest())


if __name__ == "__main__":
    unittest.main()
