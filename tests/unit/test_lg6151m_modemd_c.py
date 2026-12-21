"""Host unit test for lg6151m-modemd: the supervised-redial decision.

Runs tests/unit/c/run_lg6151m_modemd_tests.sh and requires zero failures. The C
test holds the whole redial policy: which observation re-runs the bring-up
chain (a registration that returned after a loss, a registered modem whose
bearer never got an address), how often it may try, and when it must stand
down - so the device only has to be trusted with the modem.
"""

import pytest

pytestmark = pytest.mark.needs('cc')

import unittest

from _c_suite import CSuite


class ModemdRedialTest(CSuite):
    def test_policy(self):
        self.assert_suite("tests/unit/c/run_lg6151m_modemd_tests.sh", "test_modem_keep: ")


if __name__ == "__main__":
    unittest.main()
