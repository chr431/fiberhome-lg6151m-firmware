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
from lglib.tsv import read_tsv_dicts, read_tsv_rows  # noqa: E402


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


class TsvTests(unittest.TestCase):
    def test_read_tsv_rows_and_dicts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "sample.tsv"
            p.write_text("# comment\n\nname\tval\nfoo\t 1 \nbar\t2\n", encoding="utf-8")
            self.assertEqual(read_tsv_rows(p, ("name", "val")), [["foo", "1"], ["bar", "2"]])
            rows = read_tsv_dicts(p, ["name", "val"], include_line=True)
            self.assertEqual(rows, [
                {"name": "foo", "val": " 1 ", "_line": "4"},
                {"name": "bar", "val": "2", "_line": "5"},
            ])
            with self.assertRaises(ValueError):
                read_tsv_rows(p, ("other", "val"))
            with self.assertRaises(ValueError):
                read_tsv_dicts(p, ["other", "val"])

    def test_read_tsv_dicts_empty_and_no_header(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "empty.tsv"
            p.write_text("# only comment\n\n", encoding="utf-8")
            self.assertEqual(read_tsv_dicts(p), [])
            with self.assertRaises(ValueError):
                read_tsv_dicts(p, ["a", "b"])
            with self.assertRaises(ValueError):
                read_tsv_rows(p, ("a", "b"))

            crlf = Path(td) / "crlf.tsv"
            crlf.write_bytes(b"a\tb\r\n1\t2\r\n\r\n")
            self.assertEqual(read_tsv_dicts(str(crlf), ["a", "b"], skip_comments=False),
                             [{"a": "1", "b": "2"}])


if __name__ == "__main__":
    unittest.main()
