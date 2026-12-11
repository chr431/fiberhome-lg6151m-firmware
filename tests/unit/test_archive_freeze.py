#!/usr/bin/env python3
"""Unit tests for tools/check/archive_freeze.py: every drift is refused."""
from __future__ import annotations

import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))


def load_module():
    spec = importlib.util.spec_from_file_location(
        "v5_archive_freeze", ROOT / "tools" / "check" / "archive_freeze.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ArchiveFreezeTests(unittest.TestCase):
    """The venue is a temporary tree holding an archive and its manifest."""

    def setUp(self) -> None:
        self.mod = load_module()
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / "docs" / "archive" / "adr").mkdir(parents=True)
        (self.root / "tools" / "check").mkdir(parents=True)
        self.write("docs/archive/adr/0001-old.md", "# Old\n\nA record.\n")
        self.write("docs/archive/reference/note.md", "# Note\n\nBody.\n")

    def write(self, name: str, body: str, newline: str = "\n") -> None:
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(body.replace("\n", newline).encode("utf-8"))

    def run_tool(self, *args: str) -> tuple[str, int]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = self.mod.main([*args, "--root", str(self.root)])
        return out.getvalue(), rc

    def test_the_tree_and_its_manifest_agree(self):
        """Green path: the pins match, the README is exempt, CRLF is not a change."""
        printed, rc = self.run_tool("--update")
        self.assertEqual(rc, 0, printed)
        printed, rc = self.run_tool()
        self.assertEqual(rc, 0, printed)
        self.assertIn("2 files pinned", printed)

        # The README states the directory's semantics, so it is exempt by name.
        self.write("docs/archive/README.md", "# Archive\n\nWhat belongs here.\n")
        printed, rc = self.run_tool()
        self.assertEqual(rc, 0, printed)
        self.write("docs/archive/README.md", "# Archive\n\nWhat belongs here, revised.\n")
        printed, rc = self.run_tool()
        self.assertEqual(rc, 0, printed)

        # A Windows checkout is not a content change: the hash reads CRLF as LF.
        self.write("docs/archive/adr/0001-old.md", "# Old\n\nA record.\n", newline="\r\n")
        printed, rc = self.run_tool()
        self.assertEqual(rc, 0, printed)

    def test_a_modified_file_is_refused_and_update_records_it(self):
        """The refusal says which file, and --update's diff is the record."""
        self.run_tool("--update")
        self.write("docs/archive/reference/note.md", "# Note\n\nChanged.\n")
        printed, rc = self.run_tool()
        self.assertEqual(rc, 1, printed)
        self.assertIn("docs/archive/reference/note.md: content changed", printed)
        printed, rc = self.run_tool("--update")
        self.assertEqual(rc, 0, printed)
        self.assertIn("-", printed)
        self.assertIn("+", printed)
        self.assertIn("docs/archive/reference/note.md", printed)
        self.assertEqual(self.run_tool()[1], 0)

    def test_added_and_removed_files_are_refused(self):
        """Both directions: a new record, and a row whose file is gone."""
        self.run_tool("--update")
        self.write("docs/archive/adr/0002-new.md", "# New\n\nA new record.\n")
        printed, rc = self.run_tool()
        self.assertEqual(rc, 1, printed)
        self.assertIn("docs/archive/adr/0002-new.md: in the tree but not in", printed)

        (self.root / "docs/archive/adr/0002-new.md").unlink()
        (self.root / "docs/archive/adr/0001-old.md").unlink()
        printed, rc = self.run_tool()
        self.assertEqual(rc, 1, printed)
        self.assertIn("docs/archive/adr/0001-old.md: in", printed)
        self.assertIn("but not in the tree", printed)

    def test_a_manifest_with_no_tree_behind_it_is_refused(self):
        """A missing manifest, a row outside the archive, a row with no file."""
        printed, rc = self.run_tool()
        self.assertEqual(rc, 1, printed)
        self.assertIn("missing - run python3 tools/check/archive_freeze.py --update", printed)

        self.run_tool("--update")
        with (self.root / "tools/check/archive_freeze.tsv").open("a", encoding="utf-8") as fh:
            fh.write("0" * 64 + "\t" + "docs/reference/not-archived.md\n")
        printed, rc = self.run_tool()
        self.assertEqual(rc, 1, printed)
        self.assertIn("outside docs/archive/", printed)

        self.run_tool("--update")
        (self.root / "docs/archive/adr/0001-old.md").unlink()
        printed, rc = self.run_tool()
        self.assertEqual(rc, 1, printed)
        self.assertIn("docs/archive/adr/0001-old.md", printed)

    def test_the_manifest_lives_outside_the_archive_and_pins_not_the_readme(self):
        """The design the refusal path depends on: no self-hash, one exemption."""
        self.assertFalse(self.mod.MANIFEST.startswith(self.mod.ARCHIVE + "/"))
        self.assertEqual(list(self.mod.EXEMPT), ["docs/archive/README.md"])
        self.write("docs/archive/README.md", "# Archive\n\nWhat belongs here.\n")
        self.run_tool("--update")
        text = (self.root / "tools/check/archive_freeze.tsv").read_text(encoding="utf-8")
        data = [line for line in text.splitlines() if line and not line.startswith("#")]
        self.assertEqual(data[0], "sha256\tpath")
        self.assertEqual([line.split("\t")[1] for line in data[1:]],
                         ["docs/archive/adr/0001-old.md", "docs/archive/reference/note.md"])


if __name__ == "__main__":
    unittest.main()
