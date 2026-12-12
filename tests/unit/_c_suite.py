"""One door for the C suites: a runner script, and the line each binary prints.

A C suite is a shell runner under tests/unit/c/ that compiles what it needs
and runs its test binaries. Each binary ends with a line of its own -

    <name>: N checks, 0 failures

- and that line is the contract between the runner and this door. The door
runs the runner in the proving venue (tools/test/v5t.py finds it: Linux, on
a Linux filesystem), puts its objects outside the tree, and refuses a runner
that exits non-zero, stays silent about a binary, or reports a failure.

Before this door, thirteen modules each carried their own copy of the way to
a compiler - wsl.exe from a Windows checkout, a login shell, a probe for cc -
which is what made Windows a venue the suite had to keep green (ADR-0045).
"""
from __future__ import annotations

import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

# Where the runners put their objects and binaries: the user's cache, never
# the tree (a test leaves nothing behind, test-discipline R7).
HOST_TESTS = pathlib.Path(os.environ.get("XDG_CACHE_HOME") or (pathlib.Path.home() / ".cache")) \
    / "v5" / "host-tests"

SUMMARY = r"\s*\d+ checks(?:, 0 failures| passed)"


def have_cc() -> bool:
    return bool(os.environ.get("CC")) or any(shutil.which(n) for n in ("cc", "gcc", "clang"))


def need(name: str) -> bool:
    """Whether this venue provides a need, by the ledger's own vocabulary."""
    from _common import venue_needs

    return venue_needs(ROOT).get(name, False)


def run_runner(runner: str, objects: bool = True, timeout: float = 300.0,
               extra: dict | None = None) -> subprocess.CompletedProcess:
    """Run one runner script here. `objects` says whether OUT is its object
    directory (it is for every runner but p3net's, where OUT is the binary);
    `extra` is more of the environment for it."""
    env = dict(os.environ, **(extra or {}))
    if objects:
        HOST_TESTS.mkdir(parents=True, exist_ok=True)
        env["OUT"] = str(HOST_TESTS)
    return subprocess.run(["sh", str(ROOT / runner)], cwd=str(ROOT), env=env,
                          capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=timeout)


def text_of(done: subprocess.CompletedProcess) -> str:
    return (done.stdout or "") + (done.stderr or "")


class WebdBuild:
    """The GUI daemon built in the venue, for the suites that drive it over a
    socket (tests/unit/webd_http_test.py): the loop tier without the suite's
    real-time section, the contracts tier with it."""

    SOURCES = [
        "src/common/lg_util.c", "src/common/lg_json.c", "src/common/lg_ipc.c",
        "src/common/lg_proc.c", "src/common/lg_manifest.c", "src/common/lg_backoff.c",
        "src/v5cfg/v5cfg_core.c", "src/v5webd/web_core.c", "src/v5webd/cred.c",
        "src/v5webd/reap.c", "src/v5webd/tls.c", "src/v5webd/upstream.c",
        "src/v5webd/sshkeys.c", "src/v5webd/v5webd.c",
    ]
    # The daemon links OpenSSL for its TLS listener (ADR-0028): a venue
    # without the development package cannot build it.
    TLS_LIBS = ["-lssl", "-lcrypto"]

    def __init__(self) -> None:
        self.tmp = tempfile.mkdtemp(prefix="v5webd-build-")
        self.binary = pathlib.Path(self.tmp) / "v5webd"

    def build(self) -> pathlib.Path:
        """Build the daemon. A daemon that does not build is an error, never a
        skip: only a missing compiler is, and the ledger names that need."""
        cc = os.environ.get("CC") or "gcc"
        args = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                "-I" + str(ROOT / "src" / "common"), "-I" + str(ROOT / "src" / "v5webd"),
                "-I" + str(ROOT / "src" / "v5cfg"), "-o", str(self.binary)]
        args += [str(ROOT / p) for p in self.SOURCES] + self.TLS_LIBS
        built = subprocess.run(args, capture_output=True, text=True, encoding="utf-8",
                               errors="replace", timeout=300)
        if built.returncode != 0:
            raise AssertionError("v5webd did not build:\n" + text_of(built)[-2000:])
        return self.binary

    def socket_suite(self, *flags: str) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, "tests/unit/webd_http_test.py", str(self.binary), *flags],
                              cwd=str(ROOT), capture_output=True, text=True, encoding="utf-8",
                              errors="replace", timeout=300)

    def close(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)


class CSuite(unittest.TestCase):
    """A module inheriting this asserts its suites with `assert_suite`."""

    def assert_suite(self, runner: str, *summaries: str) -> str:
        """The runner exits zero, and each named binary reports no failure.

        Returns the runner's output, for whatever else a suite wants to say.
        """
        if not have_cc():
            self.skipTest("no host C compiler (set CC)")
        done = run_runner(runner)
        out = text_of(done)
        self.assertEqual(done.returncode, 0, "%s failed:\n%s" % (runner, out[-4000:]))
        for summary in summaries:
            self.assertRegex(out, re.escape(summary) + SUMMARY,
                             "%s: no '%sN checks, 0 failures' line:\n%s"
                             % (runner, summary, out[-3000:]))
        self.assertNotIn("FAIL ", out, out[-4000:])
        return out

    def assert_suite_or_skip(self, runner: str, summary: str) -> str:
        """`assert_suite`, for a suite that names a need it may not find on
        the venue: the runner says SKIP, and the test skips - a suite that
        judged nothing never passes on its summary line."""
        out = self.assert_suite(runner, summary)
        if summary + "SKIP" in out:
            line = next((l for l in out.splitlines() if l.startswith(summary + "SKIP")), "")
            self.skipTest("the suite found a need of its own unmet: " + line[len(summary):])
        return out
