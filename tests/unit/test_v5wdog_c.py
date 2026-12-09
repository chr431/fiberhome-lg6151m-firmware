"""Host unit test for v5wdog: multi-signal watchdog & panic-streak core."""
from __future__ import annotations

import unittest

from _c_suite import have_cc, run_runner, text_of

RUNNER = "tests/unit/c/run_wdog_tests.sh"


class V5WdogCTests(unittest.TestCase):
    @unittest.skipUnless(have_cc(), "no host C compiler available")
    def test_wdog_core_selftest(self) -> None:
        done = run_runner(RUNNER, timeout=60)
        self.assertEqual(done.returncode, 0, text_of(done))


if __name__ == "__main__":
    unittest.main()
