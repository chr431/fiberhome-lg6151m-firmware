"""Host tests for tools/build/release.py - the charter's manifest and tag.

Charter 5.3: a release is a signed tag whose tree carries releases/<version>/
with a manifest, a checksum list and an SBOM that name one another, and a tag
message that names the manifest's digest. release.py is the tool that makes
both halves; between alpha.15 and alpha.41 it was left and the tags were made
by hand, so the path is proved here end to end.

The venue is a throwaway git repository holding the three artifacts a release
is made of (VERSION, CHANGELOG.md, the release notes) and nothing of this
tree: a key minted for the test and destroyed with the directory, no network,
nothing left behind (test-discipline R7).
"""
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
import v5check  # noqa: E402

VERSION = "5.1.0"
# Every git call in the venue carries its own identity and keeps the bytes it
# is given: the manifest's digests must be the blobs' digests.
GIT_ID = ("-c", "core.autocrlf=false", "-c", "user.email=t@example.invalid", "-c", "user.name=t")


def git(repo, *args):
    subprocess.run(["git", "-C", str(repo), *GIT_ID, *args], check=True, capture_output=True)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name)
        git(self.repo, "init", "-q")
        # A signed tag carries a tagger: the venue names one, as a checkout
        # that signs must (git refuses `tag -s` without an identity).
        git(self.repo, "config", "user.email", "t@example.invalid")
        git(self.repo, "config", "user.name", "t")
        for path, text in (("VERSION", VERSION + "\n"),
                           ("CHANGELOG.md", "## [%s] - 2026-12-03\n" % VERSION),
                           ("docs/releases/v%s.md" % VERSION, "# Release %s\n" % VERSION),
                           ("VERSIONS.tsv", "path\tversion\tkind\ttarget\tsha256\tsource\tnotes\n")):
            target = self.repo / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text, encoding="utf-8", newline="\n")
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "the cut")

    def cut(self, *argv, sbom=None, sign=False, key=None, signers=None):
        """Run release.py's main against the venue; returns its exit code."""
        extra = []
        if sign:
            if key is None or signers is None:
                raise AssertionError("sign=True needs a key and a signers file")
            extra += ["--signing-key", str(key), "--allowed-signers", str(signers)]
        else:
            extra.append("--no-sign")
        with mock.patch.object(release, "ROOT", self.repo), \
                mock.patch.object(sys, "argv", ["release.py", *argv, *extra]), \
                contextlib.redirect_stdout(io.StringIO()):
            if sbom is None:
                return release.main()
            # The sbom stage runs the real script from ROOT/tools/build, which
            # the venue does not carry: this stands in for it and writes the
            # file it is asked to write.
            def fake_sbom(cmd, cwd=None):
                target = Path(cmd[cmd.index("--out") + 1])
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(sbom, encoding="utf-8")
            with mock.patch.object(release.subprocess, "check_call", fake_sbom):
                return release.main()

    def signed_cut(self, *argv, sbom=None):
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

    def test_the_directory_is_written_and_names_the_artifacts(self):
        self.assertEqual(self.cut("--version", VERSION, "--kind", "test", "--notes", "n"), 0)
        folder = self.repo / "releases" / VERSION
        manifest = json.loads((folder / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["version"], VERSION)
        self.assertEqual(manifest["tag"], "v" + VERSION)
        self.assertEqual([a["path"] for a in manifest["artifacts"]],
                         ["VERSION", "CHANGELOG.md", "docs/releases/v%s.md" % VERSION])
        for artifact in manifest["artifacts"]:
            self.assertEqual(artifact["sha256"], sha256(self.repo / artifact["path"]))
        sums = "".join("%s  %s\n" % (a["sha256"], a["path"]) for a in manifest["artifacts"])
        self.assertEqual((folder / "SHA256SUMS").read_text(encoding="utf-8"), sums)
        self.assertEqual(manifest["manifest_sha256"], sha256(folder / "SHA256SUMS"))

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

    def test_tag_only_needs_a_committed_manifest_and_names_its_digest(self):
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
        sbom = '{"spdxVersion": "SPDX-2.3", "name": "venue"}\n'
        self.assertEqual(self.signed_cut("--version", VERSION, "--kind", "test", "--sbom", sbom=sbom), 0)
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "the manifest")
        digest = sha256(self.repo / "releases" / VERSION / "SHA256SUMS")
        with mock.patch.object(release, "ROOT", self.repo), \
                contextlib.redirect_stdout(io.StringIO()):
            release.sign_tag("v" + VERSION, "test", digest, str(self.release_key))
        self.assertEqual(v5check.tag_state(VERSION, root=self.repo), (True, True, True))
        self.assertIsNone(v5check.tag_problem(VERSION, root=self.repo))
        self.assertIsNone(v5check.manifest_problem(VERSION, root=self.repo))


if __name__ == "__main__":
    unittest.main()
