"""Host-side contract for the ca-certificates bundle build (ADR-0024, P6.11).

The build runs on WSL/Linux and needs only python3 and make
(measured 2026-11-18: docs/investigations/ca-certificates-host-build.md).
These tests assert the properties a diff cannot: the pin is the lock's, the
fork tree is asserted before the tarball is used, the bundle shape is the
one a read-only rootfs can carry, and nothing touches a device.
"""
from __future__ import annotations

import csv
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "build" / "ca_certificates_build.sh"
SOURCES = ROOT / "sources.lock"
TOOLS = ROOT / "tools" / "TOOLS.tsv"

PIN_NAME = "ca-certificates-20260601"
PIN_VERSION = "20260601"
PIN_SHA = "7ab6301f7f34eef90a4d278647c260bc0762e0e14561f4649854cf4b0d4bea21"


def lock_rows() -> dict[str, list[str]]:
    out: dict[str, list[str]] = {}
    for line in SOURCES.read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or not line.strip():
            continue
        fields = line.split("\t")
        out[fields[0]] = fields
    return out


class CaCertificatesBuildTest(unittest.TestCase):
    def setUp(self) -> None:
        self.text = SCRIPT.read_text(encoding="utf-8")

    def test_the_pin_is_the_lock_entry(self):
        rows = lock_rows()
        self.assertIn(PIN_NAME, rows, "sources.lock has no %s row" % PIN_NAME)
        fields = rows[PIN_NAME]
        self.assertEqual(len(fields), 6)
        self.assertEqual(fields[2], PIN_VERSION)
        self.assertEqual(fields[3], PIN_SHA)
        self.assertTrue(fields[1].startswith("https://"))
        self.assertIn("MPL-2.0", fields[4])

    def test_the_script_agrees_with_the_lock_and_the_fork(self):
        self.assertIn("CA_VER=%s" % PIN_VERSION, self.text)
        self.assertIn("CA_HASH=%s" % PIN_SHA, self.text)
        self.assertIn("package/system/ca-certificates/Makefile", self.text)
        self.assertIn("PKG_VERSION:=", self.text)
        self.assertIn("PKG_HASH:=", self.text)

    def test_the_tarball_is_rehashed_before_use(self):
        self.assertIn("sha256sum -c", self.text)
        self.assertIn("does not match its pin", self.text)

    def test_the_shape_is_the_read_only_rootfs_one(self):
        # One bundle plus the cert.pem link; update-ca-certificates rewrites
        # /etc/ssl/certs at run time and a squashfs root cannot do that. The
        # script reads the per-certificate tree from its build directory (that
        # is how the bundle is produced) but must not stage it into OUT.
        self.assertIn("ca-certificates.crt", self.text)
        self.assertIn("cert.pem", self.text)
        self.assertIn("/etc/ssl/certs/ca-certificates.crt", self.text)
        self.assertNotIn("/usr/sbin", self.text,
                         "the updater script must not be staged")
        self.assertNotIn("$OUT/usr/share", self.text,
                         "the per-certificate tree must not be staged")
        self.assertNotIn("$OUT/usr/sbin", self.text)

    def test_it_refuses_a_bundle_that_lost_blocks(self):
        self.assertIn("grep -c", self.text)
        self.assertIn("BEGIN CERTIFICATE", self.text)
        self.assertIn('"$blocks" -eq "$certs"', self.text)
        self.assertIn("-ge 100", self.text)

    def test_no_device_is_touched(self):
        self.assertIsNone(re.search(r"/dev/(?!null)", self.text))
        for banned in ("mmcblk", "scp ", "ssh ", "/mnt/vendor", "mount "):
            self.assertNotIn(banned, self.text, banned)
        self.assertIn("OUT=${OUT:?", self.text)

    def test_upstream_python_is_the_only_host_dependency(self):
        # No cross compiler: this is a data package. If the script ever needs
        # gcc, the pin or the shape changed and this test should be revisited.
        self.assertNotIn("aarch64-linux-musl-gcc", self.text)
        self.assertNotIn("cmake", self.text)


class ToolRegistryTests(unittest.TestCase):
    def test_the_tool_is_registered_with_its_test(self):
        with TOOLS.open(encoding="utf-8", newline="") as fh:
            rows = {row["name"]: row for row in csv.DictReader(fh, delimiter="\t")}
        self.assertIn("ca_certificates_build", rows)
        row = rows["ca_certificates_build"]
        self.assertEqual(row["path"], "tools/build/ca_certificates_build.sh")
        self.assertIn("test_ca_certificates_build", row["test"])


if __name__ == "__main__":
    unittest.main()
