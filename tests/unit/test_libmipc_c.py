"""Host unit tests for the C MIPC/modem skeleton.

Runs tests/unit/c/run_libmipc_tests.sh and requires zero failures from each
binary. The C tests carry the hex vectors derived from the MIPC evidence, and
the cellular document's decisions (ADR-0032): ERAT/ENDC values, the band
bitmap and the vendor's band/cell exclusion.
"""

import pytest

pytestmark = pytest.mark.needs('cc')

import unittest

from _c_suite import CSuite


class HostCBuildTest(CSuite):
    def test_host_c_units(self):
        out = self.assert_suite(
            "tests/unit/c/run_libmipc_tests.sh",
            "libmipc host tests:", "modem_fsm host tests:", "modemd_query host tests:",
            "test_modemdoc:", "test_lg6151m_rpcd:", "test_lg6151m_mdfs:",
            "test_lg6151m_mdboot:")
        # The two daemons are built here as well, for the scenarios to drive.
        self.assertIn("lg6151m-rpcd host build:", out)
        self.assertIn("lg6151m-mdfs host build:", out)


if __name__ == "__main__":
    unittest.main()
