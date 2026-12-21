"""Host unit test for src/common/{lg_util,lg_json,lg_sink_v6}."""

import pytest

pytestmark = pytest.mark.needs('cc')

import unittest

from _c_suite import CSuite


class LgCommonTest(CSuite):
    def test_common(self):
        self.assert_suite("tests/unit/c/run_lg_common_tests.sh", "test_lg_common: ")


if __name__ == "__main__":
    unittest.main()
