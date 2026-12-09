"""Host unit test for the plugin redaction (ADR-0054, section 10).

Every word a plugin says is redacted before the runner writes it. Runs
tests/unit/c/run_pluginredact_tests.sh and requires zero failures: a secret
and its percent-encoded, base64 and hex forms are asterisks in a text and in
the string values of a JSON text; keys, other words and the shape come out as
they went in; a secret straddling a line's cut is gone. The encodings the
forms are made with are checked by themselves.
"""
import unittest

from _c_suite import CSuite


class PluginRedactTest(CSuite):
    def test_redaction(self):
        self.assert_suite("tests/unit/c/run_pluginredact_tests.sh", "test_pluginredact: ")


if __name__ == "__main__":
    unittest.main()
