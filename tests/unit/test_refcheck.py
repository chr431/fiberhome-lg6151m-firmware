"""Host unit tests for tools/check/refcheck.py (paths named outside docs/).

Five methods, one per rule the gate exists for:

  * the gate is green on this tree - the join it guards, so a move that
    leaves a mention behind is red here before it is red in review;
  * a named path that is not in the tree is refused with file and line, and
    a Python string literal (a fixture's own value) is not judged while a
    comment and a docstring are;
  * releases/baseline/** and patches/** are the two explicit exceptions,
    each with its reason in the tool;
  * a tree git cannot list is refused (the guard _common shares with
    hygiene, keycheck and v5check);
  * Markdown judges link targets, not prose, and resolves a `../docs/` link
    from the file that wrote it.

Every venue is a git repository under mkdtemp; GIT_CEILING_DIRECTORIES stops
git at its parent so the result does not depend on the runner's checkout.
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def git(repo: Path, *args: str) -> None:
    subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True)


def run_gate(root: Path) -> subprocess.CompletedProcess:
    env = dict(os.environ)
    env["GIT_CEILING_DIRECTORIES"] = str(root.parent)
    return subprocess.run(
        [sys.executable, str(ROOT / "tools" / "check" / "refcheck.py"),
         "--root", str(root)],
        capture_output=True, text=True, env=env)


class RefCheckTests(unittest.TestCase):
    def repo(self, files: dict[str, str], tracked: bool = True) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        for rel, text in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        if tracked:
            git(root, "init", "-q")
            git(root, "add", ".")
            git(root, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
                "commit", "-q", "-m", "venue")
        return root

    def test_the_gate_is_green_on_this_tree(self):
        proc = run_gate(ROOT)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("refcheck: OK", proc.stdout)

    def test_a_named_path_that_is_not_in_the_tree_is_refused(self):
        with self.subTest(case="a comment names a missing page, with file and line"):
            root = self.repo({"src/app.py": "import os\n# see docs/reference/no-such-page.md\n"})
            proc = run_gate(root)
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn("src/app.py:2: docs/reference/no-such-page.md", proc.stdout)
        with self.subTest(case="a docstring is judged"):
            root = self.repo({"src/doc.py": '"""Owned by docs/reference/no-such-page.md."""\n'})
            proc = run_gate(root)
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn("src/doc.py:1:", proc.stdout)
        with self.subTest(case="a string literal is a value, not a reference"):
            root = self.repo({"tests/unit/test_x.py":
                              'FIXTURE = "docs/reference/no-such-page.md"\n'})
            proc = run_gate(root)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_the_two_published_exceptions_are_not_judged(self):
        root = self.repo({
            "docs/README.md": "# Index\n",
            "docs/reference/real.md": "# Real\n",
            "releases/baseline/2026.12/NOTICE": (
                "See [ADR](../docs/reference/no-such-page.md).\n"),
            "patches/kernel/0001-x.patch": (
                "docs/reference/no-such-page.md\n"),
        })
        proc = run_gate(root)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("refcheck: OK", proc.stdout)

    def test_a_tree_git_cannot_list_is_refused(self):
        root = self.repo({"board/README.md": "[x](docs/README.md)\n"}, tracked=False)
        proc = run_gate(root)
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("git cannot list the tracked files", proc.stdout)

    def test_markdown_judges_link_targets_not_prose(self):
        with self.subTest(case="prose is a mention; a link is a reference"):
            root = self.repo({"configs/README.md": (
                "The policy lives in `docs/reference/no-such-page.md`.\n"
                "See [the page](docs/reference/no-such-page.md).\n")})
            proc = run_gate(root)
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn("configs/README.md:2: docs/reference/no-such-page.md", proc.stdout)
            self.assertNotIn("configs/README.md:1:", proc.stdout)
        with self.subTest(case="a ../docs link resolves from the file that wrote it"):
            root = self.repo({
                "docs/reference/real.md": "# Real\n",
                "board/README.md": "[x](../docs/reference/real.md)\n",
            })
            proc = run_gate(root)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with self.subTest(case="a ../docs link to nothing is refused"):
            root = self.repo({"board/README.md": "[x](../docs/reference/gone.md)\n"})
            proc = run_gate(root)
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn("board/README.md:1: ../docs/reference/gone.md", proc.stdout)


if __name__ == "__main__":
    unittest.main()
