"""tools/verify_release.py - the downloaded release is signed and intact.

The tool is the user-side half of ADR-0058: it verifies the SSH signature on
manifest.json, then hashes every deploy artifact the manifest names. The venue
is a throwaway directory with a key minted for the test; nothing reads a
system path or writes in the tree (test-discipline R7).
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

import verify_release as vr  # noqa: E402


@unittest.skipUnless(shutil.which("ssh-keygen"), "ssh-keygen not installed")
class VerifyReleaseTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.key = self.dir / "release-key"
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(self.key)],
                       check=True, capture_output=True)
        pub = self.key.with_suffix(".pub").read_text(encoding="utf-8").strip()
        self.signers = self.dir / "release_allowed_signers"
        self.signers.write_text("release@v5 " + pub + "\n", encoding="utf-8")
        artifact = self.dir / "rootfs.squashfs"
        artifact.write_bytes(b"abc")
        self.manifest = {
            "schema": "v5.release.v2",
            "version": "5.1.0",
            "commit": "abc123",
            "deploy_artifacts": [{"path": "rootfs.squashfs", "bytes": 3,
                                  "sha256": hashlib.sha256(b"abc").hexdigest()}],
        }
        self.manifest_path = self.dir / "manifest.json"
        self.manifest_path.write_text(json.dumps(self.manifest), encoding="utf-8")
        subprocess.run(["ssh-keygen", "-Y", "sign", "-f", str(self.key),
                        "-n", "v5-release", str(self.manifest_path)],
                       check=True, capture_output=True)

    def run_main(self):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = vr.main(["--dir", str(self.dir)])
        return code, out.getvalue(), err.getvalue()

    def test_a_valid_release_verifies(self):
        ok, _detail = vr.verify_signature(self.manifest_path, self.dir / "manifest.json.sig",
                                         self.signers)
        self.assertTrue(ok)
        self.assertEqual(vr.verify_artifacts(self.manifest, self.dir), (1, []))
        self.assertEqual(self.run_main()[0], 0)

    def test_a_tampered_artifact_is_refused(self):
        (self.dir / "rootfs.squashfs").write_bytes(b"abd")
        checked, problems = vr.verify_artifacts(self.manifest, self.dir)
        self.assertEqual(checked, 0)
        self.assertTrue(any("sha256" in p for p in problems))
        self.assertEqual(self.run_main()[0], 3)

    def test_a_tampered_manifest_is_refused(self):
        with self.manifest_path.open("a", encoding="utf-8") as fh:
            fh.write(" ")
        ok, _detail = vr.verify_signature(self.manifest_path, self.dir / "manifest.json.sig",
                                         self.signers)
        self.assertFalse(ok)
        self.assertEqual(self.run_main()[0], 1)

    def test_a_missing_signature_is_named(self):
        (self.dir / "manifest.json.sig").unlink()
        code, _out, err = self.run_main()
        self.assertEqual(code, 2)
        self.assertIn("manifest.json.sig", err)

    def test_verify_rebuild_checks_rootfs_and_unsigned_boot_payload(self):
        local_rootfs = self.dir / "local-rootfs.squashfs"
        local_rootfs.write_bytes(b"abc")
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = vr.main([
                "--dir", str(self.dir),
                "--verify-rebuild",
                "--local-rootfs", str(local_rootfs),
            ])
        self.assertEqual(code, 0, err.getvalue())

        local_rootfs.write_bytes(b"xyz")
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = vr.main([
                "--dir", str(self.dir),
                "--verify-rebuild",
                "--local-rootfs", str(local_rootfs),
            ])
        self.assertEqual(code, 3)
        self.assertIn("rebuild rootfs mismatch", err.getvalue())


if __name__ == "__main__":
    unittest.main()
