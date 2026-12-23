"""Host unit test for lg6151m-wanprobe core FSM, packet helpers, and resolv parser."""

import pytest

pytestmark = pytest.mark.needs('cc')

import unittest

from _c_suite import CSuite


class WanprobeCoreTest(CSuite):
    def test_core(self):
        self.assert_suite("tests/unit/c/run_wanprobe_tests.sh", "test_wanprobe: ")


if __name__ == "__main__":
    unittest.main()
