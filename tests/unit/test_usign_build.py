"""tools/build/usign_build.sh - the pin, the selftest and the staging shape.

Always-run part: the script's contract (fork pin asserted, hash-pinned
fetch, static cross build, host build, sign/verify/tamper selftest on both
targets before anything ships). The WSL live build runs when the venue
exists and skips otherwise - the same rule the other WSL-backed suites
follow (a Windows checkout without the venue is not a red build).
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/build/usign_build.sh"
DISTRO = os.environ.get("V5_WSL_DISTRO", "Ubuntu-24.04")


def _wsl_path(path: Path) -> str:
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return "/mnt/%s/%s" % (m.group(1).lower(), m.group(2).replace("\\", "/"))


class UsignBuildContract(unittest.TestCase):
    def setUp(self):
        self.text = SCRIPT.read_text(encoding="utf-8")

    def test_pin_is_the_forks_own_and_asserted(self):
        self.assertIn("USIGN_PIN=c4c72b1b07945ee192361dc751291a7c98d6adcd", self.text)
        self.assertIn("PKG_SOURCE_VERSION", self.text)
        # refusing to build when the fork disagrees is the whole pin
        self.assertIn("fork pin is", self.text)

    def test_fetch_is_hash_pinned(self):
        self.assertIn(
            "USIGN_SHA256=d647f4978f56a159fe29c6888fadb1c008d0be52168c3215338f14bc47a3ae25",
            self.text)
        self.assertIn("sha256sum -c", self.text)

    def test_cross_build_is_static_and_selftested(self):
        self.assertIn("-static", self.text)
        # both targets must pass a sign/verify round trip AND refuse a
        # tampered message before the script reports success
        self.assertIn("verified a tampered manifest", self.text)
        self.assertIn("qemu-aarch64-static", self.text)

    def test_sources_lock_agrees_with_the_script(self):
        lock = (ROOT / "sources.lock").read_text(encoding="utf-8")
        row = [line for line in lock.splitlines() if line.startswith("usign-")]
        self.assertEqual(len(row), 1)
        self.assertIn("c4c72b1b07945ee192361dc751291a7c98d6adcd", row[0])
        self.assertIn("d647f4978f56a159fe29c6888fadb1c008d0be52168c3215338f14bc47a3ae25", row[0])


@unittest.skipUnless(os.environ.get("V5_RUN_WSL_BUILDS") == "1",
                     "opt-in: the live build is session evidence, not the gate "
                     "(run with V5_RUN_WSL_BUILDS=1 when the venue exists)")
class UsignBuildLive(unittest.TestCase):
    """Runs the real build inside WSL: fetch, both targets, selftest, stage."""

    def test_build_selftest_and_stage(self):
        wsl = shutil.which("wsl") or shutil.which("wsl.exe")
        script = (
            "set -e; test -x /root/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc "
            "|| { echo NO_VENUE; exit 0; }; "
            "OUT=$(/usr/bin/mktemp -d /tmp/usign-build-test.XXXXXX); "
            "cd %s; "
            "OUT=$OUT bash tools/build/usign_build.sh >/tmp/usign-build-test.log 2>&1 "
            "|| { tail -20 /tmp/usign-build-test.log >&2; exit 1; }; "
            "test -x $OUT/usr/bin/usign && test -x $OUT/host/usign && echo BUILD_OK"
            % _wsl_path(ROOT))
        result = subprocess.run([wsl, "-d", DISTRO, "--", "bash", "-c", script],
                                capture_output=True, text=True, timeout=300)
        if "NO_VENUE" in result.stdout:
            self.skipTest("no musl cross toolchain in WSL")
        self.assertIn("BUILD_OK", result.stdout, result.stderr)


if __name__ == "__main__":
    unittest.main()
