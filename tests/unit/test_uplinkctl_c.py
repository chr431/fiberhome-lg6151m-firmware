"""Host unit tests for the uplink runner's verbs for the control plane (the
link design, sections 7 and 8; ADR-0055).

The engine runs the document's owner for what only the owner knows, so the
verbs are judged on what lands on the disk, in a venue of the suite's own:

`check` - the document's rules, then the plugin's own word on its settings:
every key declared, a password never in the document, every value of its
field's type and bounds, a password sent on stdin valid as a secret file's
content, a required password sent or already in its file.

`plugins` - what the page may learn of the installed packages: every directory
with the runner's own verdict, a valid one with the fields its manifest
declares and nothing else, a file not a package, and `more` when the listing
is full.

`confirm` - keep an open trial: the engine's socket first, the same file work
by hand when no engine answers or one takes the line and stays silent, and
nothing done when no trial is open.

`undo-pending` - put an open trial back on the disk: the previous document,
each overwritten secret, each secret the trial first made (and nothing the
record names outside the link's own tree), the two files rendered again - the
boot path's step and the engine's undo job in one.
"""
import unittest

from _c_suite import CSuite, need


class UplinkCtlTest(CSuite):
    def test_the_verbs(self):
        # The runner links OpenSSL for its broker: the suite names the need,
        # and skips on a venue without it - here, and in itself.
        if not need("openssl"):
            self.skipTest("the venue has no OpenSSL for the broker (need: openssl)")
        self.assert_suite_or_skip("tests/unit/c/run_uplink_ctl_tests.sh", "test_uplink_ctl: ")


if __name__ == "__main__":
    unittest.main()
