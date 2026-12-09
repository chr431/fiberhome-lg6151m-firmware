"""Row 74's host acceptance: an OpenWrt-style application runs on the plane.

tests/unit/c/run_plane_app_tests.sh builds a small application against the
built compatibility plane (libubox uloop + libubus object registration),
starts a real ubusd, publishes plane.test, and calls it with the ubus CLI.
The venue is the aarch64 cross toolchain + qemu-user + a built plane; when
it is absent the runner says so (PLANE_APP_SKIP) and this test skips on the
need the ledger names (`cross`), never fails. It is the nightly tier's: only
a workstation that built the plane has the venue.
"""
from __future__ import annotations

import subprocess
import unittest

from _c_suite import ROOT, text_of

RUNNER = "tests/unit/c/run_plane_app_tests.sh"
TIMEOUT = 180


class PlaneAppTest(unittest.TestCase):
    def test_the_plane_carries_an_openwrt_style_app(self):
        done = subprocess.run(["sh", str(ROOT / RUNNER)], cwd=str(ROOT), capture_output=True,
                              text=True, encoding="utf-8", errors="replace", timeout=TIMEOUT)
        out = text_of(done)
        if "PLANE_APP_SKIP" in out:
            self.skipTest("no plane venue: " + out.strip().splitlines()[-1])
        self.assertEqual(done.returncode, 0, "plane app failed:\n%s" % out[-4000:])
        self.assertIn("PLANE_APP_OK", out)
        self.assertIn("pong", out)


if __name__ == "__main__":
    unittest.main()
