"""One grammar, three mirrors: the box's awk and the two host parsers.

/usr/sbin/v5update orders versions in awk because busybox sh is the only
parser the box guarantees; tools/build/update_bundle.py and tools/devkit/deploy.py
parse the same names in Python. The box is the one that refuses an update, and
it refuses after the push - so the three must be one grammar. This module holds
them to one table: a name one accepts, all three accept with the same key; a
name one refuses, all three refuse. The order that follows is the charter's
ladder (5.1, ADR-0052): alpha.N < beta.N < rc.N < x.y.z, a dev image below
its own number.

The awk is not re-implemented here. The function is cut out of the script and
run for real under the host POSIX sh (the _update_harness venue), and the
script's own `verify` runs on a beta dev image over an alpha floor and under a
beta floor - the box's decision, not a description of it.
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
for tool_dir in ("tools/build", "tools/devkit"):
    sys.path.insert(0, str(ROOT / tool_dir))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import deploy  # noqa: E402
import update_bundle as ub  # noqa: E402
from _update_harness import V5UPDATE, UpdateScriptTests, fake_rootfs, find_sh, msys_path, run_sh, sha256_file  # noqa: E402

# The table. GOOD is written in ladder order; the key each name gets is
# compared, so the order is not restated but measured.
GOOD = (
    "5.0.0-alpha.99.dev.9", "5.0.0-alpha.99", "5.0.0-alpha.100.dev.0",
    "5.0.0-beta.1.dev.1", "5.0.0-beta.1", "5.0.0-beta.12.dev.34", "5.0.0-beta.12",
    "5.0.0-rc.1.dev.2", "5.0.0-rc.1", "5.0.0-rc.9",
    "5.0.0", "5.0.1-alpha.0", "6.1.3-alpha.900.dev.12",
)
BAD = (
    "", "latest", "v5.0.0", "5", "5.0", "5.0.0.1", "alpha.31",
    "5.0.0-alpha", "5.0.0-beta", "5.0.0-rc",
    "5.0.0-gamma.1", "5.0.0.dev.1", "5.0.0-DEV.1",
    "5.0.0-rc.1.dev", "5.0.0-alpha.1.dev", "5.0.0-alpha.1.dev.x", "5.0.0-alpha.1.dev.1.2",
    "5.0.0--alpha.1", "5.0.0-alpha..1", "5.0.0-alpha.1..dev.2", "5.0.0-alpha.-1",
)
REFUSED = "REFUSED"


def awk_ver_key_function() -> str:
    """The script's ver_key, cut out verbatim: its line through its closing brace."""
    text = V5UPDATE.read_text(encoding="utf-8")
    start = text.index("\nver_key() {\n") + 1
    end = text.index("\n}\n", start) + len("\n}\n")
    return text[start:end]


def awk_keys(venue: Path, versions: tuple[str, ...]) -> dict[str, str]:
    """ver_key of every name, from the script's own awk under the host sh."""
    script = venue / "verkey.sh"
    script.write_text(
        'die() { printf "%s\\n" "' + REFUSED + '" >&2; exit 1; }\n' + awk_ver_key_function() + (
            "while IFS= read -r v; do\n"
            "    if key=$(ver_key \"$v\"); then printf '%s\\t%s\\n' \"$v\" \"$key\"\n"
            "    else printf '%s\\t" + REFUSED + "\\n' \"$v\"; fi\n"
            "done\n"),
        encoding="utf-8", newline="\n")
    # bytes both ways: a text-mode pipe on Windows hands sh CRLF lines, and
    # `read` keeps the CR - every key then came back prefixed with one. The
    # script is run through sh, never exec'd: the file is not executable.
    result = subprocess.run(["sh", "-c", 'exec sh "$@"', "sh", msys_path(script)],
                            input=("\n".join(versions) + "\n").encode("utf-8"),
                            capture_output=True, timeout=120)
    return dict(line.split("\t") for line in result.stdout.decode("utf-8").splitlines())


def host_key(version: str) -> str:
    return "%04d%04d%04d%d%08d%d%08d" % ub.parse_version(version)


class OneTable(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if find_sh() is None:
            raise unittest.SkipTest("no POSIX sh available")
        cls.venue = Path(tempfile.mkdtemp(prefix="v5ladder-"))
        cls.awk = awk_keys(cls.venue, GOOD + BAD)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.venue, True)

    def test_a_name_all_three_accept_gets_one_key(self):
        for version in GOOD:
            with self.subTest(version):
                self.assertEqual(deploy.ver_key(version), ub.parse_version(version))
                self.assertEqual(self.awk[version], host_key(version))

    def test_a_name_one_refuses_is_refused_by_all_three(self):
        for version in BAD:
            with self.subTest(version):
                self.assertEqual(self.awk[version], REFUSED)
                self.assertIsNone(deploy.ver_key(version))
                with self.assertRaises(ValueError):
                    ub.parse_version(version)

    def test_good_is_written_in_the_ladder_s_order(self):
        keys = [self.awk[version] for version in GOOD]
        self.assertEqual(len(set(keys)), len(keys), "two names share a key")
        self.assertEqual(keys, sorted(keys))


class LadderOnTheScript(UpdateScriptTests):
    """The box's own `verify` on a beta name: executed, in the harness venue."""

    def setUp(self):
        super().setUp()
        self.p25 = self.mk_part("mmcblk0p25", 33554432, b"\x55")
        self.p26 = self.mk_part("mmcblk0p26", 128 * 1024 * 1024, b"\x00")
        self.p1 = self.mk_part("mmcblk0p1", 4096, b"\x00")
        self.p46 = self.mk_part("mmcblk0p46", 1024 * 1024, b"\x00")
        fake_rootfs(self.p26, b"running-rootfs")

    def run_update(self, *argv):
        return run_sh(V5UPDATE, list(argv), self.env_for(), self.stubs)

    def running(self, version: str) -> None:
        self.release.write_text('{\n  "version": "%s"\n}\n' % version,
                                encoding="utf-8", newline="\n")

    def test_a_beta_dev_image_verifies_over_an_alpha_floor(self):
        # The image that carries this grammar is alpha-named (bootstrap,
        # ADR-0052): the first beta arrives through an alpha's verify.
        self.running("5.0.0-alpha.99")
        bundle = self.make_bundle("5.0.0-beta.1.dev.1")
        before25 = sha256_file(self.p25)
        result = self.run_update("verify", msys_path(bundle))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("verify ok: 5.0.0-beta.1.dev.1 (floor 5.0.0-alpha.99)", result.stdout)
        self.assertEqual(sha256_file(self.p25), before25)
        self.assertNotIn("reboot", self.events())

    def test_a_beta_dev_image_under_a_beta_floor_is_refused(self):
        self.running("5.0.0-beta.1")
        (self.data / "v5/update/state").write_text(
            "floor=5.0.0-beta.1\ncommitted=5.0.0-beta.1\n", encoding="utf-8", newline="\n")
        older = self.make_bundle("5.0.0-beta.1.dev.9")
        result = self.run_update("verify", msys_path(older))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("below the floor 5.0.0-beta.1", result.stderr)
        self.assertFalse((self.data / "v5/update/pending").exists())

    def test_a_stage_without_its_number_is_not_a_version(self):
        bundle = self.make_bundle("5.0.0-beta")
        result = self.run_update("verify", msys_path(bundle))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("bad version: 5.0.0-beta", result.stderr)
        self.assertNotIn("verify ok", result.stdout)


if __name__ == "__main__":
    unittest.main()
