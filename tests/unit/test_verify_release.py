"""tools/verify_release.py - the downloaded release surface is signed and intact.

The tool is the user-side half of ADR-0058: it verifies the SSH signature on
manifest.json, then checks every artifacts[] and deploy_artifacts[] row,
SHA256SUMS, its manifest_sha256, and the SBOM digest. The venue is a throwaway
directory with a key minted for the test; nothing reads a system path or
writes in the tree (test-discipline R7).
"""
from __future__ import annotations

import contextlib
import copy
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

STRICT_SCHEMA = "v5.release.v3"
V6_SCHEMA = "lg6151m.release.v2"


def sha_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sign_file(path: Path, key: Path, namespace: str) -> None:
    sig = path.with_name(path.name + ".sig")
    if sig.exists():
        sig.unlink()
    subprocess.run(["ssh-keygen", "-Y", "sign", "-f", str(key), "-n", namespace, str(path)],
                   check=True, capture_output=True)


def deploy_row(kind: str, name: str, data: bytes, version: str) -> dict:
    row = {
        "version": version,
        "kind": kind,
        "path": name,
        "bytes": len(data),
        "sha256": sha_bytes(data),
        "target": "test-target",
        "source": "test-source",
        "redistributable": "yes",
        "verified": True,
    }
    row["verification"] = {
        "method": "sha256-bytes-against-registry-v1",
        "result": "match",
        "registry": "VERSIONS.tsv",
        "command": "tools/build/release.py",
        "sha256": row["sha256"],
        "observed_bytes": row["bytes"],
    }
    return row


def default_deploy_specs(schema: str):
    if schema == V6_SCHEMA:
        return [("boot", "boot-v6.img", b"BOOT6"),
                ("rootfs", "rootfs-v6.squashfs", b"ABC6"),
                ("sysupgrade", "lg6151m-v6-sysupgrade.tar", b"TAR6")]
    return [("boot", "boot.img", b"BOOT"),
            ("rootfs", "rootfs.squashfs", b"abc"),
            ("bundle", "update.v5u", b"V5U")]


def write_fixture(directory: Path, key: Path, *, version="5.1.0", schema=STRICT_SCHEMA,
                  flashable=True, deploy_specs=None, mutate=None):
    """Write a complete strict release into directory; return its manifest."""
    directory.mkdir(parents=True, exist_ok=True)
    schema = str(schema)
    if deploy_specs is None:
        deploy_specs = default_deploy_specs(schema)
    artifacts_data = [
        ("VERSION", (version + "\n").encode()),
        ("CHANGELOG.md", ("## [%s] - 2026-12-19\n" % version).encode()),
        ("docs/releases/v%s.md" % version, ("# Release %s\n" % version).encode()),
        ("releases/%s/sbom.spdx.json" % version,
         ('{"spdxVersion": "SPDX-2.3", "name": "venue"}\n').encode()),
    ]
    artifacts = []
    for rel, data in artifacts_data:
        (directory / Path(rel).name).write_bytes(data)
        artifacts.append({"path": rel, "bytes": len(data), "sha256": sha_bytes(data)})
    deploys = []
    for kind, name, data in deploy_specs:
        (directory / name).write_bytes(data)
        deploys.append(deploy_row(kind, name, data, version))
    sums = "".join("%s  %s\n" % (row["sha256"], row["path"]) for row in artifacts).encode()
    (directory / "SHA256SUMS").write_bytes(sums)
    sbom = next(row["sha256"] for row in artifacts if row["path"].endswith("/sbom.spdx.json"))
    manifest = {
        "schema": schema,
        "version": version,
        "tag": "v" + version,
        "commit": "abc123",
        "created_at": "2026-12-19T00:00:00Z",
        "kind": "test",
        "flashable": flashable,
        "signature": "manifest signed; test",
        "release_key": None,
        "manifest_sha256": sha_bytes(sums),
        "locks": {},
        "sbom_sha256": sbom,
        "floor": version,
        "artifacts": artifacts,
        "deploy_artifacts": deploys,
        "notes": "venue release",
    }
    if mutate:
        mutate(manifest)
    manifest_path = directory / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    namespace = "lg6151m-release" if schema == V6_SCHEMA else "v5-release"
    sign_file(manifest_path, key, namespace)
    return manifest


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
        self.manifest = write_fixture(self.dir, self.key)

    def rewrite(self, mutate):
        manifest = copy.deepcopy(self.manifest)
        mutate(manifest)
        (self.dir / "manifest.json").write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        sign_file(self.dir / "manifest.json", self.key, "v5-release")
        self.manifest = manifest

    def run_main(self, *extra):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = vr.main(["--dir", str(self.dir), "--allowed-signers", str(self.signers), *extra])
        return code, out.getvalue(), err.getvalue()

    def test_a_valid_release_verifies_every_signed_row(self):
        ok, _detail = vr.verify_signature(self.manifest_path(), self.dir / "manifest.json.sig",
                                         self.signers)
        self.assertTrue(ok)
        checked, problems = vr.verify_artifacts(self.manifest, self.dir)
        self.assertEqual((checked, problems), (7, []))
        self.assertEqual(self.run_main()[0], 0)

    def manifest_path(self):
        return self.dir / "manifest.json"

    def test_a_signers_file_beside_the_download_is_not_trusted(self):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = vr.main(["--dir", str(self.dir)])
        self.assertEqual(code, 1, "the self-signed fixture must not replace the repository anchor")
        self.assertIn("signature FAILED", err.getvalue())

    def test_a_tampered_artifact_is_refused(self):
        (self.dir / "rootfs.squashfs").write_bytes(b"abd")
        checked, problems = vr.verify_artifacts(self.manifest, self.dir)
        self.assertLess(checked, 7)
        self.assertTrue(any("sha256" in p for p in problems))
        self.assertEqual(self.run_main()[0], 3)

    def test_a_tampered_manifest_is_refused(self):
        with self.manifest_path().open("a", encoding="utf-8") as fh:
            fh.write(" ")
        ok, _detail = vr.verify_signature(self.manifest_path(), self.dir / "manifest.json.sig",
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
                "--allowed-signers", str(self.signers),
                "--verify-rebuild",
                "--local-rootfs", str(local_rootfs),
            ])
        self.assertEqual(code, 0, err.getvalue())

        local_rootfs.write_bytes(b"xyz")
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = vr.main([
                "--dir", str(self.dir),
                "--allowed-signers", str(self.signers),
                "--verify-rebuild",
                "--local-rootfs", str(local_rootfs),
            ])
        self.assertEqual(code, 3)
        self.assertIn("rebuild rootfs mismatch", err.getvalue())

    def test_v6_release_manifest_auto_selects_lg6151m_identity(self):
        v6_dir = self.dir / "v6"
        v6_dir.mkdir()
        pub = self.key.with_suffix(".pub").read_text(encoding="utf-8").strip()
        v6_signers = v6_dir / "release_allowed_signers"
        v6_signers.write_text("release@lg6151m " + pub + "\n", encoding="utf-8")
        write_fixture(v6_dir, self.key, version="6.0.0-alpha.1", schema=V6_SCHEMA)
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = vr.main(["--dir", str(v6_dir), "--allowed-signers", str(v6_signers)])
        self.assertEqual(code, 0, err.getvalue())
        self.assertIn("release@lg6151m", out.getvalue())

    def test_empty_deploy_artifacts_cannot_be_flashable(self):
        def mutate(m):
            m["deploy_artifacts"] = []
            m["flashable"] = True
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 2)
        self.assertIn("non-empty deploy_artifacts", err)

    def test_zero_artifacts_and_zero_deploy_rows_do_not_pass(self):
        def mutate(m):
            m["artifacts"] = []
            m["deploy_artifacts"] = []
            m["flashable"] = False
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 2)
        self.assertIn("at least one signed artifact", err)

    def test_zero_deploy_rows_are_refused_even_when_not_flashable(self):
        def mutate(m):
            m["deploy_artifacts"] = []
            m["flashable"] = False
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 2)
        self.assertIn("non-empty deploy_artifacts", err)

    def test_artifacts_are_hashed_and_bytes_checked(self):
        def mutate(m):
            m["artifacts"][0]["sha256"] = "0" * 64
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 3)
        self.assertIn("sha256", err)

        self.manifest = write_fixture(self.dir, self.key)
        (self.dir / "CHANGELOG.md").unlink()
        code, _out, err = self.run_main()
        self.assertEqual(code, 3)
        self.assertIn("CHANGELOG.md: missing", err)

    def test_manifest_sha256_must_match_sha256sums(self):
        def mutate(m):
            m["manifest_sha256"] = "0" * 64
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 3)
        self.assertIn("manifest_sha256", err)

    def test_sbom_sha256_must_match_the_actual_signed_sbom(self):
        def mutate(m):
            m["sbom_sha256"] = "0" * 64
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 3)
        self.assertIn("sbom_sha256", err)

        self.manifest = write_fixture(self.dir, self.key)
        (self.dir / "sbom.spdx.json").write_bytes(b"tampered\n")
        code, _out, err = self.run_main()
        self.assertEqual(code, 3)
        self.assertIn("sbom.spdx.json", err)

    def test_sha256sums_rows_must_match_artifacts(self):
        def mutate(m):
            sums = (self.dir / "SHA256SUMS").read_text(encoding="utf-8")
            (self.dir / "SHA256SUMS").write_text(sums + ("0" * 64 + "  extra.txt\n"), encoding="utf-8")
            m["manifest_sha256"] = hashlib.sha256((self.dir / "SHA256SUMS").read_bytes()).hexdigest()
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 3)
        self.assertIn("extra row", err)

    def test_duplicate_and_unsafe_paths_are_refused(self):
        def duplicate_path(m):
            m["artifacts"].append(copy.deepcopy(m["artifacts"][0]))
        self.rewrite(duplicate_path)
        self.assertEqual(self.run_main()[0], 2)

        self.manifest = write_fixture(self.dir, self.key)

        def duplicate_basename(m):
            row = copy.deepcopy(m["artifacts"][0])
            row["path"] = "elsewhere/" + Path(row["path"]).name
            m["artifacts"].append(row)
        self.rewrite(duplicate_basename)
        self.assertEqual(self.run_main()[0], 2)

        self.manifest = write_fixture(self.dir, self.key)

        def traversal(m):
            m["artifacts"][0]["path"] = "../escaped"
        self.rewrite(traversal)
        code, _out, err = self.run_main()
        self.assertEqual(code, 2)
        self.assertIn("unsafe", err)

        self.manifest = write_fixture(self.dir, self.key)

        def deploy_traversal(m):
            m["deploy_artifacts"][0]["path"] = "../rootfs.squashfs"
        self.rewrite(deploy_traversal)
        self.assertEqual(self.run_main()[0], 2)

    def test_malformed_field_types_fail_closed(self):
        self.manifest = write_fixture(self.dir, self.key)
        del self.manifest["artifacts"][0]["sha256"]
        (self.dir / "manifest.json").write_text(json.dumps(self.manifest), encoding="utf-8")
        sign_file(self.dir / "manifest.json", self.key, "v5-release")
        self.assertIn(self.run_main()[0], (2,))

        self.manifest = write_fixture(self.dir, self.key)
        self.manifest["deploy_artifacts"] = "not-a-list"
        (self.dir / "manifest.json").write_text(json.dumps(self.manifest), encoding="utf-8")
        sign_file(self.dir / "manifest.json", self.key, "v5-release")
        self.assertEqual(self.run_main()[0], 2)

    def test_deploy_sha_and_bytes_must_match_the_file(self):
        def mutate(m):
            row = m["deploy_artifacts"][0]
            row["sha256"] = "0" * 64
            row["verification"]["sha256"] = "0" * 64
        self.rewrite(mutate)
        self.assertEqual(self.run_main()[0], 3)

        self.manifest = write_fixture(self.dir, self.key)

        def bytes_bad(m):
            row = m["deploy_artifacts"][0]
            row["bytes"] += 1
            row["verification"]["observed_bytes"] += 1
        self.rewrite(bytes_bad)
        code, _out, err = self.run_main()
        self.assertEqual(code, 3)
        self.assertIn("size", err)

    def test_verified_self_claim_without_evidence_is_refused(self):
        def mutate(m):
            del m["deploy_artifacts"][0]["verification"]
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 2)
        self.assertIn("verification", err)

    def test_flashable_requires_every_row_verified(self):
        def mutate(m):
            row = m["deploy_artifacts"][0]
            row["verified"] = False
            row.pop("verification", None)
        self.rewrite(mutate)
        code, _out, err = self.run_main()
        self.assertEqual(code, 2)
        self.assertIn("flashable=true requires every deploy row verified", err)

    def test_redistributable_no_and_unknown_are_refused_in_strict_manifests(self):
        for value in ("no", "unknown"):
            self.manifest = write_fixture(self.dir, self.key)
            def mutate(m, value=value):
                m["deploy_artifacts"][0]["redistributable"] = value
            self.rewrite(mutate)
            code, _out, err = self.run_main()
            self.assertEqual(code, 2)
            self.assertIn("redistributable", err)

    def test_old_schema_cannot_opt_out_of_strict_rules(self):
        self.manifest = write_fixture(self.dir, self.key)
        self.manifest["schema"] = "v5.release.v2"
        (self.dir / "manifest.json").write_text(json.dumps(self.manifest), encoding="utf-8")
        sign_file(self.dir / "manifest.json", self.key, "v5-release")
        code, _out, err = self.run_main()
        self.assertEqual(code, 2)
        self.assertIn("unsupported manifest schema", err)


if __name__ == "__main__":
    unittest.main()
