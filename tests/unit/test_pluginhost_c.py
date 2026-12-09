"""Host unit test for the plugin host, bare (ADR-0054, sections 3, 6 and 11).

The host is started on a channel the way the runner starts it, and
test_pluginhost.c plays the runner. It judges the Lua surface (what _G holds,
and what it must not), the two budgets that are the host's own with small
limits passed in the start record, load and include, the v5 table's pure
calls against published digests, and the records the host sends.

Runs tests/unit/c/run_pluginhost_tests.sh and requires zero failures. The
sandbox has its own suite, in test_v5uplink_c.
"""
import unittest

from _c_suite import CSuite


class PluginHostTest(CSuite):
    def test_host(self):
        out = self.assert_suite("tests/unit/c/run_pluginhost_tests.sh", "test_pluginhost: ")
        if "test_pluginhost: SKIP" in out:
            self.skipTest("the venue has no Lua 5.4 for the host (need: lua)")


if __name__ == "__main__":
    unittest.main()
