"""Host unit test for v5probe: the two liveness claims' judgement and plumbing.

Runs tests/unit/c/run_probe_tests.sh and requires zero failures. The C test
holds the encoder, the DNS answer validator, the SSH banner judge and one real
loopback exchange; the shell leg proves the daemon reports a failed probe as
data (facts 0, exit 0) and names an unencodable query. The success path is
proved on the box, where the resolver and dropbear are the venue - that is
what the two health rows report.
"""
import unittest

from _c_suite import CSuite


class V5ProbeJudgementTest(CSuite):
    def test_judgement_and_plumbing(self):
        self.assert_suite("tests/unit/c/run_probe_tests.sh", "probe selftest: ",
                          "test_v5probe_cli: ", "test_v5probe_access: ")


if __name__ == "__main__":
    unittest.main()
