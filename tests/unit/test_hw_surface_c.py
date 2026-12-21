"""Host unit test for the hardware-surface cores: lg6151m-led's panel policy
(the Reset key's picture of it included, ADR-0043), the key's own gesture
(key_core), lg6151m-hwmon's fan/thermal judgement and the time service's SNTP decision.

Runs tests/unit/c/run_hw_surface_tests.sh and requires zero failures from
each C test. They hold the policy: which facts light which column, what the
panel shows for every shape of a press of the Reset key and when a press
costs nothing, what a tach that disagrees with its command means, and which
NTP answers may never move the clock - so the device only has to be trusted
with the hardware itself.
"""

import pytest

pytestmark = pytest.mark.needs('cc')

import unittest

from _c_suite import CSuite


class HwSurfaceCoreTest(CSuite):
    def test_policy(self):
        self.assert_suite("tests/unit/c/run_hw_surface_tests.sh", "test_hw_surface: ", "test_key: ")


if __name__ == "__main__":
    unittest.main()
