"""lg6151m-fan with the real binary, on a fake sysfs tree.

Runs tests/unit/c/run_fan_stage_tests.sh and requires zero failures: the
fitted fan is found by its tachometer and the zone by its name, the boot
duty is put on the ladder even when that is off, no reading goes to the top
level, the two measured levels are the ladder's top, every duty is read
back, a clean stop restores the kernel's boot speed, and a board without a
tach fan is left alone and says so. The ladder's own decision is test_lg6151m_fan_c's.
"""

import pytest

pytestmark = [pytest.mark.gate, pytest.mark.needs('cc')]

import unittest

from _c_suite import CSuite


class FanStageTest(CSuite):
    def test_stage(self):
        self.assert_suite("tests/unit/c/run_fan_stage_tests.sh", "test_fan_stage: ")


if __name__ == "__main__":
    unittest.main()
