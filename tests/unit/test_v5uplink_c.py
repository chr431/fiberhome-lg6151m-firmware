"""Host unit tests for the uplink runner: the plan, the link and the confinement.

Three suites, zero failures allowed. The plan suite carries the contract a
login's output must satisfy (ADR-0019's shape, kept under ADR-0054) - one JSON
object, this interface only, no overlap with the LAN or the bearer, metric
1..1000 - so a device boot tests the login and not V5's parser. The document
suite carries the link document's rules: parse, check, render and adopt. The
last runs the plugin sandbox for real, with a probe host and then with the
shipped Lua host running a package in it. The real binary's end-to-end suite
is in test_v5uplink_run (gate): it takes long enough to keep out of the loop.
"""
import unittest

from _c_suite import CSuite, need


class UplinkPlanContractTest(CSuite):
    def test_plan_contract(self):
        self.assert_suite("tests/unit/c/run_uplink_tests.sh", "test_uplinkplan: ")

    def test_the_link_document(self):
        self.assert_suite("tests/unit/c/run_uplinkdoc_tests.sh", "test_uplinkdoc: ")

    def test_the_confinement(self):
        # ADR-0054's sandbox needs the privilege to make its namespaces, to
        # change the root and to take the account: a venue without it cannot
        # judge the confinement, and says so - here, and once more in the
        # suite itself, which is a skip and never a pass. The host the image
        # ships is Lua's, which is the second need.
        if not need("sandbox"):
            self.skipTest("the venue cannot build the plugin sandbox (need: sandbox)")
        if not need("lua"):
            self.skipTest("the venue has no Lua 5.4 for the shipped host (need: lua)")
        if not need("openssl"):
            self.skipTest("the venue has no OpenSSL for the runner's broker (need: openssl)")
        self.assert_suite_or_skip("tests/unit/c/run_plugin_sandbox_tests.sh",
                                  "test_v5plugin_sandbox: ")


if __name__ == "__main__":
    unittest.main()
