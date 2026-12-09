"""The real runner end to end: a link document, packages and their plans.

The runner's binary suite: one run, the plan it leaves, the supervisor's
cadence, and the boot before the clock is set. It is the gate tier's because
it builds and drives the real binary for seconds at a time, while the loop
keeps the plan, document and sandbox contracts (test_v5uplink_c).
"""
import unittest

from _c_suite import CSuite, need


class UplinkRunTest(CSuite):
    def test_the_program_end_to_end(self):
        # ADR-0054's sandbox needs the privilege to make its namespaces, to
        # change the root and to take the account; the runner's broker links
        # OpenSSL. Both needs skip on a venue without them - here, and inside
        # the shell suite itself.
        if not need("sandbox"):
            self.skipTest("the venue cannot build the plugin sandbox (need: sandbox)")
        if not need("openssl"):
            self.skipTest("the venue has no OpenSSL for the runner's broker (need: openssl)")
        self.assert_suite_or_skip("tests/unit/c/run_uplink_run_tests.sh", "test_v5uplink_run: ")


if __name__ == "__main__":
    unittest.main()
