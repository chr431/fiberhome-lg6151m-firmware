"""The dnsmasq build's contract: pinned source, one binary, nothing installed.

The build runs on a Linux host with the aarch64-musl toolchain, so the tests
here check the properties a review would otherwise have to remember: the
tarball's SHA-256 is the one in sources.lock (re-checked, not trusted), a
mismatch stops the build before make, the output is claimed to be a static
aarch64 executable, and no path writes into the image by itself.
"""
from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "build" / "dnsmasq_build.sh"
SOURCES = ROOT / "sources.lock"


def lock_entry(name: str) -> list[str]:
    for line in SOURCES.read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or not line.strip():
            continue
        fields = line.split("\t")
        if fields[0] == name:
            return fields
    return []


class DnsmasqBuildTest(unittest.TestCase):
    def setUp(self) -> None:
        self.text = SCRIPT.read_text(encoding="utf-8")

    def test_the_pin_is_the_lock_entry(self):
        fields = lock_entry("dnsmasq-2.93")
        self.assertEqual(len(fields), 6, "sources.lock has no dnsmasq-2.93 row")
        url, version, sha = fields[1], fields[2], fields[3]
        self.assertEqual(version, "2.93")
        self.assertIn("PIN=" + sha, self.text, "the script does not pin the lock's SHA-256")
        self.assertIn(url, self.text, "the script fetches a different URL than the lock")

    def test_the_hash_is_checked_before_the_build(self):
        check = self.text.index('if [ "$got" != "$PIN" ]')
        build = self.text.index('make -j"$JOBS"')
        self.assertLess(check, build, "make runs before the checksum comparison")

    def test_the_script_is_strict_and_needs_an_output_directory(self):
        self.assertIn("set -eu", self.text.splitlines()[10], "set -eu must be early")
        self.assertIn("OUT=${OUT:?", self.text, "a missing OUT must stop the build")

    def test_it_claims_a_static_aarch64_binary(self):
        self.assertIn("ARM aarch64", self.text)
        self.assertIn("statically linked|static-pie linked", self.text)

    def test_it_only_writes_its_output_directory(self):
        writes = [
            line.strip()
            for line in self.text.splitlines()
            if re.search(r">\s*\S", line) and not line.strip().startswith("#")
        ]
        for line in writes:
            self.assertNotIn("/etc/", line, "the build must not write into a system path")
            self.assertNotIn("rootfs", line, "the build must not touch the image tree")
        self.assertIn('cp src/dnsmasq "$OUT/dnsmasq"', self.text)

    def test_a_failure_after_make_does_not_install_anything(self):
        """No install target: the output is copied, so a bad build leaves no trace."""
        self.assertNotIn("make install", self.text)


if __name__ == "__main__":
    unittest.main()
