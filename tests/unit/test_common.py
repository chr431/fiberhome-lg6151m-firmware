"""Host tests for tools/check/_common.py (the checkers' one definition set)."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import _common  # noqa: E402


def git(repo, *args):
    subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True)


class TrackedFilesTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        git(self.repo, "init", "-q")
        (self.repo / "tracked.txt").write_text("hello\n", encoding="utf-8")
        git(self.repo, "add", "tracked.txt")
        git(
            self.repo,
            "-c",
            "user.email=t@example.invalid",
            "-c",
            "user.name=t",
            "commit",
            "-q",
            "-m",
            "init",
        )
        (self.repo / "untracked.txt").write_text("new\n", encoding="utf-8")

    def test_only_tracked_paths_are_returned(self):
        self.assertEqual(_common.tracked_files(self.repo), ["tracked.txt"])

    def test_a_directory_without_git_is_not_an_error(self):
        with tempfile.TemporaryDirectory() as plain:
            self.assertEqual(_common.tracked_files(Path(plain)), [])

    def test_the_strict_variant_refuses_both_kinds_of_absence(self):
        """The gates ask strictly: a tree git cannot read and a repository that
        tracks nothing are different causes, both refused, and the message says
        which one happened."""
        with self.subTest(case="a tree git cannot read"):
            with tempfile.TemporaryDirectory() as plain:
                with self.assertRaises(_common.TrackedSetRefused) as ctx:
                    _common.tracked_files_or_refuse(Path(plain))
                self.assertIn("git cannot list the tracked files", str(ctx.exception))
        with self.subTest(case="a repository that tracks nothing"):
            with tempfile.TemporaryDirectory() as empty:
                git(Path(empty), "init", "-q")
                with self.assertRaises(_common.TrackedSetRefused) as ctx:
                    _common.tracked_files_or_refuse(Path(empty))
                self.assertIn("no tracked files", str(ctx.exception))
        with self.subTest(case="a repository with files is returned"):
            self.assertEqual(_common.tracked_files_or_refuse(self.repo), ["tracked.txt"])


class ReadTsvRowsTests(unittest.TestCase):
    def write(self, text):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        path = Path(tmp.name) / "table.tsv"
        path.write_text(text, encoding="utf-8")
        return path

    def test_comments_blanks_and_the_header_are_consumed(self):
        path = self.write("# note\n\nid\tstate\n1\tdone\n2\ttodo\n")
        rows = _common.read_tsv_rows(path, header=("id", "state"))
        self.assertEqual(rows, [["1", "done"], ["2", "todo"]])

    def test_a_wrong_header_is_an_error_not_an_empty_table(self):
        path = self.write("id\tstate\n1\tdone\n")
        with self.assertRaises(ValueError):
            _common.read_tsv_rows(path, header=("id", "state", "evidence", "note"))

    def test_no_header_mode_returns_every_data_row(self):
        path = self.write("# note\nplain\trow\n")
        self.assertEqual(_common.read_tsv_rows(path), [["plain", "row"]])

    def test_cells_are_stripped(self):
        path = self.write("a \t b \n")
        self.assertEqual(_common.read_tsv_rows(path), [["a", "b"]])


class LuaHeadersTests(unittest.TestCase):
    """Where Lua 5.4's headers are for the plugin host (ADR-0054): the tree's
    own build of the pin, else the directory pkg-config names, else nowhere.
    The venue brings its own pkg-config, so the system's is never asked."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def own_build(self):
        """The tree's build, as tools/build/lua_build.sh host leaves it."""
        host = self.root / "_local" / "build" / "lua" / "host"
        (host / "include").mkdir(parents=True)
        (host / "include" / "lua.h").write_text("#define LUA_VERSION_MINOR 4\n")
        (host / "liblua.a").write_bytes(b"")
        return (host / "include").resolve().as_posix()

    @staticmethod
    def pkg_config(cflags="", known=True):
        """A command that answers as pkg-config does for --cflags lua5.4."""
        body = "import sys\n" + ("sys.exit(1)\n" if not known else
                                  f"print({cflags!r})\n")
        return [sys.executable, "-c", body]

    def test_the_trees_own_build_comes_first(self):
        own = self.own_build()
        asked = self.pkg_config("-I/nowhere/lua54")
        self.assertEqual(_common.lua_headers(self.root, asked), [own])

    def test_a_build_without_its_headers_is_a_lua_that_names_no_directory(self):
        host = self.root / "_local" / "build" / "lua" / "host"
        host.mkdir(parents=True)
        (host / "liblua.a").write_bytes(b"")
        self.assertEqual(_common.lua_headers(self.root, self.pkg_config(known=False)), [])

    def test_the_system_lua_is_the_one_pkg_config_names(self):
        self.assertEqual(
            _common.lua_headers(self.root, self.pkg_config("-DLUA_COMPAT_5_3 -I/nowhere/lua54")),
            ["/nowhere/lua54"])

    def test_no_lua_is_nowhere(self):
        self.assertIsNone(_common.lua_headers(self.root, self.pkg_config(known=False)))
        self.assertIsNone(_common.lua_headers(self.root, [str(self.root / "no-such-pkg-config")]))


class BinarySuffixTests(unittest.TestCase):
    def test_the_gate_suffixes_are_one_set(self):
        self.assertTrue({".img", ".squashfs", ".ko", ".so"} <= _common.BIN_EXT)


if __name__ == "__main__":
    unittest.main()
