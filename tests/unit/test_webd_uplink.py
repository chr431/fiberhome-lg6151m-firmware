"""The engine's `uplink` domain over real sockets (ADR-0054, ADR-0055).

The real daemon with the real owner of the link document, v5uplink, and the
box around them played by the venue: the supervisor's socket, v5netd's socket
and the boot script's address path. What is judged lands on the disk or on the
socket - the document and its secrets, the owner's refusals as the engine's
400s, the baseline from the older files, a document stored in its owner's form
so that no trial opens for a default left out, a password that is a file and
never a word of the document, an address change as a trial (tentative, the
pending record, 409 pending, a confirm that keeps, a window that undoes,
`keep: false`, a password back after the undo), DELETE as a trial when it
moves the address, a verify that disagrees restoring the previous document,
the socket's CONFIRM line, and a record found at an engine's start.

It waits on the daemon's own timers - a window that closes, jobs that land -
which is the contracts tier's (test-discipline R3). The same run ends with
ADR-0034's contract for the jobs a trial brings: with the address path made to
take 16 s, past the 15 s `web.serve` allows, the loop is judged while a trial
is applied, while its undo runs and while an engine forks the undo at its
start - a session read in under 2 s each time, and the liveness file touched.
That section found the loop reading a job forked in the same turn at an index
poll had never touched (2026-12-05), which is why it is in the gate and not in
a drill. `UPLINK_TEST_SLOW_S=0` runs the suite without it.
"""
import unittest

from _c_suite import CSuite, need

REALTIME = (
    "a session read is served in under 2 s while a trial is applied",
    "a session read is served in under 2 s while the undo runs",
    "a session opens in under 2 s while the start's undo runs",
    "the loop touched the liveness file throughout the apply",
    "the loop touched the liveness file throughout the undo",
    "the loop touched the liveness file throughout the start's undo",
)


class WebdUplinkTest(CSuite):
    def test_the_domain(self):
        # The runner links OpenSSL for its broker: the suite names the need,
        # and skips on a venue without it - here, and in itself.
        if not need("openssl"):
            self.skipTest("the venue has no OpenSSL for the broker (need: openssl)")
        out = self.assert_suite_or_skip("tests/unit/c/run_webd_uplink_tests.sh", "test_webd_uplink: ")
        for kept in REALTIME:
            self.assertIn("ok   " + kept, out,
                          "the real-time section did not run or failed:\n" + out[-3000:])


if __name__ == "__main__":
    unittest.main()
