"""Host gate test for v5wdog's two stages: the real binary, a file for the dog.

The boot stage (started by rcS) must hand an armed device to the supervised
stage and never write the magic close; the supervised stage must write it on a
graceful stop, and must take a device that is still held when it starts. Each
waits for the binary's own interval, so the module is in the gate tier and not
the loop (test-discipline R3); the decision functions are the loop's, in
test_v5wdog_c.
"""
from __future__ import annotations

import unittest

from _c_suite import have_cc, run_runner, text_of

RUNNER = "tests/unit/c/run_wdog_stage_tests.sh"


class V5WdogStageTests(unittest.TestCase):
    @unittest.skipUnless(have_cc(), "no host C compiler available")
    def test_wdog_stage_test(self) -> None:
        done = run_runner(RUNNER, timeout=60)
        self.assertEqual(done.returncode, 0, text_of(done))


if __name__ == "__main__":
    unittest.main()
