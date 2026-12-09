"""Host tests for tools/build/fetch_inputs.py - the one fetch path.

The venue is a throwaway directory with a synthetic baseline, not this
checkout: the tool has to refuse a bad hash before it writes, and a refusal
must leave nothing behind.
"""
import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import fetch_inputs  # noqa: E402


def write_baseline(directory: Path, payload: bytes, digest: str = "") -> None:
    files = directory / "files"
    files.mkdir(parents=True, exist_ok=True)
    (files / "base.squashfs").write_bytes(payload)
    manifest = {
        "schema": fetch_inputs.SCHEMA,
        "id": "test",
        "entries": [{
            "file": "files/base.squashfs",
            "dest": "_local/baseline/base.squashfs",
            "bytes": len(payload),
            "sha256": digest or fetch_inputs.sha256(files / "base.squashfs"),
            "mode": "0644",
        }],
    }
    (directory / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")


class FetchInputsTests(unittest.TestCase):
    def test_a_matching_baseline_installs_into_local(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            baseline = root / "baseline"
            write_baseline(baseline, b"base-bytes")
            repo = root / "repo"
            repo.mkdir()
            rc = fetch_inputs.install_baseline(baseline, repo, False, True)
            self.assertEqual(rc, 0)
            self.assertEqual((repo / "_local/baseline/base.squashfs").read_bytes(), b"base-bytes")

    def test_a_wrong_hash_is_refused_before_anything_lands(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            baseline = root / "baseline"
            write_baseline(baseline, b"base-bytes", digest="0" * 64)
            repo = root / "repo"
            repo.mkdir()
            with self.assertRaises(fetch_inputs.FetchError):
                fetch_inputs.install_baseline(baseline, repo, False, True)
            self.assertFalse((repo / "_local/baseline/base.squashfs").exists())

    def test_an_existing_different_file_is_refused_without_force(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            baseline = root / "baseline"
            write_baseline(baseline, b"base-bytes")
            repo = root / "repo"
            dest = repo / "_local/baseline/base.squashfs"
            dest.parent.mkdir(parents=True)
            dest.write_bytes(b"someone-elses-build")
            with self.assertRaises(fetch_inputs.FetchError):
                fetch_inputs.install_baseline(baseline, repo, False, True)

    def test_a_toolchain_row_without_a_pinned_url_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            (repo / "toolchain.lock").write_text(
                "name\tversion\tsource\tsha256\tnotes\n"
                "cross\tlocal\t_local/toolchains/cross\t-\tlocal only\n",
                encoding="utf-8")
            with self.assertRaises(fetch_inputs.FetchError):
                fetch_inputs.fetch_toolchain(repo, "cross", False)

    def test_fetch_firmware_verifies_and_refuses_bad_hash(self):
        import hashlib
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            (repo / "packages").mkdir()
            payload = b"fw-blob"
            digest = hashlib.sha256(payload).hexdigest()
            (repo / "packages/p4-firmware-inventory.tsv").write_text(
                "name\tpath\tbytes\tsha256\torigin\tredistributable\tlicense\tnotes\n"
                f"fw\t/lib/firmware/mediatek/mt7996/mt7992_test.bin\t{len(payload)}\t{digest}\tupstream\tyes\tMIT\ttest\n",
                encoding="utf-8",
            )
            rc = fetch_inputs.fetch_firmware(
                repo, fetcher=lambda _u, dst: dst.write_bytes(payload)
            )
            self.assertEqual(rc, 0)
            self.assertEqual((repo / "_local/firmware/mt7996-upstream/mt7992_test.bin").read_bytes(), payload)

            with self.assertRaises(fetch_inputs.FetchError):
                fetch_inputs.fetch_firmware(
                    repo, force=True, fetcher=lambda _u, dst: dst.write_bytes(b"bad-blob")
                )
            self.assertFalse((repo / "_local/firmware/mt7996-upstream/mt7992_test.bin.part").exists())


if __name__ == "__main__":
    unittest.main()
