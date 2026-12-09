"""The v5webd C units, in the gate.

`tests/unit/c/run_webd_tests.sh` has built and run the GUI's pure units - the
decision core, the credential record, the TLS unit and, since 2026-11-23, the
waitpid() policy (`reap`) - since each was split out of v5webd.c, and nothing
in `make check` called it: the socket suite (`test_v5webd.py`) builds the
daemon, but a pure unit nobody runs is a unit nobody has. This module is the
call, through the door every C suite uses (`_c_suite`).
"""
import unittest

from _c_suite import ROOT, have_cc, run_runner, text_of

RUNNER = "tests/unit/c/run_webd_tests.sh"


class WebdCHostCTest(unittest.TestCase):
    def test_the_pure_units_pass(self):
        if not have_cc():
            self.skipTest("no host C compiler (set CC)")
        # This runner's OUT is a binary, not a directory, and it makes its own
        # venue under /tmp when left alone.
        done = run_runner(RUNNER, objects=False)
        out = text_of(done)
        self.assertEqual(done.returncode, 0, "the webd C units failed:\n%s" % out[-4000:])
        # Four units that take no time to mean it, one "N checks, 0 failures"
        # line each: the core, the credential record, the TLS unit and the
        # authorized_keys line validator. The fifth, the waitpid() policy,
        # waits out real grace periods and is the contracts tier's
        # (test_v5webd_contracts.py runs it with REAP=1).
        self.assertEqual(out.count(" 0 failures"), 4,
                         "expected three clean summaries, one per unit:\n%s" % out[-3000:])
        self.assertNotIn("FAIL ", out, out[-4000:])

    def test_nothing_in_the_gui_waits_for_a_child_but_reap(self):
        """The policy is owned in one file, and every caller goes through it.

        The three waits that took the GUI down on 2026-11-23 were ordinary
        waitpid() calls with no flag, after a SIGKILL the kernel had not yet
        delivered. A fourth one written the same way would be the same hang,
        so the call itself is refused everywhere but in reap.c: there it has
        WNOHANG, and the reap unit proves what that answers for a child that
        will not die.
        """
        users = []
        for path in sorted((ROOT / "src" / "v5webd").glob("*.c")):
            text = path.read_text(encoding="utf-8")
            for blocking in ("system(", "popen(", "waitid("):
                self.assertNotIn(blocking, text, "%s waits for a child through %s"
                                 % (path.name, blocking))
            calls = [line for line in text.splitlines()
                     if "waitpid(" in line and not line.lstrip().startswith(("*", "/*", "//"))]
            if calls:
                users.append(path.name)
                for line in calls:
                    self.assertIn("WNOHANG", line, "%s waits without WNOHANG: %s" % (path.name, line.strip()))
        self.assertEqual(users, ["reap.c"], "waitpid() is the reap unit's and nobody else's")


if __name__ == "__main__":
    unittest.main()
