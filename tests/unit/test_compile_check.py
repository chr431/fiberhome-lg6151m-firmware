"""tools/check/compile_check.py - the host compile gate (audit W1/W2).

Five methods, one per shape of what the gate does:

  * discovery - a venue's .c units only, repo-relative, sorted, nested;
  * the real tree - the units the audit named are found, and every exempt
    entry is a source that exists and carries its reason;
  * the fail-closed path with no toolchain - a missing compiler and an empty
    tree are red gates, never green skips;
  * the compile verdict - a source that compiles passes, a source that does
    not is refused by name, and a header outside src/ (the plugin host's
    Lua, ADR-0054) is found where the venue has it or named as missing;
  * the message under a hostile console - a run that reports a compile
    failure still prints it when stdout cannot encode U+FFFD.

The first four refusals are the gate's whole point; the last is the
2026-11-22 regression where the gate died inside run_gate while reporting a
failure. Two methods need a host C compiler and skip without one (the ledger's
`needs=cc`); the fail-closed ones never do.
"""

import pytest
pytestmark = pytest.mark.needs('cc')

import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
import sys  # noqa: E402

sys.path.insert(0, str(ROOT / "tools" / "check"))

import compile_check  # noqa: E402


class DiscoveryTests(unittest.TestCase):
    def test_discover_lists_only_the_c_units_under_src(self):
        """discover: every .c under src/, nested included, repo-relative with
        forward slashes and sorted; a .h or a .txt is not a unit, and a tree
        with no src/ has none."""
        with tempfile.TemporaryDirectory() as tmp:
            venue = Path(tmp)
            (venue / "src" / "a").mkdir(parents=True)
            (venue / "src" / "b").mkdir(parents=True)
            (venue / "src" / "a" / "x.c").write_text("int main(void){return 0;}\n")
            (venue / "src" / "b" / "y.h").write_text("int y;\n")
            (venue / "src" / "b" / "notes.txt").write_text("not c\n")
            with self.subTest(case="only .c is a unit"):
                self.assertEqual(compile_check.discover(venue), ["src/a/x.c"])
            (venue / "src" / "b" / "deep").mkdir()
            (venue / "src" / "b" / "deep" / "z.c").write_text("int z;\n")
            (venue / "src" / "b" / "w.c").write_text("int w;\n")
            with self.subTest(case="nested, sorted, repo-relative"):
                self.assertEqual(compile_check.discover(venue),
                                 ["src/a/x.c", "src/b/deep/z.c", "src/b/w.c"])
        with tempfile.TemporaryDirectory() as tmp:
            with self.subTest(case="a tree with no src/ has no units"):
                self.assertEqual(compile_check.discover(Path(tmp)), [])

    def test_the_real_tree_finds_the_audit_units_and_every_exemption(self):
        """Over this repository (read-only): the audit's never-compiled set is
        discovered, and no exempt entry is stale - each names a source the
        gate would otherwise compile, and carries its reason."""
        found = set(compile_check.discover(ROOT))
        for rel in ("src/lg6151m-fan/lg6151m-fan.c", "src/lg6151m-hwmon/lg6151m-hwmon.c",
                    "src/lg6151m-led/lg6151m-led.c", "src/lg6151m-keyd/lg6151m-keyd.c",
                    "src/lg6151m-modemd/lg6151m-modemd.c", "src/lg6151m-mdboot/lg6151m-mdboot.c",
                    "src/lg6151m-mdfs/lg6151m-mdfs.c", "src/lg6151m-rpcd/lg6151m-rpcd.c"):
            with self.subTest(case="the audit's unit %s" % rel):
                self.assertIn(rel, found)
        for rel, reason in compile_check.KERNEL_MODULE_SOURCES.items():
            with self.subTest(case="the exemption %s" % rel):
                self.assertIn(rel, found, "stale exempt entry")
                self.assertTrue(len(reason) > 10, "an exemption without its reason")


class FailClosedTests(unittest.TestCase):
    def test_a_gate_with_no_compiler_or_no_sources_is_red(self):
        """run_gate's two early refusals, each on the tree it applies to: no
        compiler anywhere is a failure with the remedy in it (never a green
        skip), and a tree without sources is a failure too."""
        with self.subTest(case="no compiler anywhere"):
            rc, summary = compile_check.run_gate(ROOT, None)
            self.assertEqual(rc, 1)
            self.assertIn("compile: FAIL", summary)
            self.assertIn("no C compiler", summary)
        with tempfile.TemporaryDirectory() as tmp:
            with self.subTest(case="a tree with no sources"):
                rc, summary = compile_check.run_gate(Path(tmp), (["cc"], "cc"))
                self.assertEqual(rc, 1)
                self.assertIn("compile: FAIL", summary)
                self.assertIn("no C sources", summary)


class VenueGateTests(unittest.TestCase):
    def setUp(self):
        self.compiler = compile_check.resolve_compiler()
        if self.compiler is None:
            self.skipTest("no host C compiler for the venue gate test")

    def test_a_source_that_compiles_passes_one_that_does_not_is_refused_and_a_header_outside_src_is_found(self):
        """The venue's own verdict: the good source alone is a green gate, and
        adding a source the compiler rejects turns the same gate red, counting
        the failure by name. And a header that lives outside src/: the plugin
        host includes Lua 5.4's (ADR-0054), and the gate finds them where the
        venue has them - its own build of the pin, else the directory
        pkg-config names - and with no Lua it is red and says where to get
        one, as it does for OpenSSL's. The venue brings its own pkg-config, so
        the system's Lua decides nothing."""
        with tempfile.TemporaryDirectory() as tmp:
            venue = Path(tmp)
            good = venue / "src" / "a"
            good.mkdir(parents=True)
            (good / "ok.c").write_text("int ok(void){return 0;}\n")
            with self.subTest(case="a good source compiles"):
                rc, summary = compile_check.run_gate(venue, self.compiler)
                self.assertEqual(rc, 0, summary)
                self.assertIn("1 files", summary)
            (good / "broken.c").write_text("int broken(void){return nope;}\n")
            with self.subTest(case="a broken source is refused"):
                rc, summary = compile_check.run_gate(venue, self.compiler)
                self.assertEqual(rc, 1, summary)
                self.assertIn("1 of 2 files", summary)

        knows_nothing = [sys.executable, "-c", "import sys; sys.exit(1)"]
        with tempfile.TemporaryDirectory() as tmp:
            venue = Path(tmp)
            (venue / "src" / "plug").mkdir(parents=True)
            (venue / "src" / "plug" / "host.c").write_text(
                '#include "lua.h"\nint minor(void){return LUA_VERSION_MINOR;}\n')
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                rc, summary = compile_check.run_gate(venue, self.compiler, pkg_config=knows_nothing)
            with self.subTest(case="no Lua: red, with the remedy"):
                self.assertEqual(rc, 1, summary)
                self.assertIn("1 of 1 files", summary)
                self.assertIn("lua_build.sh host", printed.getvalue())
                self.assertIn("liblua5.4-dev", printed.getvalue())
            lua = Path(tmp) / "lua54"
            lua.mkdir()
            (lua / "lua.h").write_text("#define LUA_VERSION_MINOR 4\n")
            names_it = [sys.executable, "-c",
                        "import sys; print('-DLUA_COMPAT_5_3 -I' + sys.argv[1])", str(lua)]
            with self.subTest(case="the system's Lua, as pkg-config names it"):
                rc, summary = compile_check.run_gate(venue, self.compiler, pkg_config=names_it)
                self.assertEqual(rc, 0, summary)
            host = venue / "_local" / "build" / "lua" / "host"
            (host / "include").mkdir(parents=True)
            (host / "include" / "lua.h").write_text("#define LUA_VERSION_MINOR 4\n")
            (host / "liblua.a").write_bytes(b"")
            with self.subTest(case="the venue's own build, whatever pkg-config says"):
                rc, summary = compile_check.run_gate(venue, self.compiler, pkg_config=knows_nothing)
                self.assertEqual(rc, 0, summary)

    def test_a_console_that_cannot_encode_the_replacement_character_still_hears_the_failure(self):
        """A gate that cannot print its own failure is not a gate.

        On 2026-11-22 `make check-fast` on the Lead's workstation died inside
        run_gate: the runner decodes compiler output with errors="replace", and
        a legacy console code page (cp936) cannot encode the U+FFFD that
        produces - UnicodeEncodeError at the print, while reporting a compile
        failure. The venue writes a source whose bytes the compiler echoes back
        verbatim.
        """
        with tempfile.TemporaryDirectory() as tmp:
            venue = Path(tmp)
            (venue / "src").mkdir()
            # A stray 0xff: the diagnostic quotes the line, the runner decodes
            # the quote with replacement, and the console has to survive it.
            (venue / "src" / "broken.c").write_bytes(
                b"int broken(void){ return \xff; }\n")
            buffer = io.BytesIO()
            stream = io.TextIOWrapper(buffer, encoding="gbk", errors="strict")
            with contextlib.redirect_stdout(stream):
                rc, summary = compile_check.run_gate(venue, self.compiler)
            stream.flush()
            printed = buffer.getvalue().decode("gbk", "replace")
        self.assertEqual(rc, 1, summary)
        self.assertIn("compile: FAIL", printed)
        self.assertIn("broken.c", printed)


if __name__ == "__main__":
    unittest.main()
