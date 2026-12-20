import pytest
pytestmark = [pytest.mark.gate, pytest.mark.docs]

import hashlib
import copy
import json
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys_path_needed = ROOT / "tools" / "check"
import sys  # noqa: E402

sys.path.insert(0, str(sys_path_needed))

import repocheck  # noqa: E402


def git(repo, *args):
    subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True)


class TagStateTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        git(self.repo, "init", "-q")
        (self.repo / "f.txt").write_text("x\n", encoding="utf-8")
        git(self.repo, "add", "f.txt")
        git(self.repo, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
            "commit", "-q", "-m", "c1")
        git(self.repo, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
            "tag", "-a", "v1.0.0", "-m", "annotated")
        git(self.repo, "tag", "v1.0.1")  # lightweight

    def test_annotated_tag_is_detected_as_unsigned(self):
        exists, annotated, signed = repocheck.tag_state("1.0.0", root=self.repo)
        self.assertEqual((exists, annotated, signed), (True, True, False))

    def test_lightweight_tag_is_not_annotated(self):
        exists, annotated, signed = repocheck.tag_state("1.0.1", root=self.repo)
        self.assertEqual((exists, annotated, signed), (True, False, False))

    def test_missing_tag_is_all_false(self):
        self.assertEqual(repocheck.tag_state("9.9.9", root=self.repo),
                         (False, False, False))


class VersionShapeTests(unittest.TestCase):
    """The major is judged only at a release: main carries V6, release/5.0 V5.

    The default check runs on both branches, so it judges the shape; a release
    cut from the V5 lineage must call itself 5.x.
    """

    def test_a_six_passes_the_default_check(self):
        self.assertIsNone(repocheck.version_problem("6.0.0-alpha.3"))
        # The charter's intermediate: a dev build sorts below the number it follows.
        self.assertIsNone(repocheck.version_problem("6.0.0-alpha.1.dev.1"))
        self.assertLess(repocheck.version_key("6.0.0-alpha.1.dev.1"),
                        repocheck.version_key("6.0.0-alpha.1"))

    def test_a_six_passes_release_default_and_is_refused_for_v5(self):
        self.assertIsNone(repocheck.version_problem("6.0.0-alpha.3", release=True))
        problem = repocheck.version_problem("6.0.0-alpha.3", release=True, generation="v5")
        self.assertIn("not a 5.x", problem)

    def test_a_five_passes_legacy_and_is_refused_for_v6_default(self):
        self.assertIsNone(repocheck.version_problem("5.0.0"))
        self.assertIsNone(repocheck.version_problem("5.0.0", release=True, generation="v5"))
        problem = repocheck.version_problem("5.0.0", release=True)
        self.assertIn("not a 6.x", problem)

    def test_a_malformed_version_is_refused_in_both(self):
        self.assertIn("invalid semver", repocheck.version_problem("6.0.0-alpha"))
        self.assertIn("invalid semver", repocheck.version_problem("v6.0.0", release=True))


class TagSignatureTests(unittest.TestCase):
    """Charter 5.3 needs to see both signature shapes, and only one was read.

    GPG signs into a `gpgsig` header; an SSH signature is an armored block
    after the message. The gate knew the header alone, so the first tag made
    under the rule - this release's - read as unsigned (2026-11-22).
    """

    def test_a_gpg_header_is_a_signature(self):
        raw = ("object abc\ntype commit\ntag v1\ntagger t 1 +0000\n\n"
               "gpgsig -----BEGIN PGP SIGNATURE-----\n xyz\n")
        self.assertTrue(repocheck.tag_is_signed(raw))

    def test_an_ssh_signature_after_the_message_is_a_signature(self):
        raw = ("object abc\ntype commit\ntag v1\ntagger t 1 +0000\n\n"
               "the message\n-----BEGIN SSH SIGNATURE-----\nAAAA\n"
               "-----END SSH SIGNATURE-----\n")
        self.assertTrue(repocheck.tag_is_signed(raw))

    def test_a_plain_annotated_tag_is_not_signed(self):
        self.assertFalse(repocheck.tag_is_signed(
            "object abc\ntype commit\ntag v1\n\njust a message\n"))


class ReleaseVersionsTests(unittest.TestCase):
    def test_the_ledgers_releases_exclude_dev_builds_and_generations(self):
        with tempfile.TemporaryDirectory() as td:
            ledger = Path(td) / "VERSIONS.tsv"
            ledger.write_text(
                "path\tversion\tkind\ttarget\tsha256\tsource\tnotes\n"
                "out/a.sq\t5.0.0-beta.1\trootfs\tp26\ta\tbuild\t-\n"
                "out/b.sq\t5.0.0-beta.1.dev.1\trootfs\tp26\tb\tbuild\t-\n"
                "out/c.img\tg18\tboot\tp25\tc\tbuild\t-\n"
                "out/d.sq\t5.0.0-beta.1\trootfs\tp26\td\tbuild\t-\n",
                encoding="utf-8",
            )
            versions = repocheck.release_versions(root=td)
            self.assertEqual(versions, ["5.0.0-beta.1"])
            self.assertNotIn("5.0.0-beta.1.dev.1", versions)
            self.assertNotIn("g18", versions)


class TagPolicyTests(unittest.TestCase):
    """Charter 5.3: every release tag in the public repo must be annotated and signed."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        git(self.repo, "init", "-q")
        (self.repo / "f.txt").write_text("x\n", encoding="utf-8")
        git(self.repo, "add", "f.txt")
        git(self.repo, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
            "commit", "-q", "-m", "c1")
        git(self.repo, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
            "tag", "-a", "v1.0.0", "-m", "annotated")
        git(self.repo, "tag", "v1.0.1")  # lightweight

    def test_no_pre_charter_tags_are_grandfathered(self):
        self.assertEqual(len(repocheck.PRE_CHARTER_TAGS), 0)
        self.assertIsNotNone(repocheck.tag_problem("5.0.0-alpha.35", root=self.repo))

    def test_a_release_after_the_cut_off_must_be_signed(self):
        self.assertIn("unsigned", repocheck.tag_problem("1.0.0", root=self.repo))

    def test_a_lightweight_tag_is_named_as_such(self):
        self.assertIn("not annotated", repocheck.tag_problem("1.0.1", root=self.repo))

    def test_a_missing_tag_is_a_build_not_a_release(self):
        self.assertIn("has no tag", repocheck.tag_problem("9.9.9", root=self.repo))


def digest_of(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def release_venue(repo, version="5.1.0", message=None, manifest_edit=None, sign=True):
    """A tag whose tree carries a release directory, the way release.py makes one:
    VERSION, the changelog, the notes and the SBOM, each hashed in SHA256SUMS,
    the manifest naming the digest of that list, the tag naming the manifest's.

    `message` replaces the tag's message; `manifest_edit` may corrupt the
    manifest before it is committed.
    """
    files = {
        "VERSION": (version + "\n").encode(),
        "CHANGELOG.md": ("## [%s] - 2026-12-03\n" % version).encode(),
        "docs/releases/v%s.md" % version: ("# Release %s\n" % version).encode(),
        "releases/%s/sbom.spdx.json" % version: b'{"spdxVersion": "SPDX-2.3"}\n',
    }
    for path, data in files.items():
        (repo / path).parent.mkdir(parents=True, exist_ok=True)
        (repo / path).write_bytes(data)
    deploy_data = b"VENUE-ROOTFS"
    deploy_sha = digest_of(deploy_data)
    (repo / "VERSIONS.tsv").write_text(
        "path\tversion\tkind\ttarget\tsha256\tsource\tnotes\tbytes\tredistributable\n"
        "out/release-%s/rootfs.squashfs\t%s\trootfs\ttest-target\t%s\ttest-source\t"
        "deploy fixture\t%d\tyes\n" % (version, version, deploy_sha, len(deploy_data)),
        encoding="utf-8", newline="\n")
    artifacts = [{"path": path, "bytes": len(data), "sha256": digest_of(data)}
                 for path, data in sorted(files.items())]
    sums = "".join("%s  %s\n" % (a["sha256"], a["path"]) for a in artifacts).encode()
    (repo / "releases" / version / "SHA256SUMS").write_bytes(sums)
    digest = digest_of(sums)
    sbom_digest = digest_of(files["releases/%s/sbom.spdx.json" % version])
    deploy = {
        "version": version,
        "kind": "rootfs",
        "target": "test-target",
        "path": "rootfs.squashfs",
        "bytes": len(deploy_data),
        "sha256": deploy_sha,
        "source": "test-source",
        "redistributable": "yes",
        "verified": True,
        "observed_bytes": len(deploy_data),
        "verification": {
            "method": "sha256-bytes-against-registry-v1",
            "result": "match",
            "registry": "VERSIONS.tsv",
            "command": "tools/build/release.py",
            "sha256": deploy_sha,
            "observed_bytes": len(deploy_data),
        },
    }
    manifest = {
        "schema": "v5.release.v3",
        "version": version,
        "tag": "v" + version,
        "commit": "venue",
        "created_at": "2026-12-19T00:00:00Z",
        "kind": "test",
        "flashable": False,
        "signature": "manifest signed; venue",
        "release_key": None,
        "manifest_sha256": digest,
        "locks": {},
        "sbom_sha256": sbom_digest,
        "floor": version,
        "notes": "venue",
        "artifacts": artifacts,
        "deploy_artifacts": [deploy],
    }
    if manifest_edit:
        manifest_edit(manifest)
    (repo / "releases" / version / "manifest.json").write_bytes(
        json.dumps(manifest, indent=2).encode() + b"\n")
    if sign:
        if not shutil.which("ssh-keygen"):
            raise unittest.SkipTest("ssh-keygen not installed")
        keydir = tempfile.TemporaryDirectory()
        try:
            key = Path(keydir.name) / "venue-key"
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(key)],
                           check=True, capture_output=True)
            pub = key.with_suffix(".pub").read_text(encoding="utf-8").strip()
            signers = repo / "docs/reference/release_allowed_signers"
            signers.parent.mkdir(parents=True, exist_ok=True)
            signers.write_text("release@v5 " + pub + "\n", encoding="utf-8")
            subprocess.run(["ssh-keygen", "-Y", "sign", "-f", str(key), "-n", "v5-release",
                            str(repo / "releases" / version / "manifest.json")],
                           check=True, capture_output=True)
        finally:
            keydir.cleanup()
    git(repo, "-c", "core.autocrlf=false", "add", "-A")
    git(repo, "-c", "core.autocrlf=false", "-c", "user.email=t@example.invalid",
        "-c", "user.name=t", "commit", "-q", "-m", "release")
    git(repo, "-c", "user.email=t@example.invalid", "-c", "user.name=t", "tag", "-a", "v" + version,
        "-m", message or ("v%s: test; manifest sha256 %s" % (version, digest)))
    return digest


def strict_deploy_venue(repo, version="5.1.0", manifest_edit=None, registry_edit=None):
    """A complete strict release with all three deploy rows and a signed manifest."""
    current = repo / "releases" / version
    current.mkdir(parents=True, exist_ok=True)
    files = {
        "VERSION": (version + "\n").encode(),
        "CHANGELOG.md": ("## [%s] - 2026-12-19\n" % version).encode(),
        "docs/releases/v%s.md" % version: ("# Release %s\n" % version).encode(),
        "releases/%s/sbom.spdx.json" % version: b'{"spdxVersion": "SPDX-2.3"}\n',
    }
    for rel, data in files.items():
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        (repo / rel).write_bytes(data)
    artifacts = [{"path": rel, "bytes": len(data), "sha256": digest_of(data)}
                 for rel, data in sorted(files.items())]
    specs = (("boot", "boot.img", b"BOOT5"),
             ("rootfs", "rootfs.squashfs", b"ROOT5"),
             ("bundle", "update.v5u", b"V5U5"))
    registry = []
    deploys = []
    for kind, name, data in specs:
        row = {"path": "out/release-%s/%s" % (version, name), "version": version,
               "kind": kind, "target": "test-target", "sha256": digest_of(data),
               "source": "test-source", "notes": "deploy fixture",
               "bytes": str(len(data)), "redistributable": "yes"}
        registry.append(row)
    if registry_edit:
        registry_edit(registry)
    lines = ["path\tversion\tkind\ttarget\tsha256\tsource\tnotes\tbytes\tredistributable\n"]
    for row in registry:
        lines.append("\t".join(row.get(k, "") for k in
                      ("path", "version", "kind", "target", "sha256", "source",
                       "notes", "bytes", "redistributable")) + "\n")
    (repo / "VERSIONS.tsv").write_text("".join(lines), encoding="utf-8", newline="\n")
    for _kind, name, data in specs:
        row = {"version": version, "kind": _kind, "path": name, "bytes": str(len(data)),
               "sha256": digest_of(data), "target": "test-target", "source": "test-source",
               "redistributable": "yes", "verified": True}
        row["bytes"] = len(data)
        row["observed_bytes"] = len(data)
        row["verification"] = {"method": "sha256-bytes-against-registry-v1",
                               "result": "match", "registry": "VERSIONS.tsv",
                               "command": "tools/build/release.py",
                               "sha256": row["sha256"], "observed_bytes": row["bytes"]}
        deploys.append(row)
    sums = "".join("%s  %s\n" % (a["sha256"], a["path"]) for a in artifacts).encode()
    (current / "SHA256SUMS").write_bytes(sums)
    digest = digest_of(sums)
    manifest = {
        "schema": "v5.release.v3", "version": version, "tag": "v" + version,
        "commit": "venue", "created_at": "2026-12-19T00:00:00Z", "kind": "test",
        "flashable": True, "signature": "manifest signed; venue", "release_key": None,
        "manifest_sha256": digest, "locks": {}, "floor": version,
        "sbom_sha256": digest_of(files["releases/%s/sbom.spdx.json" % version]),
        "notes": "venue", "artifacts": artifacts, "deploy_artifacts": deploys,
    }
    if manifest_edit:
        manifest_edit(manifest)
    (current / "manifest.json").write_bytes(json.dumps(manifest, indent=2).encode() + b"\n")
    if not shutil.which("ssh-keygen"):
        raise unittest.SkipTest("ssh-keygen not installed")
    keydir = tempfile.TemporaryDirectory()
    try:
        key = Path(keydir.name) / "venue-key"
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(key)],
                       check=True, capture_output=True)
        pub = key.with_suffix(".pub").read_text(encoding="utf-8").strip()
        signers = repo / "docs/reference/release_allowed_signers"
        signers.parent.mkdir(parents=True, exist_ok=True)
        signers.write_text("release@v5 " + pub + "\n", encoding="utf-8")
        subprocess.run(["ssh-keygen", "-Y", "sign", "-f", str(key), "-n", "v5-release",
                        str(current / "manifest.json")], check=True, capture_output=True)
    finally:
        keydir.cleanup()
    git(repo, "-c", "core.autocrlf=false", "add", "-A")
    git(repo, "-c", "core.autocrlf=false", "-c", "user.email=t@example.invalid",
        "-c", "user.name=t", "commit", "-q", "-m", "strict deploy release")
    git(repo, "-c", "core.autocrlf=false", "-c", "user.email=t@example.invalid",
        "-c", "user.name=t", "tag", "-a", "v" + version, "-m",
        "v%s: test; manifest sha256 %s" % (version, digest))
    return digest


class ManifestTests(unittest.TestCase):
    """2026-12-03 (Lead decision): the manifest half of charter 5.3 is enforced
    from the next tag, judged from the tag's own tree."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        git(self.repo, "init", "-q")

    def test_a_tag_whose_tree_carries_the_directory_passes(self):
        release_venue(self.repo)
        self.assertIsNone(repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_no_alpha_releases_without_directory_are_grandfathered(self):
        self.assertEqual(len(repocheck.PRE_MANIFEST_RELEASES), 0)
        self.assertIsNotNone(repocheck.manifest_problem("5.0.0-alpha.41", root=self.repo))

    def test_a_tag_without_the_directory_is_not_a_release(self):
        self.assertIn("tag does not carry releases/9.9.9/manifest.json",
                      repocheck.manifest_problem("9.9.9", root=self.repo))

    def test_a_beta_manifest_without_a_signature_is_refused(self):
        release_venue(self.repo, sign=False)
        self.assertIn("manifest.json.sig", repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_a_tag_message_that_names_no_digest_is_refused(self):
        release_venue(self.repo, message="the release title, as the hand-made tags had it")
        self.assertIn("tag message does not name manifest sha256",
                      repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_a_manifest_that_disagrees_with_its_checksum_list_is_refused(self):
        release_venue(self.repo, manifest_edit=lambda m: m.update(manifest_sha256="0" * 64))
        self.assertIn("does not name the digest of its SHA256SUMS",
                      repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_a_manifest_that_hashes_what_the_tag_does_not_carry_is_refused(self):
        def wrong(m):
            m["artifacts"][0]["sha256"] = "0" * 64
        release_venue(self.repo, manifest_edit=wrong)
        self.assertIn("does not carry CHANGELOG.md as the manifest hashes it",
                      repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_a_manifest_of_another_version_is_refused(self):
        release_venue(self.repo, manifest_edit=lambda m: m.update(version="5.0.0"))
        self.assertIn("names version '5.0.0'", repocheck.manifest_problem("5.1.0", root=self.repo))


class StrictDeployManifestTests(unittest.TestCase):
    """The tag gate recomputes deploy provenance; it does not trust builder words."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        git(self.repo, "init", "-q")

    def test_a_complete_strict_deploy_manifest_passes(self):
        strict_deploy_venue(self.repo)
        self.assertIsNone(repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_verified_needs_a_matching_record_and_flashable_needs_every_row(self):
        def missing_record(m):
            m["deploy_artifacts"][0].pop("verification")
        strict_deploy_venue(self.repo, manifest_edit=missing_record)
        self.assertIn("verification record", repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_unverified_or_missing_registered_row_fails_flashable(self):
        def unverify(m):
            m["deploy_artifacts"][0]["verified"] = False
            m["deploy_artifacts"][0].pop("verification")
        strict_deploy_venue(self.repo, manifest_edit=unverify)
        self.assertIn("is not verified", repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_deploy_sha_cannot_disagree_with_the_registry(self):
        def wrong(m):
            m["deploy_artifacts"][0]["sha256"] = "0" * 64
            m["deploy_artifacts"][0]["verification"]["sha256"] = "0" * 64
        strict_deploy_venue(self.repo, manifest_edit=wrong)
        self.assertIn("sha256 does not match VERSIONS.tsv",
                      repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_strict_registry_requires_controlled_yes_and_bytes(self):
        def remove_bytes(rows):
            rows[0].pop("bytes")
        strict_deploy_venue(self.repo, registry_edit=remove_bytes)
        self.assertIn("bytes is required for a strict release",
                      repocheck.manifest_problem("5.1.0", root=self.repo))

    def test_strict_registry_refuses_redistributable_no(self):
        def mark_no(rows):
            rows[0]["redistributable"] = "no"
        strict_deploy_venue(self.repo, registry_edit=mark_no)
        self.assertIn("redistributable=no", repocheck.manifest_problem("5.1.0", root=self.repo))


if __name__ == "__main__":
    unittest.main()
