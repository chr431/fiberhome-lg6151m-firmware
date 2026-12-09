"""Host unit test for the plugin package check (ADR-0054, the design's section 1).

Runs tests/unit/c/run_pluginpkg_tests.sh and requires zero failures: every
refusal names its rule, under the address sanitizer. Two refusals name an
entry of the directory's walk, and an entry's name is the stream's to free:
glibc keeps a freed page mapped and the box's musl does not, so on the host
the suite is worth what the sanitizer makes it.
"""
import unittest

from _c_suite import CSuite


class PluginPackageTest(CSuite):
    def test_package(self):
        self.assert_suite("tests/unit/c/run_pluginpkg_tests.sh", "test_pluginpkg: ")


if __name__ == "__main__":
    unittest.main()
