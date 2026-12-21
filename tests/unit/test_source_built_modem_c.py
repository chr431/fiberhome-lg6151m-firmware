"""Host unit tests for the source-built modem's C modules.

Runs tests/unit/c/run_source_built_modem_tests.sh and requires zero failures:
NVRAM readiness and the data-call codec, each with its own summary line, and
the read-only NVRAM tool's default stated on its command line.
"""

import pytest

pytestmark = pytest.mark.needs('cc')

import unittest

from _c_suite import CSuite


class SourceBuiltModemHostCTest(CSuite):
    def test_source_built_modem_c_units(self):
        out = self.assert_suite("tests/unit/c/run_source_built_modem_tests.sh",
                                "nvram_ready host tests:", "mipc_datacall host tests:")
        self.assertIn("nvram_ready CLI: read-only default verified", out)


if __name__ == "__main__":
    unittest.main()
