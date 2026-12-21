"""Host tests for tools/build/release.py - the charter's manifest and tag.

Charter 5.3: a release is a signed tag whose tree carries releases/<version>/
with a manifest, a checksum list and an SBOM that name one another, and a tag
message that names the manifest's digest. release.py is the tool that makes
both halves; the tests below also hold its strict builder contract: deploy rows
come only from VERSIONS.tsv, bytes are actually checked, and flashable cannot
be self-attested.

The venue is a throwaway git repository holding the three artifacts a release
is made of (VERSION, CHANGELOG.md, the release notes) and nothing of this
tree: a key minted for the test and destroyed with the directory, no network,
nothing left behind (test-discipline R7).
"""

import pytest

pytestmark = pytest.mark.gate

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
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import release  # noqa: E402

sys.path.insert(0, str(ROOT / "tools" / "check"))
import repocheck  # noqa: E402

VERSION = "5.1.0"
STRICT_SCHEMA = "v5.release.v3"
V6_SCHEMA = "lg6151m.release.v2"
DEFAULT_SBOM = '{"spdxVersion": "SPDX-2.3", "name": "venue"}\n'
VERSIONS_HEADER = ("path\tversion\tkind\ttarget\tsha256\tsource\tnotes\tbytes\tredistributable\n")
# Every git call in the venue carries its own identity and keeps the bytes it
# is given: the manifest's digests must be the blobs' digests.
GIT_ID = ("-c", "core.autocrlf=false", "-c", "user.email=t@example.invalid", "-c", "user.name=t")


def git(repo, *args):
    subprocess.run(["git", "-C", str(repo), *GIT_ID, *args], check=True, capture_output=True)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sha_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name)
        ext = tempfile.TemporaryDirectory()
        self.addCleanup(ext.cleanup)
        self.outside = Path(ext.name)
        git(self.repo, "init", "-q")
        # A signed tag carries a tagger: the venue names one, as a checkout
        # that signs must (git refuses tag -s without an identity).
        git(self.repo, "config", "user.email", "t@example.invalid")
        git(self.repo, "config", "user.name", "t")
        for path, text in (("VERSION", VERSION + "\n"),
                           ("CHANGELOG.md", "## [%s] - 2026-12-19\n" % VERSION),
                           ("docs/releases/v%s.md" % VERSION, "# Release %s\n" % VERSION),
                           ("VERSIONS.tsv", VERSIONS_HEADER)):
            target = self.repo / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text, encoding="utf-8", newline="\n")
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "the cut")

    def cut(self, *argv, sbom=DEFAULT_SBOM, sign=False, key=None, signers=None, add_sbom=True):
        """Run release.py's main against the venue; returns its exit code."""
        argv = list(argv)
        extra = []
        if sign:
            if key is None or signers is None:
                raise AssertionError("sign=True needs a key and a signers file")
            extra += ["--signing-key", str(key), "--allowed-signers", str(signers)]
        else:
            extra.append("--no-sign")
        if add_sbom and "--sbom" not in argv:
            argv.append("--sbom")
        err = io.StringIO()
        self.last_err = err
        with mock.patch.object(release, "ROOT", self.repo), \
                mock.patch.object(sys, "argv", ["release.py", *argv, *extra]), \
                contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(err):
            if sbom is None:
                return release.main()
            def fake_sbom(cmd, cwd=None):
                target = Path(cmd[cmd.index("--out") + 1])
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(sbom, encoding="utf-8")
            with mock.patch.object(release.subprocess, "check_call", fake_sbom):
                return release.main()

    def signed_cut(self, *argv, sbom=DEFAULT_SBOM):
        """A cut with a venue release key and the tracked signers file."""
        keygen = shutil.which("ssh-keygen")
        if not keygen:
            self.skipTest("ssh-keygen not installed")
        keydir = tempfile.TemporaryDirectory()
        self.addCleanup(keydir.cleanup)
        key = Path(keydir.name) / "venue-key"
        subprocess.run([keygen, "-q", "-t", "ed25519", "-N", "", "-f", str(key)],
                       check=True, capture_output=True)
        pub = key.with_suffix(".pub").read_text(encoding="utf-8").strip()
        signers = self.repo / "docs/reference/release_allowed_signers"
        signers.parent.mkdir(parents=True, exist_ok=True)
        signers.write_text("release@v5 " + pub + "\n", encoding="utf-8")
        git(self.repo, "add", "docs/reference/release_allowed_signers")
        git(self.repo, "commit", "-q", "-m", "release signers")
        self.release_key = key.with_suffix(".pub")
        return self.cut(*argv, sbom=sbom, sign=True, key=self.release_key, signers=signers)

    def registry_entry(self, kind, filename, data, *, version=VERSION,
                       redistributable="yes", bytes_value=None):
        path = self.outside / filename
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return {
            "path": "out/release-%s/%s" % (version, filename),
            "version": version,
            "kind": kind,
            "target": "test-target",
            "sha256": sha_bytes(data),
            "source": "test-source",
            "notes": "registered fixture",
            "bytes": str(len(data) if bytes_value is None else bytes_value),
            "redistributable": redistributable,
            "_file": path,
        }

    def write_registry(self, entries, *, header=VERSIONS_HEADER):
        lines = [header]
        for entry in entries:
            lines.append("\t".join(str(entry.get(col, "")) for col in
                                   ("path", "version", "kind", "target", "sha256",
                                    "source", "notes", "bytes", "redistributable")) + "\n")
        (self.repo / "VERSIONS.tsv").write_text("".join(lines), encoding="utf-8", newline="\n")
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "register deploy artifacts")

    def all_deploy_entries(self, version=VERSION):
        return [self.registry_entry("boot", "boot.img", b"BOOT", version=version),
                self.registry_entry("rootfs", "rootfs.squashfs", b"abc", version=version),
                self.registry_entry("bundle", "update-%s.v5u" % version, b"V5U", version=version)]

    def test_the_directory_is_written_and_names_the_artifacts(self):
        self.write_registry(self.all_deploy_entries())
        self.assertEqual(self.cut("--version", VERSION, "--kind", "test", "--notes", "n"), 0)
        folder = self.repo / "releases" / VERSION
        manifest = json.loads((folder / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], STRICT_SCHEMA)
        self.assertEqual(manifest["version"], VERSION)
        self.assertEqual(manifest["tag"], "v" + VERSION)
        self.assertFalse(manifest["flashable"])
        self.assertEqual({row["kind"] for row in manifest["deploy_artifacts"]},
                         {"boot", "rootfs", "bundle"})
        self.assertTrue(all(row["verified"] is False for row in manifest["deploy_artifacts"]))
        self.assertEqual([a["path"] for a in manifest["artifacts"]],
                         ["VERSION", "CHANGELOG.md", "docs/releases/v%s.md" % VERSION,
                          "releases/%s/sbom.spdx.json" % VERSION])
        for artifact in manifest["artifacts"]:
            self.assertEqual(artifact["sha256"], sha256(self.repo / artifact["path"]))
        sums = "".join("%s  %s\n" % (a["sha256"], a["path"]) for a in manifest["artifacts"])
        self.assertEqual((folder / "SHA256SUMS").read_text(encoding="utf-8"), sums)
        self.assertEqual(manifest["manifest_sha256"], sha256(folder / "SHA256SUMS"))
        self.assertEqual(manifest["sbom_sha256"], sha256(folder / "sbom.spdx.json"))

    def test_the_version_must_be_the_tree_s(self):
        (self.repo / "VERSION").write_text("5.0.0\n", encoding="utf-8")
        git(self.repo, "commit", "-q", "-am", "another version")
        self.assertEqual(self.cut("--version", VERSION), 2)
        self.assertFalse((self.repo / "releases" / VERSION).exists())

    def test_a_dirty_tree_is_refused(self):
        (self.repo / "VERSION").write_text("5.1.0\n ", encoding="utf-8")
        self.assertEqual(self.cut("--version", VERSION), 2)
        self.assertFalse((self.repo / "releases" / VERSION).exists())

    def test_a_missing_artifact_is_refused(self):
        (self.repo / "docs" / "releases" / ("v%s.md" % VERSION)).unlink()
        git(self.repo, "commit", "-q", "-am", "no notes")
        self.assertEqual(self.cut("--version", VERSION), 2)

    def test_strict_manifest_requires_sbom(self):
        self.assertEqual(self.cut("--version", VERSION, add_sbom=False, sbom=None), 2)
        self.assertFalse((self.repo / "releases" / VERSION).exists())

    def test_strict_manifest_requires_a_registered_deploy_row(self):
        self.assertEqual(self.cut("--version", VERSION), 2)
        self.assertIn("at least one deploy artifact", self.last_err.getvalue())
        self.assertFalse((self.repo / "releases" / VERSION).exists())

    def test_tag_only_needs_a_committed_manifest_and_names_its_digest(self):
        self.write_registry(self.all_deploy_entries())
        self.assertEqual(self.cut("--version", VERSION, "--kind", "test"), 0)
        # Written but not committed: the tree is dirty, and a tag would point
        # at a commit that does not carry the directory.
        self.assertEqual(self.cut("--version", VERSION, "--kind", "test", "--tag-only"), 2)
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "the manifest")
        signed = []
        with mock.patch.object(release, "sign_tag", lambda *a: signed.append(a)):
            self.assertEqual(self.cut("--version", VERSION, "--kind", "test", "--tag-only"), 0)
        digest = sha256(self.repo / "releases" / VERSION / "SHA256SUMS")
        self.assertEqual(signed, [("v" + VERSION, "test", digest,
                                   str(self.repo / "_local/keys/release_ed25519.pub"))])

    def test_a_signed_tag_passes_both_halves_of_the_gate(self):
        self.write_registry(self.all_deploy_entries())
        self.assertEqual(self.signed_cut("--version", VERSION, "--kind", "test"), 0)
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "the manifest")
        digest = sha256(self.repo / "releases" / VERSION / "SHA256SUMS")
        with mock.patch.object(release, "ROOT", self.repo), \
                contextlib.redirect_stdout(io.StringIO()):
            release.sign_tag("v" + VERSION, "test", digest, str(self.release_key))
        self.assertEqual(repocheck.tag_state(VERSION, root=self.repo), (True, True, True))
        self.assertIsNone(repocheck.tag_problem(VERSION, root=self.repo))
        self.assertIsNone(repocheck.manifest_problem(VERSION, root=self.repo))

    def test_unregistered_images_are_refused_and_not_appended(self):
        stray = self.outside / "unregistered-boot.img"
        stray.write_bytes(b"stray")
        for flag in ("--boot", "--device-image"):
            self.assertEqual(self.cut("--version", VERSION, flag, str(stray)), 2)
            self.assertFalse((self.repo / "releases" / VERSION).exists())
        self.assertEqual((self.repo / "VERSIONS.tsv").read_text(encoding="utf-8"),
                         VERSIONS_HEADER)

    def test_registered_image_must_match_kind_version_sha_and_bytes(self):
        entry = self.registry_entry("boot", "boot.img", b"BOOT")
        self.write_registry([entry])
        self.assertEqual(self.cut("--version", VERSION, "--boot", str(entry["_file"]),
                                  "--flashable"), 2)
        self.assertFalse((self.repo / "releases" / VERSION).exists())

        wrong_kind = dict(entry, kind="rootfs")
        self.write_registry([wrong_kind])
        self.assertEqual(self.cut("--version", VERSION, "--boot", str(entry["_file"])), 2)

        wrong_bytes = dict(entry, bytes=str(len(b"BOOT") + 1))
        self.write_registry([wrong_bytes])
        self.assertEqual(self.cut("--version", VERSION, "--boot", str(entry["_file"])), 2)

        wrong_sha = dict(entry, sha256="0" * 64)
        self.write_registry([wrong_sha])
        self.assertEqual(self.cut("--version", VERSION, "--boot", str(entry["_file"])), 2)

        wrong_version = dict(entry, version="5.0.0")
        self.write_registry([wrong_version])
        self.assertEqual(self.cut("--version", VERSION, "--boot", str(entry["_file"])), 2)

        duplicate = dict(entry, path="other/boot.img")
        self.write_registry([entry, duplicate])
        self.assertEqual(self.cut("--version", VERSION, "--boot", str(entry["_file"])), 2)

    def test_redistributable_no_and_unknown_are_refused(self):
        for value in ("no", "unknown"):
            entry = self.registry_entry("rootfs", "rootfs.squashfs", b"abc",
                                        redistributable=value)
            self.write_registry([entry])
            self.assertEqual(self.cut("--version", VERSION, "--rootfs", str(entry["_file"]),
                                      "--flashable"), 2)
            self.assertFalse((self.repo / "releases" / VERSION).exists())

    def test_controlled_source_vetoes_redistributable_yes(self):
        entry = self.registry_entry("rootfs", "rootfs.squashfs", b"abc")
        self.write_registry([entry])
        (self.repo / "firmware.lock").write_text(
            "name\tpath\tbytes\tsha256\torigin\tredistributable\tnotes\n"
            "blob\t/dev/x\t%d\t%s\tstock\tno\tvendor\n" % (len(b"abc"), entry["sha256"]),
            encoding="utf-8", newline="\n")
        git(self.repo, "add", "firmware.lock")
        git(self.repo, "commit", "-q", "-m", "controlled no row")
        self.assertEqual(self.cut("--version", VERSION, "--rootfs", str(entry["_file"])), 2)
        self.assertFalse((self.repo / "releases" / VERSION).exists())

    def test_strict_registry_bytes_are_required(self):
        entry = self.registry_entry("rootfs", "rootfs.squashfs", b"abc")
        entry["bytes"] = ""
        self.write_registry([entry])
        self.assertEqual(self.cut("--version", VERSION, "--rootfs", str(entry["_file"])), 2)
        self.assertIn("bytes is required", self.last_err.getvalue())
        self.assertFalse((self.repo / "releases" / VERSION).exists())

    def test_only_checked_rows_are_verified_and_others_stay_false(self):
        entries = self.all_deploy_entries()
        self.write_registry(entries)
        rootfs = next(e for e in entries if e["kind"] == "rootfs")
        self.assertEqual(self.cut("--version", VERSION, "--rootfs", str(rootfs["_file"])), 0)
        manifest = json.loads((self.repo / "releases" / VERSION / "manifest.json")
                              .read_text(encoding="utf-8"))
        self.assertFalse(manifest["flashable"])
        by_kind = {row["kind"]: row for row in manifest["deploy_artifacts"]}
        self.assertEqual(set(by_kind), {"boot", "rootfs", "bundle"})
        self.assertTrue(by_kind["rootfs"]["verified"])
        self.assertIn("verification", by_kind["rootfs"])
        for kind in ("boot", "bundle"):
            self.assertFalse(by_kind[kind]["verified"])
            self.assertNotIn("verification", by_kind[kind])

    def test_flashable_requires_complete_and_every_row_verified(self):
        rootfs_only = self.registry_entry("rootfs", "rootfs.squashfs", b"abc")
        self.write_registry([rootfs_only])
        self.assertEqual(self.cut("--version", VERSION, "--rootfs", str(rootfs_only["_file"]),
                                  "--flashable"), 2)
        self.assertFalse((self.repo / "releases" / VERSION).exists())

        entries = self.all_deploy_entries()
        self.write_registry(entries)
        rootfs = next(e for e in entries if e["kind"] == "rootfs")
        self.assertEqual(self.cut("--version", VERSION, "--rootfs", str(rootfs["_file"]),
                                  "--flashable"), 2)
        self.assertFalse((self.repo / "releases" / VERSION).exists())

    def test_complete_flashable_release_has_verified_evidence(self):
        entries = self.all_deploy_entries()
        self.write_registry(entries)
        boot, rootfs, bundle = (next(e for e in entries if e["kind"] == kind)
                                for kind in ("boot", "rootfs", "bundle"))
        self.assertEqual(self.cut("--version", VERSION, "--flashable",
                                  "--boot", str(boot["_file"]),
                                  "--rootfs", str(rootfs["_file"]),
                                  "--bundle", str(bundle["_file"])), 0)
        manifest = json.loads((self.repo / "releases" / VERSION / "manifest.json")
                              .read_text(encoding="utf-8"))
        self.assertTrue(manifest["flashable"])
        self.assertEqual({row["kind"] for row in manifest["deploy_artifacts"]},
                         {"boot", "rootfs", "bundle"})
        for row in manifest["deploy_artifacts"]:
            self.assertTrue(row["verified"])
            self.assertEqual(row["redistributable"], "yes")
            self.assertEqual(row["verification"]["method"],
                             "sha256-bytes-against-registry-v1")
            self.assertEqual(row["verification"]["result"], "match")
            self.assertEqual(row["verification"]["sha256"], row["sha256"])
            self.assertEqual(row["verification"]["observed_bytes"], row["bytes"])

    def test_v6_release_cut_with_sysupgrade_and_audit(self):
        v6_ver = "6.0.0-alpha.1"
        (self.repo / "VERSION").write_text(v6_ver + "\n", encoding="utf-8")
        (self.repo / "CHANGELOG.md").write_text(f"## [{v6_ver}] - 2026-12-12\n", encoding="utf-8")
        (self.repo / "docs" / "releases" / f"v{v6_ver}.md").write_text(
            f"# Release {v6_ver}\n", encoding="utf-8")
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "v6 bump")
        ext = self.outside
        audit = ext / "v6-image-audit.json"
        audit.write_text(json.dumps({
            "schema": "v6.image.audit.v1",
            "sections": {
                "kernel-config": {"digest": "abc123"},
                "list": {"kernel": {"release": "6.18.44", "dtb_sha256": "def456"}},
            },
        }) + "\n", encoding="utf-8")
        entries = [
            self.registry_entry("boot", "boot-v6.img", b"boot6", version=v6_ver),
            self.registry_entry("rootfs", "rootfs-v6.squashfs", b"squash6", version=v6_ver),
            self.registry_entry("sysupgrade", "lg6151m-v6-sysupgrade.tar", b"tarbytes",
                                version=v6_ver),
        ]
        self.write_registry(entries)
        (self.repo / "openwrt").mkdir(exist_ok=True)
        (self.repo / "openwrt" / "feeds.lock").write_text(
            "packages\thttps://example.invalid\t" + "a" * 40 + "\n", encoding="utf-8")
        (self.repo / "sources.lock").write_text(
            "name\turl\tref\tsha256\tlicense\tnotes\n"
            "openwrt-upstream\thttps://example.invalid\t" + "b" * 40 + "\t-\tGPL-2.0\tpin\n",
            encoding="utf-8")
        k = ext / "lg6151m_release_ed25519"
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(k)],
                       check=True, capture_output=True)
        pub = k.with_suffix(".pub").read_text(encoding="utf-8").strip()
        signers = self.repo / "docs" / "reference" / "release_allowed_signers"
        signers.parent.mkdir(parents=True, exist_ok=True)
        signers.write_text(f"release@lg6151m,t@example.invalid {pub}\n", encoding="utf-8")
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "v6 signers")
        boot, rootfs, sysup = entries
        rc = self.cut("--version", v6_ver, "--flashable",
                      "--boot", str(boot["_file"]),
                      "--rootfs", str(rootfs["_file"]),
                      "--sysupgrade", str(sysup["_file"]),
                      "--audit", str(audit),
                      sign=True, key=k.with_suffix(".pub"), signers=signers)
        self.assertEqual(rc, 0)
        manifest = json.loads((self.repo / "releases" / v6_ver / "manifest.json")
                              .read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], V6_SCHEMA)
        self.assertEqual(manifest["release_key"]["principal"], "release@lg6151m")
        self.assertIn("image_audit_sha256", manifest)
        self.assertIn("openwrt/feeds.lock", manifest["locks"])
        self.assertEqual(manifest["v6_identity"]["base_tree_pin"], "b" * 40)
        self.assertEqual(manifest["v6_identity"]["kernel_release"], "6.18.44")
        self.assertEqual(manifest["v6_identity"]["kernel_config_sha256"], "abc123")
        self.assertEqual({d["kind"] for d in manifest["deploy_artifacts"]},
                         {"boot", "rootfs", "sysupgrade"})
        self.assertTrue(manifest["flashable"])

    def test_device_image_still_checks_the_registered_basename(self):
        entry = self.registry_entry("rootfs", "rootfs.squashfs", b"abc")
        self.write_registry([entry])
        self.assertEqual(self.cut("--version", VERSION, "--device-image",
                                  str(entry["_file"])), 0)
        manifest = json.loads((self.repo / "releases" / VERSION / "manifest.json")
                              .read_text(encoding="utf-8"))
        self.assertFalse(manifest["flashable"])
        self.assertEqual(len(manifest["deploy_artifacts"]), 1)
        self.assertTrue(manifest["deploy_artifacts"][0]["verified"])


if __name__ == "__main__":
    unittest.main()
