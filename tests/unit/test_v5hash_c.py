"""Host unit test for v5hash: MD5, SHA-1, SHA-256 and HMAC for the sandbox.

The plugin host computes its hashes itself (ADR-0054): its sandbox lets no
socket through, so the kernel's AF_ALG is out of reach there. Runs
tests/unit/c/run_v5hash_tests.sh and requires zero failures; the C checks are
the published vectors - RFC 1321, FIPS 180-4, RFC 2202 and RFC 4231.
"""
import unittest

from _c_suite import CSuite


class V5hashTest(CSuite):
    def test_hashes(self):
        self.assert_suite("tests/unit/c/run_v5hash_tests.sh", "test_v5hash: ")


if __name__ == "__main__":
    unittest.main()
