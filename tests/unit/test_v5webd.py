"""v5webd host integration: build the daemon and drive it over a socket.

The C suite (tests/unit/c/test_web_core.c) judges the pure decisions; this one
starts the real process, logs in over a real socket, and asserts the things
only a socket can show - that a daemon that cannot provision does not listen,
that the image default reaches the password form and nothing else, that a stale
state file renders stale, and that SIGHUP drops every session.

It runs here without the suite's one real-time section, which waits for the
daemon's own timers (a five-second touch, a six-second applier): that section
is test_v5webd_contracts.py's, the contracts tier (test-discipline R3).
"""
import unittest

from _c_suite import WebdBuild, have_cc, text_of


class V5WebdTests(unittest.TestCase):
    build: WebdBuild

    @classmethod
    def setUpClass(cls) -> None:
        if not have_cc():
            raise unittest.SkipTest("no host C compiler (set CC)")
        cls.build = WebdBuild()
        cls.build.build()

    @classmethod
    def tearDownClass(cls) -> None:
        cls.build.close()

    def test_socket_suite(self) -> None:
        done = self.build.socket_suite("--skip-realtime")
        out = text_of(done)
        self.assertEqual(done.returncode, 0, "webd socket suite failed:\n" + out[-3000:])
        self.assertNotIn("FAIL ", out, out[-3000:])
        self.assertGreaterEqual(out.count("ok   "), 30, out[-3000:])


if __name__ == "__main__":
    unittest.main()
