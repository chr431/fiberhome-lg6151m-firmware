"""Host unit test for lg6151m-fan's ladder: the decision, with no fan.

Runs tests/unit/c/run_fan_tests.sh and requires zero failures. The C test
holds the ladder - when each level is entered and left, what no reading
means, what silent moves, which duties exist and that none reaches the fan's
stall - so the device only has to be trusted with the duty and the tach. The
daemon itself is test_lg6151m_fan_stage's.
"""

import pytest

pytestmark = pytest.mark.needs('cc')

import unittest

from _c_suite import CSuite


class FanLadderTest(CSuite):
    def test_ladder(self):
        self.assert_suite("tests/unit/c/run_fan_tests.sh", "test_fan: ")


if __name__ == "__main__":
    unittest.main()
