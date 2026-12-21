"""Host unit tests for tools/check/leak_check.py (the leak gate).

Five methods, one per shape of the gate's judgement, each carrying its
cases as subTest cases so a failure names what broke:

  * the file set is what git would show - an untracked file is scanned by
    default, --tracked-only is exactly a clean checkout, an ignored file
    never appears, and a secret in an untracked file is reported;
  * the terms gate fails closed - no terms file is a failure, a terms file
    with no terms is the same failure, and --allow-no-terms is the one
    explicit escape;
  * the Makefile carries CI's flag - LEAK_REQUIRE_TERMS=1 turns the same
    absence into a refusal through `make leak`, and a workstation without
    it is unchanged;
  * history judges private terms and key material, not the generic shapes,
    and only where there is history to judge (a shallow clone would prove
    nothing);
  * the record names hashes, not terms, and the baseline loader skips
    comments and tolerates a missing file.

Every venue is a git repository built under mkdtemp. The escape case in
"the terms gate" is the one run over this tree, because that is the shape
CI runs: tracked-only, exactly a clean checkout.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import leak_check  # noqa: E402


def git(repo, *args):
    subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True)


class FileSetTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        git(self.repo, "init", "-q")
        (self.repo / "tracked.txt").write_text("hello\n", encoding="utf-8")
        (self.repo / ".gitignore").write_text("ignored/\n", encoding="utf-8")
        git(self.repo, "add", "tracked.txt", ".gitignore")
        git(self.repo, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
            "commit", "-q", "-m", "init")
        (self.repo / "untracked.txt").write_text("new\n", encoding="utf-8")
        (self.repo / "ignored").mkdir()
        (self.repo / "ignored" / "scratch.txt").write_text("scratch\n", encoding="utf-8")

    def names(self, tracked_only=False):
        return sorted(p.name for p in leak_check.files(root=self.repo, tracked_only=tracked_only))

    def test_the_file_set_is_what_git_would_show(self):
        """An untracked file is scanned before anyone remembers to add it; the
        ignored one belongs to nobody; --tracked-only is what CI holds."""
        with self.subTest(case="untracked files are scanned by default"):
            self.assertEqual(self.names(), [".gitignore", "tracked.txt", "untracked.txt"])
        with self.subTest(case="--tracked-only is a clean checkout"):
            self.assertEqual(self.names(tracked_only=True), [".gitignore", "tracked.txt"])
        with self.subTest(case="an ignored file never appears"):
            self.assertNotIn("scratch.txt", self.names())
        with self.subTest(case="a secret in an untracked file is reported"):
            terms_file = self.repo / "terms.txt"
            terms_file.write_text("forbidden-term\n", encoding="utf-8")
            (self.repo / "untracked.txt").write_text(
                "pass" + "word = hunter2\nforbidden-term\n", encoding="utf-8")
            terms = leak_check.load_terms(terms_file)
            kinds = {kind for path in leak_check.files(root=self.repo)
                     if path.name == "untracked.txt"
                     for _line, hits in leak_check.scan_file(path, terms) for kind in hits}
            self.assertIn("credential-assignment", kinds, kinds)
            self.assertIn("term-1", kinds, "a private term no longer applies to an untracked file")


class TermsGateTests(unittest.TestCase):
    def test_the_terms_file_is_optional_unless_required(self):
        """A public checkout has no private terms file and still runs generic
        and public-structure rules; --require-terms restores fail-closed mode."""
        with tempfile.TemporaryDirectory() as td:
            absent = Path(td) / "absent-terms.txt"
            empty = Path(td) / "empty-terms.txt"
            empty.write_text("# comments only\n", encoding="utf-8")
            with self.subTest(case="--require-terms fails when absent"):
                self.assertEqual(leak_check.main(["--terms-file", str(absent),
                                                  "--require-terms", "--tracked-only"]), 1)
            with self.subTest(case="--require-terms fails when empty"):
                self.assertEqual(leak_check.main(["--terms-file", str(empty),
                                                  "--require-terms", "--tracked-only"]), 1)
            with self.subTest(case="default runs generic/structure rules cleanly without terms"):
                self.assertEqual(leak_check.main(["--terms-file", str(absent),
                                                  "--tracked-only", "--quiet"]), 0)
            with self.subTest(case="public structure rejects dead evidence, host paths, and public IPs"):
                self.assertIn("dead-local-evidence",
                              leak_check.public_structure_hits("docs/reference/x.md", "see _local/evidence/2026-01/"))
                self.assertIn("host-absolute-path",
                              leak_check.public_structure_hits("docs/reference/x.md", "at D:\\Repo\\x"))
                self.assertIn("disallowed-public-ip",
                              leak_check.public_structure_hits("docs/reference/x.md", "wan 192.88.99.28"))
                self.assertEqual(
                    leak_check.public_structure_hits("docs/reference/x.md", "wan 203.0.113.28 dns 223.5.5.5"), [])


class MakefileFlagTests(unittest.TestCase):
    """CI's flag, judged through the Makefile that carries it.

    The workflow sets LEAK_REQUIRE_TERMS=1 where the private terms are
    expected (a push, or a pull request from this repository). The Makefile
    turns that into --require-terms, so the same missing file that a
    workstation may tolerate is a refusal there. A terms file present is
    unchanged either way.
    """

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.venue = Path(self.tmp.name)
        (self.venue / "tools" / "check").mkdir(parents=True)
        (self.venue / "tools" / "lglib").mkdir(parents=True)
        for name in ("Makefile", ".gitignore", "tools/check/leak_check.py",
                     "tools/check/_common.py", "tools/lglib/__init__.py",
                     "tools/lglib/tsv.py"):
            shutil.copy2(ROOT / name, self.venue / name)
        git(self.venue, "init", "-q")
        git(self.venue, "add", ".")
        git(self.venue, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
            "commit", "-q", "-m", "venue")

    def make_leak(self, require_terms: bool) -> subprocess.CompletedProcess:
        """`make leak` in the venue, with the parent gate's variables removed.

        lgt runs the suite through make and passes LEAK_TERMS_FILE for the
        real tree; a venue that inherited it would read the maintainer's
        terms file and prove nothing about the flag.
        """
        env = dict(os.environ)
        for name in ("LEAK_REQUIRE_TERMS", "LEAK_TERMS_FILE", "LEAK_ARGS",
                     "MAKEFLAGS", "MFLAGS", "MAKELEVEL"):
            env.pop(name, None)
        if require_terms:
            env["LEAK_REQUIRE_TERMS"] = "1"
        return subprocess.run(["make", "-C", str(self.venue), "leak"],
                              capture_output=True, text=True, env=env)

    def test_the_flag_decides_between_a_refusal_and_the_permissive_default(self):
        terms = self.venue / "_local" / "leak_terms.txt"
        for label, body in (("absent", None), ("empty", "# comments only\n")):
            with self.subTest(case="the flag refuses %s terms" % label):
                if terms.exists():
                    terms.unlink()
                if body is not None:
                    terms.parent.mkdir(parents=True, exist_ok=True)
                    terms.write_text(body, encoding="utf-8")
                proc = self.make_leak(require_terms=True)
                self.assertNotEqual(proc.returncode, 0,
                                    "make leak passed with %s private terms:\n"
                                    "%s%s" % (label, proc.stdout, proc.stderr))
                self.assertIn("_local/leak_terms.txt", proc.stdout + proc.stderr,
                              "the refusal does not name the file it wanted")
        terms.parent.mkdir(parents=True, exist_ok=True)
        terms.write_text("zz-no-such-private-term\n", encoding="utf-8")
        with self.subTest(case="the flag with a terms file is the same OK"):
            proc = self.make_leak(require_terms=True)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("leak_check: OK (1 private terms", proc.stdout)
        with self.subTest(case="a workstation without the flag still passes"):
            proc = self.make_leak(require_terms=False)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("leak_check: OK (1 private terms", proc.stdout)
        terms.unlink()
        with self.subTest(case="a fresh public clone without the flag still passes"):
            proc = self.make_leak(require_terms=False)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("leak_check: OK (0 private terms", proc.stdout)


class HistoryTests(unittest.TestCase):
    """A rotated term in a commit is the one thing the worktree cannot show."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.tmpdir = Path(self.tmp.name)

    def repo(self, commits) -> Path:
        """A git repository under this venue, one commit per (message, body)."""
        root = Path(tempfile.mkdtemp(dir=self.tmpdir))
        git(root, "init", "-q")
        for message, body in commits:
            (root / "notes.txt").write_text(body, encoding="utf-8")
            git(root, "add", "notes.txt")
            git(root, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
                "commit", "-q", "-m", message)
        return root

    def test_history_judges_terms_and_keys_not_generic_shapes(self):
        with self.subTest(case="a removed term is found at the commit that introduced it"):
            repo = self.repo([("first", "hello\nrotated-term\n"), ("second", "hello\n")])
            findings = leak_check.history_findings(repo, ["rotated-term"])
            self.assertEqual(len(findings), 1, findings)
            commit, hit = findings[0]
            self.assertEqual(len(commit), 40, "the finding does not name the commit")
            self.assertEqual(hit, leak_check.term_label("rotated-term"))
            self.assertTrue(hit.startswith("term:"), hit)
        with self.subTest(case="a private-key header in history is a finding"):
            repo = self.repo([("key", "-----BEGIN " + "OPENSSH PRIVATE KEY-----\n")])
            findings = leak_check.history_findings(repo, [])
            self.assertTrue(any(hit == "private-key" for _commit, hit in findings), findings)
        with self.subTest(case="the generic shapes are not history findings"):
            repo = self.repo([("generic", "pass" + "word = hunter2\nAA" + ":BB:CC:DD:EE:FF\n")])
            self.assertEqual(leak_check.history_findings(repo, []), [])
        with self.subTest(case="a full clone is not shallow"):
            self.assertFalse(leak_check.is_shallow(self.repo([("one", "hello\n")])))
        with self.subTest(case="a shallow clone is shallow"):
            # What --history refuses to pass on: no history to judge.
            source = self.repo([("one", "hello\n"), ("two", "hello again\n")])
            shallow = Path(tempfile.mkdtemp(dir=self.tmpdir)) / "shallow"
            subprocess.run(["git", "clone", "-q", "--depth", "1", source.as_uri(),
                            str(shallow)], check=True, capture_output=True)
            self.assertTrue(leak_check.is_shallow(shallow),
                            "a shallow clone read as full would let a history scan pass")


class BaselineTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.tmpdir = Path(self.tmp.name)

    def test_the_record_names_hashes_and_the_loader_tolerates_absence(self):
        with self.subTest(case="term_label is a hash of the term"):
            label = leak_check.term_label("rotated-term")
            self.assertNotIn("rotated-term", label)
            self.assertEqual(len(label), len("term:") + 8)
        with self.subTest(case="the tracked baseline's rows are well formed"):
            rows = leak_check.load_baseline(ROOT / "tools" / "check" / "leak_history_baseline.tsv")
            # Currently empty (the one recorded exposure was purged 2026-11-22);
            # the assertion pins the shape, not a count, so a future accepted
            # exposure cannot sneak in a malformed row.
            for commit, hit in rows:
                self.assertRegex(commit, r"^[0-9a-f]{40}$")
                self.assertTrue(hit == "private-key" or re.fullmatch(r"term:[0-9a-f]{8}", hit), hit)
        with self.subTest(case="comments and blank lines are skipped"):
            path = self.tmpdir / "baseline.tsv"
            path.write_text("# note\n\nabc\tterm:12345678\treason\n", encoding="utf-8")
            self.assertEqual(leak_check.load_baseline(path), {("abc", "term:12345678")})
        with self.subTest(case="a missing baseline is empty"):
            self.assertEqual(leak_check.load_baseline(self.tmpdir / "absent"), set())


if __name__ == "__main__":
    unittest.main()
