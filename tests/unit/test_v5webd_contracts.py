"""The GUI daemon's real-time contracts, over a real socket.

tests/unit/webd_http_test.py's section 2j waits for the daemon's own timers,
so it is the contracts tier's (test-discipline R3): the serve loop touches its
liveness file about every five seconds, and a slow applier is a forked job the
loop keeps serving beside - a session read completes while the engine applies,
a second write to the busy domain is refused with a named status, and the
parked write still gets the same one-answer contract (ADR-0034). The audit's
A22 shape - one control POST pinning every connection - must be gone.

The suite runs whole here, which is also the loop tier's proof that nothing
in the skipped section's surroundings depends on it having run.
"""
import unittest

from _c_suite import WebdBuild, have_cc, run_runner, text_of


class V5WebdContracts(unittest.TestCase):
    build: WebdBuild

    @classmethod
    def setUpClass(cls) -> None:
        if not have_cc():
            raise unittest.SkipTest("no host C compiler (set CC)")
        cls.build = WebdBuild()
        cls.build.build()

    @classmethod
    def tearDownClass(cls) -> None:
        cls.build.close()

    def test_the_loop_keeps_serving_beside_a_slow_applier(self) -> None:
        done = self.build.socket_suite()
        out = text_of(done)
        self.assertEqual(done.returncode, 0, "webd socket suite failed:\n" + out[-3000:])
        self.assertNotIn("FAIL ", out, out[-3000:])
        for kept in ("and the poll loop keeps touching it (web.serve, ADR-0034)",
                     "a session read completes while the engine applies (ADR-0034)",
                     "a second write to a busy domain is 409 busy, not a queue",
                     "the parked write lands with the same one-answer contract",
                     "the answer really waited for the engine"):
            self.assertIn("ok   " + kept, out, "the real-time section did not run or failed:\n" + out[-3000:])

    def test_a_child_that_will_not_die_holds_the_caller_for_the_grace(self) -> None:
        """The waitpid() policy, against real children (tests/unit/c/test_reap.c):
        a child still alive after a SIGKILL is asked without waiting for a
        bounded grace, then parked and reaped by a later sweep - the three
        unflagged waits that took the GUI down on 2026-11-23. It waits out
        real grace periods, so it runs here and not in the loop."""
        done = run_runner("tests/unit/c/run_webd_tests.sh", objects=False, extra={"REAP": "1"})
        out = text_of(done)
        self.assertEqual(done.returncode, 0, "the webd C units failed:\n%s" % out[-4000:])
        self.assertNotIn("FAIL ", out, out[-4000:])
        self.assertRegex(out, r"reap host tests:\s*\d+ checks, 0 failures",
                         "the reap unit did not run or was not clean:\n%s" % out[-3000:])


if __name__ == "__main__":
    unittest.main()
