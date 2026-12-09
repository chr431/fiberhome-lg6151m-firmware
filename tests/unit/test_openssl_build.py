"""The OpenSSL build script: the shape a 6-minute cross build must have.

The build itself is a device-toolchain job (tools/build/openssl_build.sh inside
WSL, run by hand); this suite judges the properties that do not need a compiler -
the pin, the configure line's security floor, and the smoke test that refuses an
archive built for the wrong architecture. A wrong-architecture archive links
happily here and fails at boot, which is the failure this file exists to catch
early.
"""
from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "build" / "openssl_build.sh"
LOCK = ROOT / "sources.lock"


class OpenSslBuildScript(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = SCRIPT.read_text(encoding="utf-8")

    def test_it_is_a_shell_script_with_errexit(self) -> None:
        self.assertTrue(SCRIPT.is_file(), "the build script exists")
        self.assertTrue(self.text.startswith("#!/bin/sh\n"), "it is a POSIX shell script")
        self.assertIn("set -eu", self.text, "a failed step stops the build")

    def test_it_checks_the_tarball_against_its_published_hash(self) -> None:
        self.assertIn("sha256sum -c", self.text, "the tarball is verified when a .sha256 sits beside it")

    def test_the_configure_line_keeps_the_security_floor(self) -> None:
        for flag in ("no-shared", "no-ssl3", "no-weak-ssl-ciphers",
                     "-DOPENSSL_NO_AUTOLOAD_CONFIG"):
            self.assertIn(flag, self.text, "configure keeps " + flag)
        self.assertIn("linux-aarch64", self.text, "it targets the board's architecture")

    def test_it_smoke_links_instead_of_trusting_the_archive(self) -> None:
        self.assertIn("probe.c", self.text, "a probe is linked against the archives")
        self.assertRegex(self.text, r"file .*probe.*aarch64",
                         "and the linked binary is inspected for the target architecture")

    def test_sources_lock_pins_the_same_version(self) -> None:
        row = [line for line in LOCK.read_text(encoding="utf-8").splitlines()
               if line.startswith("openssl-")]
        self.assertEqual(len(row), 1, "exactly one OpenSSL row")
        cols = row[0].split("\t")
        self.assertTrue(cols[0].startswith("openssl-3.5"), cols[0])
        self.assertRegex(cols[3], r"^[0-9a-f]{64}$", "a full SHA-256")
        self.assertEqual(cols[4], "Apache-2.0", "the licence is the one the SBOM expects")
        self.assertIn("openssl_build.sh", row[0], "the row names the script that builds it")

    def test_the_configure_line_builds_the_wget_helper(self) -> None:
        """ADR-0040: BusyBox's wget spawns `openssl s_client`, so the app is
        built; its default trust store is /etc/ssl, where the image's pinned
        Debian bundle already lives. install_sw would write the absolute
        openssldir on the build host, so the app target is copied instead."""
        self.assertNotIn("no-apps", self.text, "the app is part of the build")
        self.assertIn("--openssldir=/etc/ssl", self.text,
                      "the default store is the bundle the image carries")
        self.assertIn("apps/openssl", self.text, "the app is built as its own target")
        self.assertNotIn("install_sw", self.text,
                         "install would write the absolute openssldir on the build host")
        self.assertIn("qemu-aarch64-static", self.text, "the app is run, not only inspected")

    def test_the_services_build_installs_the_helper(self) -> None:
        build = (ROOT / "tools" / "build" / "build_services.sh").read_text(encoding="utf-8")
        self.assertIn('cp "$OPENSSL/bin/openssl"', build,
                      "the app reaches the image's bin dir (/usr/sbin)")
        self.assertIn('OPENSSL/bin/openssl" ]', build,
                      "a sysroot without the app fails the build instead of shipping https-less")

    def test_the_daemon_build_refuses_to_fall_back_to_cleartext(self) -> None:
        build = (ROOT / "tools" / "build" / "build_services.sh").read_text(encoding="utf-8")
        self.assertIn("run tools/build/openssl_build.sh", build,
                      "a missing sysroot is an error, not a cleartext build")
        self.assertIn("-lssl", build, "v5webd links the crypto stack")


if __name__ == "__main__":
    unittest.main()
