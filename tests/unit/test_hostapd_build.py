"""tools/build/hostapd_build.py - the AP-MLD hostapd recipe (audit W15).

The build itself is minutes of cross-compiling against external sources and
belongs to the evidence directory; what these tests pin is the contract:
the source pin, the drop rule, the WPA2-PSK config, the applied-set check,
and - the acceptance - that the pin the image ships is the pin the recipe
must reproduce.
"""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import hostapd_build  # noqa: E402


class SourcePinTests(unittest.TestCase):
    def test_the_source_pin_is_the_openwrt_master_pin(self):
        self.assertEqual(hostapd_build.HOSTAP_PIN, "831364bf02710ad09c2f27d3efa92abeeb5634c0")

    def test_the_acceptance_pin_is_the_images_pin(self):
        # one owner: wifi_overlay.py stages the binary, so its BINARIES row is
        # the pin the build must equal
        import wifi_overlay
        size, digest = wifi_overlay.BINARIES["usr/sbin/hostapd.mlo"][1:]
        self.assertEqual(hostapd_build.pin(), (size, digest))
        self.assertEqual(size, 1232488)
        self.assertEqual(digest[:8], "4d2180ce")

    def test_the_openwrt_tarball_row_carries_a_hash(self):
        row = hostapd_build.read_lock_row("openwrt-mt6990")
        self.assertEqual(row["sha256"], "68e1be16009a98baf6577b8522f42cca5fe2fe8d7b189ee6eccf0833c1c131a3")
        self.assertEqual(len(row["sha256"]), 64)


class DropRuleTests(unittest.TestCase):
    def test_the_2026_11_13_drop_list_is_kept(self):
        names = [
            "010-mesh-Allow-DFS-channels.patch",
            "110-mbedtls-backend.patch",
            "850-scs-creator.patch",
            "885-dscp-straggler.patch",
            "300-AP-MLD.patch",
        ]
        apply, drop = hostapd_build.select_patches(names)
        self.assertEqual(apply, ["010-mesh-Allow-DFS-channels.patch", "300-AP-MLD.patch"])
        self.assertEqual(drop, ["110-mbedtls-backend.patch", "850-scs-creator.patch",
                                "885-dscp-straggler.patch"])

    def test_selection_is_sorted_and_prefix_not_substring(self):
        names = ["900-z.patch", "169-x.patch", "0166-y.patch", "1100-not-dropped.patch"]
        apply, drop = hostapd_build.select_patches(names)
        # "1100-" does not start with "110-"; 0166- does not start with "166-"
        self.assertEqual(apply, ["0166-y.patch", "1100-not-dropped.patch", "169-x.patch", "900-z.patch"])
        self.assertEqual(drop, [])

    def test_the_applied_set_must_equal_the_record(self):
        hostapd_build.check_applied(["a.patch", "b.patch"], ["b.patch", "a.patch"])
        with self.assertRaises(hostapd_build.BuildError) as ctx:
            hostapd_build.check_applied(["a.patch"], ["a.patch", "b.patch"])
        self.assertIn("b.patch", str(ctx.exception))


class ConfigTests(unittest.TestCase):
    DEFCONFIG = "CONFIG_SAE=y\nCONFIG_DPP=y\nCONFIG_OWE=y\nCONFIG_DPP2=y\nCONFIG_IEEE80211AC=y\n"

    def test_the_wpa2_psk_profile_turns_four_features_off(self):
        text = hostapd_build.config_text(self.DEFCONFIG)
        for flag in ("SAE", "DPP", "DPP2", "OWE"):
            self.assertIn(f"##no CONFIG_{flag}", text)
            self.assertNotIn(f"CONFIG_{flag}=y", text)
        self.assertIn("CONFIG_IEEE80211AC=y", text)

    def test_the_pins_are_appended_including_eht(self):
        text = hostapd_build.config_text(self.DEFCONFIG)
        for line in hostapd_build.CONFIG_APPEND:
            self.assertIn(line, text)
        self.assertIn("CONFIG_IEEE80211BE=y", text)
        self.assertIn("CONFIG_TLS=internal", text)

    def test_the_recipe_explains_the_profile(self):
        text = (ROOT / "tools/build/hostapd_build.py").read_text(encoding="utf-8")
        self.assertIn("WPA2-PSK", text)
        self.assertIn("openssl-class backend", text)


class DefaultInputTests(unittest.TestCase):
    """--libnl's default is a convenience: a host that cannot look still plans."""

    def test_an_unreadable_workstation_prefix_is_not_a_candidate(self):
        # The first push (2026-12-09) died here: a hosted runner can stat /root
        # and not read it, so the probe raised before argparse had run. The
        # venue is that host: no local build prefix, a workstation prefix that
        # answers EACCES.
        local = Path(ROOT / "_local" / "build" / "libnl")
        real_is_dir = Path.is_dir

        def probe(self):
            if self.as_posix() == local.as_posix():
                return False
            if self.as_posix() == hostapd_build.WORKSTATION_LIBNL:
                raise PermissionError(13, "Permission denied", str(self))
            return real_is_dir(self)

        with mock.patch.object(Path, "is_dir", probe):
            self.assertEqual(hostapd_build.default_libnl(), str(local))

    def test_a_readable_workstation_prefix_stands_in_for_a_missing_local_one(self):
        def probe(path):
            return str(path) == hostapd_build.WORKSTATION_LIBNL

        with mock.patch.object(hostapd_build, "dir_exists", probe):
            self.assertEqual(hostapd_build.default_libnl(), hostapd_build.WORKSTATION_LIBNL)


class PlanTests(unittest.TestCase):
    def test_plan_checks_inputs_and_writes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            patches, extras = base / "patches", base / "src"
            patches.mkdir()
            extras.mkdir()
            (patches / "001-test.patch").write_text("", encoding="utf-8")
            (base / "lib/pkgconfig").mkdir(parents=True)
            (base / "lib/pkgconfig/libnl-3.0.pc").write_text("", encoding="utf-8")
            out = base / "out"
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools/build/hostapd_build.py"),
                 "--patches", str(patches), "--extras", str(extras),
                 "--libnl", str(base), "--out", str(out), "--plan", "--json"],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            plan = json.loads(result.stdout[:result.stdout.rindex("}") + 1])
            self.assertEqual(plan["expected_sha256"][:8], "4d2180ce")
            self.assertEqual(plan["series"], {"total": 1, "apply": 1, "predrop": 0})
            self.assertFalse(out.exists(), "plan must not create the output directory")

    def test_the_tool_is_registered(self):
        rows = (ROOT / "tools" / "TOOLS.tsv").read_text(encoding="utf-8").splitlines()
        self.assertTrue(any(r.split("\t")[:2] == ["hostapd_build", "tools/build/hostapd_build.py"]
                            for r in rows))


if __name__ == "__main__":
    unittest.main()
