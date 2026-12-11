"""tools/build/v6_image_audit.py - the audit reads what the build wrote.

The venue is synthetic: a tiny manifest, a Kconfig file, a package index, a
licence table, a profiles.json and a stub unsquashfs that emits a fixed
listing and creates the listed regular files. What is proved is the audit's
contract: the same inputs give the same bytes, an input that is not there is
refused rather than invented, a partial extraction is refused file by file,
two documents differ exactly where their entries differ, and an image
directory that is not one coherent build is named as such.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import v6_image_audit as audit  # noqa: E402

CONFIG = (
    "# Automatically generated file; DO NOT EDIT.\n"
    "CONFIG_FOO=y\n"
    '# CONFIG_BAR is not set\n'
    'CONFIG_BAZ="qux"\n'
)

STUB = """#!/usr/bin/env python3
import pathlib
import sys

here = pathlib.Path(__file__).resolve().parent / "fixture"
if sys.argv[1] == "-ll":
    sys.stdout.write((here / "list.txt").read_text())
    raise SystemExit(0)
if sys.argv[1] == "-no-progress":
    dest = pathlib.Path(sys.argv[3])
    for line in (here / "tree.tsv").read_text().splitlines():
        kind, name, value = line.split("\\t")
        path = dest / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if kind == "F":
            path.write_text(value)
        else:
            path.symlink_to(value)
    raise SystemExit(0)
raise SystemExit(1)
"""


def _write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


class Venue:
    def __init__(self, base: Path):
        self.base = base
        self.image = base / "image"
        self.image.mkdir(parents=True)
        self.manifest = self.image / "openwrt-test-target-router.manifest"
        self.config = self.image / "kernel.config"
        self.release = self.image / "kernel.release"
        self.packages = self.image / "packages"
        self.licenses = self.image / "licenses"
        self.out = base / "audit.json"

    def packages_index(self, packages: dict[str, str]) -> None:
        _write(self.packages / "index.json",
               json.dumps({"version": 2, "architecture": "test", "packages": packages}))


class AuditTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.env_path = os.environ.get("PATH")
        self.addCleanup(self._restore_path)

    def _restore_path(self):
        if self.env_path is None:
            os.environ.pop("PATH", None)
        else:
            os.environ["PATH"] = self.env_path

    def venue(self, name: str = "venue", packages: list[tuple[str, str]] | None = None,
              order: int = 1) -> Venue:
        venue = Venue(self.base / name)
        packages = packages or [("alpha", "1.0-r1"), ("beta", "2.0-r2"),
                                ("gamma", "3.0-r1")]
        if order < 0:
            packages = list(reversed(packages))
        _write(venue.manifest, "".join("%s - %s\n" % row for row in packages))
        config = CONFIG.splitlines(keepends=True)
        if order < 0:
            config = ["# another comment\n"] + list(reversed(config))
        _write(venue.config, "".join(config))
        _write(venue.release, "6.18.44\n")
        return venue

    def add_profiles(self, venue: Venue, images: list[dict] | None = None,
                     profiles: dict | None = None) -> None:
        data = {
            "target": "test",
            "version_code": "test",
            "profiles": profiles or {"router": {
                "image_prefix": "openwrt-test-target-router",
                "images": images or [],
            }},
        }
        _write(venue.image / "profiles.json", json.dumps(data))

    def add_rootfs(self, venue: Venue, files: dict[str, str] | None = None,
                   omitted: set[str] | None = None) -> None:
        """A stub unsquashfs first on PATH: -ll lists, -d creates the files."""
        files = {"bin/busybox": "hello"} if files is None else dict(files)
        omitted = omitted or set()
        stub = venue.base / "stub"
        fixture = stub / "fixture"
        lines = [
            "drwxr-xr-x root/root               274 2026-09-09 23:04 squashfs-root\n",
            "drwxrwxr-x root/root               766 2026-09-09 23:04 squashfs-root/bin\n",
            "lrwxrwxrwx root/root                 7 2026-09-09 23:04 "
            "squashfs-root/bin/ash -> busybox\n",
        ]
        for name, content in sorted(files.items()):
            lines.append(
                "-rwxr-xr-x root/root %16d 2026-09-09 23:04 squashfs-root/%s\n"
                % (len(content.encode("utf-8")), name)
            )
        lines += [
            "drwxr-xr-x root/root                40 2026-09-09 23:04 squashfs-root/dev\n",
            "crw------- root/root             5,  1 2026-09-09 23:04 "
            "squashfs-root/dev/console\n",
        ]
        _write(fixture / "list.txt", "".join(lines))
        tree = [f"F\t{name}\t{content}" for name, content in files.items()
                if name not in omitted]
        tree.append("L\tbin/ash\tbusybox")
        _write(fixture / "tree.tsv", "\n".join(tree) + "\n")
        script = stub / "unsquashfs"
        _write(script, STUB)
        script.chmod(0o755)
        os.environ["PATH"] = str(stub) + os.pathsep + (self.env_path or "")
        _write(venue.image / "rootfs_b.img", "a synthetic squashfs image\n")

    def run_audit(self, *argv: str) -> tuple[int, str, str]:
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = audit.main(list(argv))
        return code, stdout.getvalue(), stderr.getvalue()

    def list_argv(self, venue: Venue) -> list[str]:
        return ["--list", "--image-dir", str(venue.image),
                "--manifest", str(venue.manifest), "--out", str(venue.out)]

    def document(self, venue: Venue) -> dict:
        return json.loads(venue.out.read_text(encoding="utf-8"))

    def test_the_content_list_and_its_digest_are_stable_across_runs_and_input_order(self):
        first = self.venue("first")
        second = self.venue("second", order=-1)
        self.add_rootfs(first)
        self.add_rootfs(second)
        self.add_profiles(first)
        self.add_profiles(second)

        code, _, error = self.run_audit(*self.list_argv(first))
        self.assertEqual(code, 0, error)
        code, _, error = self.run_audit(*self.list_argv(second))
        self.assertEqual(code, 0, error)
        self.assertEqual(first.out.read_bytes(), second.out.read_bytes())

        rerun = first.base / "rerun.json"
        code, _, error = self.run_audit(*self.list_argv(first)[:-1], str(rerun))
        self.assertEqual(code, 0, error)
        self.assertEqual(first.out.read_bytes(), rerun.read_bytes())

        listing = self.document(first)["sections"]["list"]
        self.assertEqual([entry["name"] for entry in listing["packages"]["entries"]],
                         ["alpha", "beta", "gamma"])
        self.assertEqual(listing["kernel"]["release"], "6.18.44")
        self.assertEqual(listing["rootfs"]["status"], "ok")
        self.assertNotIn("digests", listing["rootfs"])

        kernel = self.document(first)["sections"]["list"]["kernel"]["config_sha256"]
        config_doc = first.base / "config.json"
        code, _, error = self.run_audit(
            "--kernel-config", "--kernel-config-file", str(first.config),
            "--out", str(config_doc))
        self.assertEqual(code, 0, error)
        section = json.loads(config_doc.read_text(encoding="utf-8"))["sections"]["kernel-config"]
        self.assertEqual(section["digest"], kernel)
        self.assertEqual(section["symbols"]["CONFIG_BAR"], "n")
        self.assertEqual(section["symbols"]["CONFIG_BAZ"], '"qux"')

    def test_a_missing_manifest_is_named_and_non_zero(self):
        venue = self.venue()
        self.add_rootfs(venue)
        self.add_profiles(venue)
        venue.manifest.unlink()
        code, _, error = self.run_audit(*self.list_argv(venue))
        self.assertEqual(code, 2, error)
        self.assertIn("manifest", error)
        self.assertTrue(venue.out.is_file(), "the report is still written")
        listing = self.document(venue)["sections"]["list"]
        self.assertEqual(listing["packages"]["status"], "missing")
        self.assertEqual(listing["rootfs"]["status"], "ok")

    def test_a_list_audit_without_a_rootfs_is_refused(self):
        venue = self.venue()
        self.add_profiles(venue)
        code, _, error = self.run_audit(*self.list_argv(venue))
        self.assertEqual(code, 2, error)
        self.assertIn("no rootfs image; pass --rootfs", error)
        listing = self.document(venue)["sections"]["list"]
        self.assertEqual(listing["rootfs"]["status"], "missing")
        self.assertEqual(listing["rootfs"]["count"], 0)

    def test_a_list_audit_without_profiles_json_is_refused(self):
        venue = self.venue()
        self.add_rootfs(venue)
        code, _, error = self.run_audit(*self.list_argv(venue))
        self.assertEqual(code, 2, error)
        self.assertIn("profiles.json does not exist in", error)
        self.assertEqual(self.document(venue)["sections"]["list"]["build"]["status"],
                         "partial")

    def test_kernel_inputs_default_to_the_image_directory_and_build_root_overrides(self):
        venue = self.venue()
        self.add_rootfs(venue)
        self.add_profiles(venue)
        code, _, error = self.run_audit(
            "--list", "--image-dir", str(venue.image), "--out", str(venue.out))
        self.assertEqual(code, 0, error)
        self.assertEqual(
            self.document(venue)["sections"]["list"]["kernel"]["release"], "6.18.44")

        other = venue.base / "other"
        _write(other / "kernel.config", CONFIG.replace("CONFIG_FOO=y", "CONFIG_FOO=m"))
        _write(other / "kernel.release", "9.9.9\n")
        code, _, error = self.run_audit(
            "--list", "--image-dir", str(venue.image), "--build-root", str(other),
            "--out", str(venue.out))
        self.assertEqual(code, 0, error)
        self.assertEqual(
            self.document(venue)["sections"]["list"]["kernel"]["release"], "9.9.9")

    def test_a_listed_file_that_was_not_extracted_is_refused(self):
        venue = self.venue()
        self.add_profiles(venue)
        self.add_rootfs(venue, files={"bin/busybox": "hello", "bin/lost": "gone"},
                        omitted={"bin/lost"})
        code, _, error = self.run_audit(*self.list_argv(venue))
        self.assertEqual(code, 2, error)
        self.assertIn("2 regular file(s) in the listing", error)
        self.assertIn("1 without a digest", error)
        self.assertIn("first: bin/lost", error)
        rootfs = self.document(venue)["sections"]["list"]["rootfs"]
        self.assertEqual(rootfs["status"], "unreadable")
        self.assertEqual(rootfs["image"]["sha256"],
                         hashlib.sha256(b"a synthetic squashfs image\n").hexdigest())

    def test_the_digest_coverage_check_names_the_first_missing_path(self):
        entries = [
            {"path": "bin/ok", "type": "file", "size": 1, "sha256": "a" * 64},
            {"path": "bin/lost", "type": "file", "size": 4},
        ]
        with self.assertRaises(audit.AuditError) as caught:
            audit.require_digests(entries, Path("image.img"))
        text = str(caught.exception)
        self.assertIn("2 regular file(s) in the listing", text)
        self.assertIn("1 without a digest", text)
        self.assertIn("bin/lost", text)

    def test_packages_lists_built_packages_that_are_not_in_the_image(self):
        venue = self.venue()
        venue.packages_index({"alpha": "1.0-r1", "beta": "2.0-r2", "extra": "9.9-r1"})
        code, _, error = self.run_audit(
            "--packages", "--image-dir", str(venue.image),
            "--manifest", str(venue.manifest), "--out", str(venue.out))
        self.assertEqual(code, 0, error)
        section = self.document(venue)["sections"]["packages"]
        self.assertEqual(section["built_not_in_image"], ["extra"])
        self.assertEqual(section["image_count"], 3)
        self.assertEqual(section["built_count"], 3)

    def test_compare_reports_exactly_the_changed_entries(self):
        before = self.venue("before")
        after = self.venue("after", packages=[("alpha", "1.0-r1"),
                                              ("beta", "2.0-r3"),
                                              ("delta", "4.0-r1")])
        self.add_rootfs(before)
        self.add_rootfs(after)
        self.add_profiles(before)
        self.add_profiles(after)
        for venue in (before, after):
            code, _, error = self.run_audit(*self.list_argv(venue))
            self.assertEqual(code, 0, error)
            second = venue.base / "copy.json"
            code, _, error = self.run_audit(*self.list_argv(venue)[:-1], str(second))
            self.assertEqual(code, 0, error)
            self.assertEqual(venue.out.read_bytes(), second.read_bytes())

        code, output, error = self.run_audit(
            "--compare", str(before.out), str(after.out))
        self.assertEqual(code, 1, error)
        self.assertEqual(output.splitlines(), [
            "~ list.packages.entries.beta.version: 2.0-r2 -> 2.0-r3",
            "+ list.packages.entries.delta version=4.0-r1",
            "- list.packages.entries.gamma version=3.0-r1",
        ])
        code, output, _ = self.run_audit(
            "--compare", str(before.out), str(before.out))
        self.assertEqual(code, 0)
        self.assertEqual(output, "")

    def test_compare_reports_a_kernel_symbol_alone(self):
        before = self.venue("k-before")
        after = self.venue("k-after")
        _write(after.config, CONFIG.replace("CONFIG_FOO=y", "CONFIG_FOO=m"))
        for venue in (before, after):
            code, _, error = self.run_audit(
                "--kernel-config", "--kernel-config-file", str(venue.config),
                "--out", str(venue.out))
            self.assertEqual(code, 0, error)
        code, output, error = self.run_audit(
            "--compare", str(before.out), str(after.out))
        self.assertEqual(code, 1, error)
        self.assertEqual(output.splitlines(),
                         ["~ kernel-config.symbols.CONFIG_FOO: y -> m"])

    def license_venue(self) -> Venue:
        venue = self.venue()
        _write(venue.licenses / "alpha.licenses.manifest",
               "package\tlicense\tfile\nalpha\tMIT\tLICENSE\n")
        _write(venue.licenses / "beta" / "licenses.manifest",
               "package\tlicense\tfile\nbeta\tGPL-2.0\tCOPYING\n")
        return venue

    def test_a_package_without_an_entry_is_listed_and_fails_require_licenses(self):
        venue = self.license_venue()
        argv = ["--licenses", "--image-dir", str(venue.image),
                "--manifest", str(venue.manifest), "--out", str(venue.out)]
        code, _, error = self.run_audit(*argv)
        self.assertEqual(code, 0, error)
        section = self.document(venue)["sections"]["licenses"]
        self.assertEqual(section["missing"], ["gamma"])
        self.assertEqual(section["with_entry"], 2)
        self.assertEqual(section["without_entry"], 1)
        rows = {row["name"]: row for row in section["entries"]}
        self.assertEqual(rows["alpha"]["licenses"], ["MIT"])
        self.assertEqual(rows["alpha"]["files"], ["LICENSE"])
        self.assertEqual(rows["beta"]["licenses"], ["GPL-2.0"])

        code, _, _ = self.run_audit(*(argv + ["--require-licenses"]))
        self.assertEqual(code, 1)

    def test_a_missing_licence_directory_fails_closed_and_is_named(self):
        venue = self.venue()
        code, _, error = self.run_audit(
            "--licenses", "--image-dir", str(venue.image),
            "--manifest", str(venue.manifest),
            "--licenses-dir", str(venue.base / "none"),
            "--require-licenses", "--out", str(venue.out))
        self.assertEqual(code, 2, error)
        self.assertIn("licences directory does not exist", error)

    def test_a_licence_row_for_another_package_is_refused(self):
        venue = self.license_venue()
        _write(venue.licenses / "alpha.licenses.manifest",
               "package\tlicense\tfile\nbeta\tMIT\tLICENSE\n")
        code, _, error = self.run_audit(
            "--licenses", "--image-dir", str(venue.image),
            "--manifest", str(venue.manifest), "--out", str(venue.out))
        self.assertEqual(code, 2, error)
        self.assertIn("file is for", error)

    def test_the_combined_licence_table_is_read(self):
        venue = self.venue()
        _write(venue.licenses / "licenses.manifest",
               "package\tlicense\tfile\n"
               "alpha\tMIT\tLICENSE\n"
               "beta\tGPL-2.0\tCOPYING\n"
               "beta\tGPL-2.0\tREADME\n"
               "gamma\tBSD-3-Clause\t-\n")
        code, _, error = self.run_audit(
            "--licenses", "--image-dir", str(venue.image),
            "--manifest", str(venue.manifest), "--out", str(venue.out))
        self.assertEqual(code, 0, error)
        section = self.document(venue)["sections"]["licenses"]
        rows = {row["name"]: row for row in section["entries"]}
        self.assertEqual(rows["beta"]["files"], ["COPYING", "README"])
        self.assertEqual(rows["gamma"]["licenses"], ["BSD-3-Clause"])
        self.assertEqual(section["missing"], [])

    def test_a_profile_that_profiles_json_does_not_list_is_refused(self):
        venue = self.venue()
        _write(venue.image / "profiles.json",
               json.dumps({"profiles": {"other": {"image_prefix": "x", "images": []}}}))
        code, _, error = self.run_audit(
            "--packages", "--image-dir", str(venue.image),
            "--manifest", str(venue.manifest), "--out", str(venue.out))
        self.assertEqual(code, 2, error)
        self.assertIn("does not list the audited profile 'router'", error)

    def test_a_declared_image_must_exist_with_the_recorded_hash(self):
        venue = self.venue()
        name = "openwrt-test-target-router-squashfs-rootfs_b.img"
        _write(venue.image / name, "content")
        good = hashlib.sha256(b"content").hexdigest()
        argv = ["--packages", "--image-dir", str(venue.image),
                "--manifest", str(venue.manifest), "--out", str(venue.out)]

        _write(venue.image / "profiles.json", json.dumps({
            "profiles": {"router": {"image_prefix": "openwrt-test-target-router",
                                    "images": [{"name": name, "type": "rootfs_b",
                                                "sha256": "0" * 64}]}}}))
        code, _, error = self.run_audit(*argv)
        self.assertEqual(code, 2, error)
        self.assertIn(name, error)
        self.assertIn("sha256", error)

        _write(venue.image / "profiles.json", json.dumps({
            "profiles": {"router": {"image_prefix": "openwrt-test-target-router",
                                    "images": [{"name": name, "type": "rootfs_b",
                                                "sha256": good}]}}}))
        code, _, error = self.run_audit(*argv)
        self.assertEqual(code, 0, error)

        _write(venue.image / "profiles.json", json.dumps({
            "profiles": {"router": {"image_prefix": "openwrt-test-target-router",
                                    "images": [{"name": "missing.img", "type": "rootfs_b",
                                                "sha256": good}]}}}))
        code, _, error = self.run_audit(*argv)
        self.assertEqual(code, 2, error)
        self.assertIn("missing.img", error)
        self.assertIn("does not exist", error)

    def test_the_rootfs_file_list_and_per_file_digests(self):
        venue = self.venue()
        self.add_rootfs(venue)
        self.add_profiles(venue)
        code, _, error = self.run_audit(*self.list_argv(venue))
        self.assertEqual(code, 0, error)
        rootfs = self.document(venue)["sections"]["list"]["rootfs"]
        self.assertEqual(rootfs["status"], "ok")
        self.assertEqual([entry["path"] for entry in rootfs["entries"]],
                         ["bin", "bin/ash", "bin/busybox", "dev", "dev/console"])
        rows = {entry["path"]: entry for entry in rootfs["entries"]}
        self.assertEqual(rows["bin/ash"]["link"], "busybox")
        self.assertEqual(rows["bin/busybox"]["size"], 5)
        self.assertEqual(rows["dev/console"]["type"], "char")
        self.assertEqual(rows["dev/console"]["size"], 0)
        self.assertEqual(rows["bin/busybox"]["sha256"],
                         hashlib.sha256(b"hello").hexdigest())
        self.assertEqual(rootfs["image"]["sha256"],
                         hashlib.sha256(b"a synthetic squashfs image\n").hexdigest())
        self.assertNotIn("digests", rootfs)


if __name__ == "__main__":
    unittest.main()
