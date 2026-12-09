"""Host unit test for v5fw: the firewall control's judgement.

Runs tests/unit/c/run_v5fw_tests.sh and requires zero failures. The C test
holds the decisions - what each `v5nft status` answer means, when a broken
answer is 'unknown' rather than 'drifted', and when a re-apply is inside the
budget - so the device only has to be trusted with running v5nft and pushing
one fact.
"""
import unittest

from _c_suite import CSuite


class V5FwJudgementTest(CSuite):
    def test_judgement_and_plumbing(self):
        self.assert_suite("tests/unit/c/run_v5fw_tests.sh", "test_v5fw: ", "test_v5fw_cli: ")


if __name__ == "__main__":
    unittest.main()
