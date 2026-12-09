"""Host unit test for v5sha256: the update chain's hasher (ADR-0025).

Runs tests/unit/c/run_v5sha_tests.sh and requires zero failures. The C checks
hold the behaviour that matters: agreement with sha256sum at every buffer
boundary, two published digests, a short extent refused instead of hashed, and
the three exit codes the shell distinguishes (0 ok, 2 usage, 3 no AF_ALG).
"""
import unittest

from _c_suite import CSuite, need


class V5shaToolTest(CSuite):
    def test_hasher(self):
        if not need("afalg"):
            self.skipTest("this kernel has no AF_ALG hash API (CONFIG_CRYPTO_USER_API_HASH)")
        self.assert_suite("tests/unit/c/run_v5sha_tests.sh", "test_v5sha: ")


if __name__ == "__main__":
    unittest.main()
