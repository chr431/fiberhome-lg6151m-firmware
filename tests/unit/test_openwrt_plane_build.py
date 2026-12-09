"""Host-side contract for the ADR-0024 compatibility-plane build.

The build itself runs on WSL/Linux with the pinned musl cross toolchain
(measured 2026-11-18, docs/investigations/openwrt-plane-host-build.md). The
properties a reviewer cannot re-derive from a diff are asserted here: the
four source pins are the ones sources.lock records, the script asserts the
fork tree agrees before it compiles, the staged manifest is parseable by the
supervisor's rules, and nothing in the tool touches a device or installs
itself into the image.
"""
from __future__ import annotations

import csv
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "build" / "openwrt_plane_build.sh"
SOURCES = ROOT / "sources.lock"
MANIFEST = ROOT / "rootfs" / "etc" / "v5" / "services" / "ubusd.svc"
TOOLS = ROOT / "tools" / "TOOLS.tsv"

# lock row -> (commit or version, tarball sha256)
PINS = {
    "libubox-1fe93d2f": ("1fe93d2fefb213ec987763e7e94ce5eaa757bfc3",
                         "27d830dabbfb05cb6371740eabfe586a818eece96205c8d6a8a3514eb538976b"),
    "ubus-24864e78": ("24864e7840b3a02a9ef76284a373f6b2f00b8a9b",
                      "227ea7f94126bd0dfc688b62575fd0270ca64f9e67413dccaf998e9c2664120c"),
    "uci-66127cd7": ("66127cd76c5d0bd46d5a90302cc6110f53a4e2f8",
                     "3c29f63e67c548e2662c77814e1c692cef99926ebe135fc6a185ca925d4b0abe"),
    "json-c-0.18": ("0.18",
                    "602cdefc1d2aab8318fc0814b7ce7d59e72514d4276ca3eff92f35f86cf1c160"),
}

MANIFEST_KEYS = {
    "name", "exec", "args", "respawn", "backoff_base_ms", "backoff_max_ms",
    "stable_ms", "stop_timeout_ms",
    "probe", "depends", "required",
}


def lock_rows() -> dict[str, list[str]]:
    out: dict[str, list[str]] = {}
    for line in SOURCES.read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or not line.strip():
            continue
        fields = line.split("\t")
        out[fields[0]] = fields
    return out


class PinTests(unittest.TestCase):
    def setUp(self) -> None:
        self.text = SCRIPT.read_text(encoding="utf-8")
        self.lock = lock_rows()

    def test_every_pin_is_a_lock_entry(self):
        for name, (ref, sha) in PINS.items():
            self.assertIn(name, self.lock, "sources.lock has no %s row" % name)
            fields = self.lock[name]
            self.assertEqual(len(fields), 6, "%s row is not six columns" % name)
            self.assertEqual(fields[2], ref, "%s ref drifted from the pin" % name)
            self.assertEqual(fields[3], sha, "%s sha256 drifted from the pin" % name)
            self.assertTrue(fields[1].startswith("https://"), name)
            self.assertTrue(fields[4], "%s carries no license" % name)

    def test_the_script_agrees_with_the_lock(self):
        by_name = {
            "LIBUBOX_PIN": "libubox-1fe93d2f",
            "UBUS_PIN": "ubus-24864e78",
            "UCI_PIN": "uci-66127cd7",
        }
        for var, row in by_name.items():
            ref = PINS[row][0]
            self.assertIn("%s=%s" % (var, ref), self.text,
                          "the script's %s is not the lock's ref" % var)
        for row in PINS:
            self.assertIn(PINS[row][1], self.text,
                          "the script does not pin %s's tarball sha256" % row)
        self.assertIn("JSONC_VER=0.18", self.text)
        self.assertIn("JSONC_HASH=" + PINS["json-c-0.18"][1], self.text)

    def test_the_script_refuses_a_fork_tree_that_disagrees(self):
        self.assertIn("assert_fork_pin package/libs/libubox", self.text)
        self.assertIn("assert_fork_pin package/system/ubus", self.text)
        self.assertIn("assert_fork_pin package/system/uci", self.text)
        self.assertIn("package/libs/libjson-c/Makefile", self.text)
        self.assertIn("die", self.text)

    def test_the_tarball_is_rehashed_before_any_compile(self):
        self.assertIn("sha256sum -c", self.text)
        self.assertIn("does not match its pin", self.text)

    def test_nothing_is_installed_and_no_device_is_touched(self):
        # /dev/null is a stdout redirect, not a device access; every other
        # /dev/* path would be a device the build has no business opening.
        self.assertIsNone(re.search(r"/dev/(?!null)", self.text),
                          "the build script opens a device node")
        for banned in ("mmcblk", "ubiattach", "scp ", "ssh ",
                       "/mnt/vendor", "mount "):
            self.assertNotIn(banned, self.text, "the build script names %r" % banned)
        self.assertIn("OUT=${OUT:?", self.text,
                      "OUT is required, so a build cannot write to a default place")


class StagedManifestTests(unittest.TestCase):
    def setUp(self) -> None:
        self.lines = MANIFEST.read_text(encoding="utf-8").splitlines()
        self.entries: dict[str, str] = {}
        for line in self.lines:
            text = line.strip()
            if not text or text.startswith("#"):
                continue
            self.assertIn("=", text, "not a key=value line: %r" % text)
            key, _, value = text.partition("=")
            self.entries[key.strip()] = value.strip()

    def test_it_parses_by_the_manifest_rules(self):
        self.assertTrue(set(self.entries) <= MANIFEST_KEYS,
                        set(self.entries) - MANIFEST_KEYS)
        for required in ("name", "exec", "args", "respawn", "required"):
            self.assertIn(required, self.entries)
        self.assertRegex(self.entries["name"], r"^[a-z0-9_.-]+$")
        self.assertTrue(self.entries["exec"].startswith("/"))
        self.assertIn(self.entries["respawn"],
                      {"always", "on-failure", "never"})

    def test_every_value_fits_the_parser_limit(self):
        for key, value in self.entries.items():
            self.assertLess(len(value), 128, "%s is %d bytes" % (key, len(value)))
            if key == "args":
                for token in value.split():
                    self.assertLess(len(token), 128, token)

    def test_it_is_shipped(self):
        self.assertTrue(MANIFEST.is_file())
        self.assertFalse((ROOT / "configs" / "plane" / "ubusd.svc").exists(),
                         "the staged copy is retired once the manifest ships")

    def test_the_build_does_not_stage_a_second_manifest(self):
        # The manifest is tracked source under rootfs/; the staged tree is
        # binaries only, so there is exactly one copy in the repository.
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertNotIn("configs/plane", text)
        self.assertNotIn("$OUT/etc/v5/services", text)

    def test_the_compiled_socket_default_is_the_manifest_path(self):
        # ubusd creates the directory of its compile-time default even when
        # -s names another path; the image has no /var. The build patches the
        # default to /run/v5 and the manifest must name the same path, or the
        # daemon binds a socket its own clients do not use.
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('SET(UBUS_UNIX_SOCKET "/var/run/ubus/ubus.sock")', text,
                      "the patch must assert the upstream default first")
        patched = re.search(r"^UBUS_SOCKET=(\S+)$", text, re.MULTILINE)
        self.assertIsNotNone(patched, "the script names no patched socket path")
        self.assertEqual(self.entries["args"], "-s " + patched.group(1),
                         "the manifest and the compiled default disagree")

    def test_required_is_zero(self):
        self.assertEqual(self.entries["required"], "0",
                         "nothing that boots the box may depend on the plane")


class ToolRegistryTests(unittest.TestCase):
    def test_the_tool_is_registered_with_its_test(self):
        with TOOLS.open(encoding="utf-8", newline="") as fh:
            rows = {row["name"]: row for row in csv.DictReader(fh, delimiter="\t")}
        self.assertIn("openwrt_plane_build", rows)
        row = rows["openwrt_plane_build"]
        self.assertEqual(row["path"], "tools/build/openwrt_plane_build.sh")
        self.assertIn("test_openwrt_plane_build", row["test"])


if __name__ == "__main__":
    unittest.main()
