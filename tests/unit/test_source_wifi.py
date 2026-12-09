"""Host regressions for tracked source-built WiFi building blocks."""
from __future__ import annotations

import csv
import hashlib
import io
import re
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import wifi_module_build as wmb  # noqa: E402

PATCH = ROOT / "patches" / "kernel" / "0001-mt76-mt7996-drop-global-beacon-gcd.patch"
EEPROM_PATCH = ROOT / "patches" / "wifi" / "0001-mt76-mt7996-eeprom-source-log.patch"
TOOL = ROOT / "tools" / "build" / "wifi_module_build.py"
BASELINE = ROOT / "packages" / "package-baseline.tsv"
TOOLS = ROOT / "tools" / "TOOLS.tsv"
SOURCES = ROOT / "sources.lock"
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")


def make_init_c(global_gcd: int = 2, per_radio_gcd: int = 1, adhoc: bool = True) -> str:
    global_line = "\t.beacon_int_min_gcd = 100,\n"
    return (
        "// SPDX-License-Identifier: ISC\n"
        "static const struct ieee80211_iface_limit if_limits_global = {\n"
        + ("\t.types = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_ADHOC),\n" if adhoc else "")
        + "};\n\n"
        "static const struct ieee80211_iface_combination if_comb_global = {\n"
        "\t.limits = &if_limits_global,\n"
        + (global_line if global_gcd >= 1 else "")
        + "};\n\n"
        "static const struct ieee80211_iface_combination if_comb_global_7992 = {\n"
        "\t.limits = &if_limits_global,\n"
        + (global_line if global_gcd >= 2 else "")
        + "};\n\n"
        "static const struct ieee80211_iface_combination if_comb = {\n"
        "\t.limits = if_limits,\n"
        + (global_line if per_radio_gcd else "")
        + "};\n"
    )


class E13PatchTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.patch = PATCH.read_text(encoding="utf-8")

    def test_patch_is_deletion_only_and_has_provenance(self):
        removed, added = wmb.parse_patch(self.patch)
        self.assertEqual(len(removed), 2)
        self.assertEqual(added, [])
        self.assertTrue(all(line == wmb.GCD_LINE for line in removed))
        self.assertEqual(self.patch.count("-\t.beacon_int_min_gcd = 100,"), 2)
        self.assertIn("https://git.kernel.org", self.patch)
        self.assertIn("v6.18.44", self.patch)
        self.assertNotIn("+", "".join(line[1:] for line in self.patch.splitlines() if line.startswith("+") and not line.startswith("+++")))
        for token in ("if_comb_global", "if_comb_global_7992", "ADHOC", "if_comb"):
            self.assertIn(token, self.patch)

    def test_patch_removes_two_global_lines_and_preserves_others(self):
        original = make_init_c()
        patched = wmb.apply_text_patch(original, self.patch)
        self.assertEqual(original.count(wmb.GCD_LINE), 3)
        self.assertEqual(patched.count(wmb.GCD_LINE), 1)
        self.assertIn("BIT(NL80211_IFTYPE_ADHOC)", patched)
        self.assertIn("if_limits_global", patched)
        self.assertIn("if_comb = {", patched)
        self.assertIn("if_comb_global = {", patched)
        self.assertIn("if_comb_global_7992 = {", patched)
        self.assertEqual(original.replace(wmb.GCD_LINE, "", 2), patched)

    def test_patch_is_idempotent_and_fails_closed_on_bad_source(self):
        patched = wmb.apply_text_patch(make_init_c(), self.patch)
        self.assertTrue(wmb.patch_is_already_applied(patched))
        with self.assertRaises(wmb.BuildError):
            wmb.apply_text_patch(make_init_c(global_gcd=1), self.patch)
        with self.assertRaises(wmb.BuildError):
            wmb.apply_text_patch(make_init_c(per_radio_gcd=0), self.patch)
        with self.assertRaises(wmb.BuildError):
            wmb.apply_text_patch(make_init_c(adhoc=False), self.patch)

    def test_patch_matches_authoritative_61844_source_shape(self):
        source = (
            "static const struct ieee80211_iface_limit if_limits_global = {\n"
            "\t.types = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_ADHOC),\n};\n"
            "static const struct ieee80211_iface_combination if_comb_global = {\n"
            "\t.beacon_int_min_gcd = 100,\n};\n"
            "static const struct ieee80211_iface_combination if_comb_global_7992 = {\n"
            "\t.beacon_int_min_gcd = 100,\n};\n"
            "static const struct ieee80211_iface_limit if_limits[] = {\n};\n"
            "static const struct ieee80211_iface_combination if_comb = {\n"
            "\t.beacon_int_min_gcd = 100,\n};\n"
        )
        patched = wmb.apply_text_patch(source, self.patch)
        self.assertEqual(patched.count(wmb.GCD_LINE), 1)
        self.assertIn("BIT(NL80211_IFTYPE_ADHOC)", patched)


def stage_preimage(src: Path, init_base: str) -> None:
    """Write init.c as the E13 test's own text followed by the lines the
    EEPROM log patch expects of init.c, and the patch's other files as the
    tool's selftest rebuilds them: a tree both patches are judged against."""
    for rel, text in wmb.patch_preimage(EEPROM_PATCH.read_text(encoding="utf-8")).items():
        (src / rel).parent.mkdir(parents=True, exist_ok=True)
        if rel == wmb.INIT_REL:
            text = init_base + chr(10) + text
        (src / rel).write_text(text, encoding="utf-8", newline="")


class EepromLogPatchTests(unittest.TestCase):
    """The second edit the module stack carries (2026-12-03): one line each
    from eeprom.c and init.c naming the EEPROM the radio runs and why."""

    @classmethod
    def setUpClass(cls):
        cls.patch = EEPROM_PATCH.read_text(encoding="utf-8")
        cls.files = wmb.patch_preimage(cls.patch)

    def test_the_patch_touches_the_two_driver_files_and_adds_the_log_lines(self):
        self.assertEqual(
            sorted(name.name for name in self.files),
            ["eeprom.c", "init.c"])
        added = "".join(line[1:] for line in self.patch.splitlines(True)
                        if line.startswith("+"))
        for token in wmb.EEPROM_PATCH_FILES.values():
            self.assertIn(token, added)
        # a patches/wifi file: the kernel Image's series is untouched
        self.assertEqual(EEPROM_PATCH.parent.name, "wifi")
        self.assertFalse((ROOT / "patches" / "kernel" / EEPROM_PATCH.name).exists())

    def test_it_applies_to_its_own_preimage_and_then_is_already_there(self):
        with tempfile.TemporaryDirectory() as td:
            tree = Path(td) / "tree"
            for rel, text in self.files.items():
                (tree / rel).parent.mkdir(parents=True, exist_ok=True)
                (tree / rel).write_text(text, encoding="utf-8", newline="")
            self.assertEqual(wmb.git_patch_state(tree, EEPROM_PATCH), "applies")
            self.assertEqual(wmb.apply_git_patch(tree, EEPROM_PATCH), "applied")
            self.assertEqual(wmb.apply_git_patch(tree, EEPROM_PATCH), "already-applied")
            # a tree it was not written against fails closed
            (tree / next(iter(self.files))).write_text("int other;" + chr(10), encoding="utf-8")
            with self.assertRaises(wmb.BuildError):
                wmb.git_patch_state(tree, EEPROM_PATCH)


class ToolTests(unittest.TestCase):
    def test_help(self):
        proc = subprocess.run(
            [sys.executable, str(TOOL), "--help"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        for flag in ("--src", "--build", "--dry-run", "--check", "--kernel-archive", "--selftest"):
            self.assertIn(flag, proc.stdout)
        self.assertIn("CROSS_COMPILE", proc.stdout)

    def test_selftest_and_source_pin_helper(self):
        pin = wmb.source_pin()
        self.assertEqual(pin["name"], "linux-6.18.44")
        self.assertEqual(pin["sha256"], wmb.KERNEL_PIN)
        self.assertRegex(pin["sha256"], SHA256_RE)
        with tempfile.TemporaryDirectory() as td:
            archive = Path(td) / "linux-6.18.44.tar.xz"
            archive.write_bytes(b"pinned-kernel-source")
            expected = hashlib.sha256(archive.read_bytes()).hexdigest()
            self.assertEqual(wmb.verify_archive(archive, expected), expected)
            self.assertEqual(
                wmb.main(["--selftest", "--src", str(ROOT), "--build", str(ROOT)]),
                0,
            )
            with self.assertRaises(wmb.BuildError):
                wmb.verify_archive(archive, "0" * 64)

    def test_dry_run_and_check_are_read_only(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            src = tmp / "src"
            build = tmp / "build"
            out = ROOT / "_local" / "build" / "source-built-wifi" / "test-out"
            init = src / wmb.INIT_REL
            init.parent.mkdir(parents=True)
            stage_preimage(src, make_init_c())
            (src / "Makefile").write_text("# Linux 6.18.44 Makefile\n", encoding="utf-8")
            build.mkdir()
            (build / "Makefile").write_text("# prepared O= tree\n", encoding="utf-8")
            (build / ".config").write_text("CONFIG_MT7996E=m\n", encoding="utf-8")
            fresh = tmp / "fresh"
            args = [
                "--src", str(src), "--build", str(build),
                "--disposable-source-root", str(fresh),
                "--out", str(out), "--dry-run",
            ]
            buffer = io.StringIO()
            with redirect_stdout(buffer):
                code = wmb.main(args)
            self.assertEqual(code, 0)
            output = buffer.getvalue()
            self.assertIn("dry-run OK", output)
            # the make goal is the kernel's own `modules` (the plan prints the
            # command as a list; a path may hold a space, so no split)
            self.assertIn("'modules']", output)
            # an external M= build is not the kernel's own build: no intree=Y,
            # and loading it taints the kernel (2026-12-03)
            self.assertNotIn("M=drivers", output)
            self.assertIn("patch_state=would-apply", output)
            self.assertIn("eeprom_patch_state=applies", output)
            self.assertFalse(fresh.exists())
            self.assertFalse(out.exists())
            self.assertEqual(init.read_text(encoding="utf-8").startswith(make_init_c()), True)
            buffer = io.StringIO()
            with redirect_stdout(buffer):
                code = wmb.main([
                    "--src", str(src), "--build", str(build),
                    "--disposable-source-root", str(fresh),
                    "--out", str(out), "--check",
                ])
            self.assertEqual(code, 0)
            self.assertIn("check OK", buffer.getvalue())
            self.assertFalse(fresh.exists())
            self.assertFalse(out.exists())

    def test_dry_run_requires_disposable_root_and_local_output(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            src = tmp / "src"
            build = tmp / "build"
            init = src / wmb.INIT_REL
            init.parent.mkdir(parents=True)
            init.write_text(make_init_c(), encoding="utf-8")
            (src / "Makefile").write_text("# Linux\n", encoding="utf-8")
            build.mkdir()
            (build / "Makefile").write_text("# O=\n", encoding="utf-8")
            (build / ".config").write_text("CONFIG_MT7996E=m\n", encoding="utf-8")
            base = ["--src", str(src), "--build", str(build), "--dry-run"]
            with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                self.assertEqual(wmb.main(base), 2)
                self.assertEqual(wmb.main(base + ["--disposable-source-root", str(tmp / "fresh"), "--out", str(tmp / "out")]), 2)

    def test_dry_run_accepts_already_patched_source(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            src = tmp / "src"
            build = tmp / "build"
            init = src / wmb.INIT_REL
            init.parent.mkdir(parents=True)
            patched = wmb.apply_text_patch(make_init_c(), PATCH.read_text(encoding="utf-8"))
            stage_preimage(src, patched)
            (src / "Makefile").write_text("# Linux\n", encoding="utf-8")
            build.mkdir()
            (build / "Makefile").write_text("# O=\n", encoding="utf-8")
            (build / ".config").write_text("CONFIG_MT7996E=m\n", encoding="utf-8")
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = wmb.main([
                    "--src", str(src), "--build", str(build),
                    "--disposable-source-root", str(tmp / "fresh"),
                    "--out", str(ROOT / "_local" / "build" / "source-built-wifi" / "patched-out"),
                    "--dry-run",
                ])
            self.assertEqual(code, 0)
            self.assertIn("patch_state=already-applied", buf.getvalue())


class RegistryTests(unittest.TestCase):
    def test_sources_lock_rows(self):
        with SOURCES.open(encoding="utf-8", newline="") as handle:
            rows = list(csv.DictReader(handle, delimiter="\t"))
        self.assertEqual(
            list(rows[0].keys()),
            ["name", "url", "ref", "sha256", "license", "notes"],
        )
        for row in rows:
            self.assertRegex(row["sha256"], SHA256_RE)
            self.assertTrue(row["url"].startswith("https://"))
            self.assertNotEqual(row["ref"].lower(), "latest")
        pins = {row["name"]: row for row in rows}
        self.assertEqual(
            pins["linux-6.18.44"]["sha256"],
            wmb.KERNEL_PIN,
        )
        expected = {
            "hostapd-2.12": "f43502561c28ba47ab77e18e1a973d07361c68cc8b14178e619bd5796b70eabd",
            "dnsmasq-2.93": "0c00d4e5c97c8306e5fb932b348b34269c9c29a0e7df0e8e82958b407092bc19",
            "nftables-1.1.7": "a6fbf060d8d4fff001517a2b94f356bb4366bfbf0ba366366f9d27cc38caa58f",
        }
        for name, digest in expected.items():
            self.assertIn(name, pins)
            self.assertEqual(pins[name]["sha256"], digest)
            self.assertEqual(pins[name]["ref"], name.rsplit("-", 1)[1])
            self.assertIn("pinned-source only", pins[name]["notes"])

    def test_baseline_status_matches_what_was_built(self):
        # 2026-11-11: hostapd and nftables were built from the pins and shipped
        # in the alpha.13-dev image; dnsmasq was built once but is not shipped.
        # The point of this test is that the table cannot claim more than the
        # tree can back up, so the assertions are per package.
        with BASELINE.open(encoding="utf-8", newline="") as handle:
            rows = {row["name"]: row for row in csv.DictReader(handle, delimiter="\t")}
        for name, version in (("hostapd", "2.12"), ("nftables", "1.1.7")):
            self.assertEqual(rows[name]["status"], "built", name)
            self.assertEqual(rows[name]["version_or_pin"], version)
            self.assertEqual(rows[name]["source"], "sources.lock")
            self.assertIn("shipped in the alpha.13-dev image", rows[name]["notes"])
            self.assertRegex(rows[name]["notes"], r"sha256 [0-9a-f]{8}")
        self.assertEqual(rows["dnsmasq"]["status"], "pinned-source")
        self.assertEqual(rows["dnsmasq"]["version_or_pin"], "2.93")
        self.assertIn("not shipped", rows["dnsmasq"]["notes"])

    def test_tool_registration(self):
        with TOOLS.open(encoding="utf-8", newline="") as handle:
            reader = csv.DictReader(handle, delimiter="\t")
            self.assertEqual(
                reader.fieldnames,
                ["name", "path", "purpose", "status", "entrypoint", "test", "consumer", "notes"],
            )
            rows = {row["name"]: row for row in reader}
        tool = rows["wifi_module_build"]
        self.assertEqual(tool["path"], "tools/build/wifi_module_build.py")
        self.assertEqual(tool["status"], "active")
        self.assertEqual(tool["consumer"], "parent")
        self.assertIn("test_source_wifi.py", tool["test"])
        self.assertIn("issue=source-built-wifi", tool["notes"])


if __name__ == "__main__":
    unittest.main()
