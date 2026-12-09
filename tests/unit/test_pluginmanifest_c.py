"""Host unit test for the plugin manifest (ADR-0054, the design's section 2).

The same code judges a package on every run and a link document's settings
in the control plane. Runs tests/unit/c/run_pluginmanifest_tests.sh and
requires zero failures: the smallest manifest and the design's own example
are taken and read, and each refusal names its rule.
"""
import unittest

from _c_suite import CSuite


class PluginManifestTest(CSuite):
    def test_manifest(self):
        self.assert_suite("tests/unit/c/run_pluginmanifest_tests.sh", "test_pluginmanifest: ")


if __name__ == "__main__":
    unittest.main()
