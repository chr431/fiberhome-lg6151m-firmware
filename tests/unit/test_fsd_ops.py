"""Where the ops the cold cell found unanswered are proved, and by what.

E39 in docs/investigations/ccci-rpcd-fsd.md: a cold cell with the v5 pair
logged 13 x 0x1017 (Shutdown, one zero word), 7 x 0x1021 (Restore, a UTF-16
path under Z:), and 120 seeks answered -9. Each is a contract the vendor binary
already spells out, and none of them can be judged without the daemon running -
so the answers are asserted where the daemon is served: tests/unit/c/test_lg6151m_mdfs.c
sends each request through fs_serve and reads the reply off the wire.

    test_shutdown_op                    0x1017: an empty element list, every
                                        handle closed, and the process still
                                        serving afterwards
    test_seek_arms                      0x1002: -10 for a handle that is not
                                        open, -2 for whence above 2, a signed
                                        offset from the end, and the errno code
                                        for a lseek the kernel refuses
    test_write_answers_its_own_count    0x1004: a single-frame write's ack counts
                                        the bytes that frame carried
    test_every_served_op_is_named       every op the dispatcher answers is named
                                        in the log's table - the enumeration is
                                        behavioural, one probe frame per op id
    test_path_queries, test_find_listing
                                        0x1010, 0x1012..0x1014, 0x1025: the
                                        vendor's attribute word, a directory
                                        listing with its pattern and attribute
                                        filter, a file's times - and the refusal
                                        shapes of 2026-11-15 for a path that is
                                        not there
    test_binregion                      0x1021: 0 for a restore that happened,
                                        -18 for one that did not, -19 for a path
                                        no root holds

What is left for a module that compiles nothing is the join that keeps that
venue worth trusting: the runner has to build the harness from the daemon's own
translation units and run the binary. A runner that linked a stub, or dropped
the harness, would leave the cases above proving nothing while the door's
summary line (tests/unit/test_libmipc_c.py) still passed.
"""
from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RUNNER = ROOT / "tests" / "unit" / "c" / "run_libmipc_tests.sh"
HARNESS = "tests/unit/c/test_lg6151m_mdfs.c"
DAEMON_SOURCES = {"src/lg6151m-mdfs/fs_serve.c", "src/lg6151m-mdfs/fs_serve_dir.c",
                  "src/lg6151m-mdfs/fs_serve_find.c", "src/lg6151m-mdfs/fs_msg.c",
                  "src/lg6151m-mdfs/fs_binregion.c"}


def compile_unit() -> str:
    """The one command that builds test_lg6151m_mdfs: `"$CC"` up to its `&`."""
    for unit in RUNNER.read_text(encoding="utf-8").split('"$CC"')[1:]:
        unit = unit.split("&", 1)[0]
        if '-o "$OUT/test_lg6151m_mdfs"' in unit:
            return unit
    raise AssertionError("run_libmipc_tests.sh no longer builds test_lg6151m_mdfs")


class FsdVenueTest(unittest.TestCase):
    """The C harness is these ops' venue; this is the wiring that makes it one."""

    def test_the_harness_is_built_from_the_daemons_own_translation_units(self):
        unit = compile_unit()
        inputs = set(re.findall(r'"\$ROOT/([^"\\]+\.c)"', unit))
        self.assertLessEqual({HARNESS}, inputs,
                             "the harness itself is a compile input")
        self.assertLessEqual(DAEMON_SOURCES, inputs,
                             "the daemon's own code is what the harness links")

    def test_the_runner_runs_the_harness(self):
        # The binaries the runner executes, as the lines that name them.
        run = set(re.findall(r'^"\$OUT/([a-z0-9_]+)"$',
                             RUNNER.read_text(encoding="utf-8"), re.MULTILINE))
        self.assertLessEqual({"test_lg6151m_mdfs"}, run,
                             "a harness that is built but never run proves nothing")


if __name__ == "__main__":
    unittest.main()
