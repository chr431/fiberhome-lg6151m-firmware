"""Host unit test for v5qos: the egress shaping model, renderer and judgement.

Runs tests/unit/c/run_v5qos_tests.sh and requires zero failures. The C test
holds the decisions - what a v5.qos.v1 document means, which tc commands it
renders, and what tc's read-back is worth - so the device only has to be
trusted with running tc and publishing one fact.
"""
import unittest

from _c_suite import CSuite


class V5QosJudgementTest(CSuite):
    def test_judgement_and_cli(self):
        self.assert_suite("tests/unit/c/run_v5qos_tests.sh", "test_v5qos: ", "test_v5qos_cli: ")


if __name__ == "__main__":
    unittest.main()
