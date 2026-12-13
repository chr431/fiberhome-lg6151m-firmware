#!/usr/bin/env python3
"""Unit tests for tools/check/v6_pin_check.py."""
from __future__ import annotations

import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

BASE = "a40df9a5afb46716dea799acea69f17480df4d82"
DIGEST = "68e1be16009a98baf6577b8522f42cca5fe2fe8d7b189ee6eccf0833c1c131a3"
BASE_URL = ("https://codeload.github.com/13179415360/openwrt-mt6990-lg6851f"
            "/tar.gz/" + BASE)
PACKAGES = "8042af2ba8fa9a827734fe5484d5c114c11cf10e"
LUCI = "091aa6e870937e44f49c8f0a5e335cdfd4be555b"
ROUTING = "ea8633da9c461a9bdc62a0323439d31180762e03"

SOURCES = (
    "name\turl\tref\tsha256\tlicense\tnotes\n"
    "openwrt-upstream\t%s\t%s\t%s\tGPL-2.0\tcodeload tar.gz\n"
    "vendor-sign-tool\t%s\t%s\t%s\tNOASSERTION\tsubtree sign tool\n"
    "lua-5.4.9\thttps://www.lua.org/ftp/lua-5.4.9.tar.gz\t5.4.9\t%s\tMIT\tupstream tarball\n"
    % (BASE_URL, BASE, DIGEST, BASE_URL, BASE, DIGEST, "ab" * 32)
)


def feeds_text(packages: str = PACKAGES, luci: str = LUCI, routing: str = ROUTING,
               extra: str = "") -> str:
    return (
        "# The feeds the V6 tree builds.\n"
        "feed\turl\tcommit\n"
        "packages\thttps://git.openwrt.org/feed/packages.git\t%s\n"
        "luci\thttps://git.openwrt.org/project/luci.git\t%s\n"
        "routing\thttps://git.openwrt.org/feed/routing.git\t%s\n"
        "%s" % (packages, luci, routing, extra)
    )


TOOLCHAIN_DIR = "toolchain-aarch64_cortex-a55+neon-vfpv4_gcc-14.4.0_musl"
TOOLCHAIN_VERSIONS = {
    "v6-toolchain-dir": TOOLCHAIN_DIR,
    "v6-gcc": "14.4.0",
    "v6-binutils": "2.46.1",
    "v6-musl": "1.2.6",
}


def toolchain_text(omit: str = "") -> str:
    """A lock whose V6 identity rows are all present, or all but one."""
    rows = {name: version for name, version in TOOLCHAIN_VERSIONS.items() if name != omit}
    body = "".join("%s\t%s\tstaging_dir/%s\t-\tnote\n" % (name, version, TOOLCHAIN_DIR)
                   for name, version in rows.items())
    return ("name\tversion\tsource\tsha256\tnotes\n"
            "ubuntu\t24.04.5 LTS\tWSL2 Ubuntu-24.04\t-\thost build environment\n" + body)


def load_module():
    spec = importlib.util.spec_from_file_location(
        "v6_pin_check", ROOT / "tools" / "check" / "v6_pin_check.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class V6PinCheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_module()

    def venue(self, sources: str = SOURCES, feeds: str = feeds_text(),
              toolchain: str = toolchain_text()) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        (root / "openwrt").mkdir()
        (root / "sources.lock").write_text(sources, encoding="utf-8")
        (root / "openwrt" / "feeds.lock").write_text(feeds, encoding="utf-8")
        (root / "toolchain.lock").write_text(toolchain, encoding="utf-8")
        return root

    def run_check(self, root: Path) -> tuple[str, int]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = self.mod.check(root)
        return out.getvalue(), rc

    def refused(self, sources: str, feeds: str, *fragments: str) -> str:
        printed, rc = self.run_check(self.venue(sources, feeds))
        self.assertEqual(rc, 1, printed)
        for fragment in fragments:
            self.assertIn(fragment, printed)
        return printed

    def test_pinned_tree_passes(self) -> None:
        printed, rc = self.run_check(self.venue())
        self.assertEqual(rc, 0, printed)
        self.assertIn("OK (3 feeds", printed)
        self.assertIn(BASE, printed)

    def test_feed_commit_must_be_a_full_sha(self) -> None:
        cases = {
            "short": feeds_text(packages="8042af2"),
            "empty": feeds_text(luci=""),
            "uppercase": feeds_text(routing=ROUTING.upper()),
            "duplicate": feeds_text(extra="packages\thttps://git.openwrt.org/feed/packages.git\t%s\n"
                                          % PACKAGES),
            "unknown": feeds_text(extra="telephony\thttps://git.openwrt.org/feed/telephony.git\t%s\n"
                                         % PACKAGES),
            "missing": feeds_text(routing="").replace(
                "routing\thttps://git.openwrt.org/feed/routing.git\t\n", ""),
            "malformed": feeds_text(extra="packages\t%s\n" % PACKAGES),
            "no header": "packages\thttps://git.openwrt.org/feed/packages.git\t%s\n" % PACKAGES,
            "empty file": "",
        }
        for label, text in cases.items():
            with self.subTest(case=label):
                printed = self.refused(SOURCES, text, "openwrt/feeds.lock")
                self.assertIn("FAIL", printed)

    def test_sources_url_must_embed_the_pin(self) -> None:
        bare = SOURCES.replace(BASE_URL, "https://github.com/13179415360/openwrt-mt6990-lg6851f")
        cases = {
            "bare url": (bare, "does not embed the pinned commit"),
            "no sha256": (SOURCES.replace("\t%s\tGPL-2.0" % DIGEST, "\t\tGPL-2.0"),
                          "sha256 is missing"),
            "short sha256": (SOURCES.replace(DIGEST, DIGEST[:63]), "sha256 is not a 64-hex"),
            "short ref": (SOURCES.replace("\t%s\t%s\tGPL-2.0" % (BASE, DIGEST),
                                           "\ta40df9a\t%s\tGPL-2.0" % DIGEST),
                          "ref is not a full 40-hex"),
            "no base row": ("\n".join(line for line in SOURCES.splitlines()
                                     if not line.startswith("openwrt-upstream\t")) + "\n",
                            "the V6 base tree is unpinned"),
        }
        for label, (text, fragment) in cases.items():
            with self.subTest(case=label):
                self.refused(text, feeds_text(), "sources.lock", fragment)

    def test_rows_with_no_rule_are_not_judged(self) -> None:
        """A V5 row keeps its own checks: a short ref or no sha256 is not this gate's finding."""
        others = (
            "name\turl\tref\tsha256\tlicense\tnotes\n"
            "some-v5-pin\thttps://example.invalid/tree\tmain\t\tGPL-2.0\tno pin this gate knows\n"
            "openwrt-upstream\t%s\t%s\t%s\tGPL-2.0\tcodeload tar.gz\n"
            % (BASE_URL, BASE, DIGEST)
        )
        printed, rc = self.run_check(self.venue(others))
        self.assertEqual(rc, 0, printed)

    def test_missing_or_unreadable_files_are_refused(self) -> None:
        root = self.venue()
        (root / "openwrt" / "feeds.lock").unlink()
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("openwrt/feeds.lock: cannot read it", printed)

        root = self.venue()
        (root / "sources.lock").unlink()
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("sources.lock: cannot read it", printed)

        root = self.venue()
        (root / "toolchain.lock").unlink()
        printed, rc = self.run_check(root)
        self.assertEqual(rc, 1)
        self.assertIn("toolchain.lock: cannot read it", printed)

        # A lock without the V6 identity is the ADR-0066 decision 2 refusal: the
        # compiler's directory is a pin, and a pin nothing records is not one.
        printed, rc = self.run_check(self.venue(toolchain=toolchain_text(omit="v6-gcc")))
        self.assertEqual(rc, 1)
        self.assertIn("no row v6-gcc", printed)

if __name__ == "__main__":
    unittest.main(verbosity=2)
