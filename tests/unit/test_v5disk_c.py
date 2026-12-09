"""Host unit test for v5disk: the /data budget policy.

Runs tests/unit/c/run_v5disk_tests.sh and requires zero failures. The C tests
hold the decisions - which class yields first, what keep_newest means, that a
pinned file is never deleted, and when a claim is refused - so the device only
has to be trusted with the filesystem walk.
"""
import unittest

from _c_suite import CSuite


class V5DiskPolicyTest(CSuite):
    def test_policy(self):
        self.assert_suite("tests/unit/c/run_v5disk_tests.sh", "test_v5disk: ",
                          "test_open_files: ", "test_journal: ", "test_pin_file: ")


if __name__ == "__main__":
    unittest.main()
