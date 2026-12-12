"""Host unit test for v5statsd: the statistics reader plane's arithmetic.

Compiles and runs tests/unit/c/test_stats_core.c and requires zero failures.
The C test holds the decisions - what a counter delta means after a reset, which
hour a sample belongs to, what a reader owes the duplicate rows a periodic
flush leaves, and which devices an answer shows - so the device only has to be
trusted with reading sysfs, running nft and serving the socket.

It builds where it runs, in the proving venue (tools/test/v5t.py finds it), and
its venue is its own mkdtemp: nothing here reads a system path.
"""
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from _c_suite import ROOT, have_cc, text_of

SOURCES = [
    "tests/unit/c/test_stats_core.c",
    "src/v5statsd/stats_core.c",
    "src/common/lg_json.c",
    "src/common/lg_util.c",
]
CFLAGS = "-std=c11 -O1 -g -Wall -Wextra -Werror".split()
INC = "-I src/v5statsd -I src/common".split()
SUMMARY = "test_stats_core: "


class StatsCoreTest(unittest.TestCase):
    def test_arithmetic(self):
        if not have_cc():
            self.skipTest("no host C compiler (set CC)")
        cc = os.environ.get("CC") or "cc"
        outdir = Path(tempfile.mkdtemp(prefix="v5stats-"))
        try:
            binary = outdir / "test_stats_core"
            built = subprocess.run([cc, *CFLAGS, *INC, *SOURCES, "-o", str(binary)], cwd=str(ROOT),
                                   capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=300)
            self.assertEqual(built.returncode, 0, "stats_core did not build:\n" + text_of(built)[-4000:])
            ran = subprocess.run([str(binary)], cwd=str(ROOT), capture_output=True, text=True,
                                 encoding="utf-8", errors="replace", timeout=300)
            out = text_of(ran)
            self.assertEqual(ran.returncode, 0, "stats_core test failed:\n%s" % out[-6000:])
            self.assertRegex(out, re.escape(SUMMARY) + r"\d+ checks, 0 failures",
                             "the arithmetic test's summary is missing or not clean:\n%s" % out[-6000:])
        finally:
            shutil.rmtree(outdir, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
