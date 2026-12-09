"""Host unit test for v5wifid: the nl80211 wire format.

Runs tests/unit/c/run_v5wifid_tests.sh and requires zero failures. The C test
carries the byte layout of the three requests v5wifid sends and the two
replies it parses, so a device boot is testing the kernel and the driver
rather than the encoder.
"""
import unittest

from _c_suite import CSuite


class V5WifidHostTest(CSuite):
    def test_wire_format(self):
        self.assert_suite("tests/unit/c/run_v5wifid_tests.sh", "test_v5wifid: ")


if __name__ == "__main__":
    unittest.main()
