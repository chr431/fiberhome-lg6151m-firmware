"""Host unit tests for tools/check/toollint.py.

Five methods, one per shape of the gate's judgement, each carrying its
cases as subTest cases so a failure names what broke:

  * the shell classifier - a .sh suffix or a shell shebang is a script, a
    python shebang or no shebang is not, which is what lets the coverage
    below reach every shell script and not only tools/**/*.sh;
  * the tracked shell set over the real tree - not collapsed, and holding
    the scripts the audit named as outside the old coverage (W3: the gate
    once scanned a root that did not exist and stayed green over nothing);
  * the set -eu exemption - an entry names a real script and an owned
    reason, and it is the only way out for a tools/ script;
  * set -eu detection and the experimental expiry - the two rules the gate
    reads from a script's header and a tool's notes;
  * the two empty sets - a tracked tree with no shell script has nothing to
    lint and passes; a tree git cannot read has nothing to judge and is
    refused under both modes (audit W3: the gate once stayed green over
    nothing).

The classifier and the empty-set venue build their own files under mkdtemp;
the rest judge the tree as committed, which is the join they guard.
"""
import datetime as dt
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import toollint  # noqa: E402


class ShellInventoryTest(unittest.TestCase):
    def test_the_shell_classifier_tells_shell_from_not(self):
        with tempfile.TemporaryDirectory() as td:
            with self.subTest(case="a .sh suffix is shell without a shebang"):
                suffixed = Path(td) / "x.sh"
                suffixed.write_text("echo hi\n", encoding="utf-8")
                self.assertTrue(toollint.is_shell_script(suffixed))
            plain = Path(td) / "x"
            for shebang in ("#!/bin/sh", "#!/bin/ash", "#!/usr/bin/env bash"):
                with self.subTest(case="the %s shebang is shell" % shebang):
                    plain.write_text(shebang + "\necho hi\n", encoding="utf-8")
                    self.assertTrue(toollint.is_shell_script(plain), shebang)
            with self.subTest(case="a python shebang is not shell"):
                plain.write_text("#!/usr/bin/env python3\nprint(1)\n", encoding="utf-8")
                self.assertFalse(toollint.is_shell_script(plain))
            with self.subTest(case="no shebang is not shell"):
                plain.write_text("plain text\n", encoding="utf-8")
                self.assertFalse(toollint.is_shell_script(plain))


class RepositoryCoverageTest(unittest.TestCase):
    def test_the_tracked_shell_set_covers_the_tree(self):
        """The gate once scanned a root that did not exist: green over nothing."""
        files = toollint.tracked_shell_files()
        names = {p.relative_to(ROOT).as_posix() for p in files}
        with self.subTest(case="the shell set is not collapsed"):
            self.assertGreater(len(files), 15, "the tracked shell set collapsed")
        for expected in ("openwrt/scripts/v6_prepare_tree.sh",
                         "openwrt/scripts/v6_build_fast.sh",
                         "openwrt/feed/lg6151m-slot/files/usr/sbin/lg6151m-slot",
                         "openwrt/feed/lg6151m-modem/files/lg6151m-modem-up"):
            with self.subTest(case="%s is covered" % expected):
                self.assertIn(expected, names)

    def test_the_set_eu_exemption_is_the_only_way_out(self):
        """A host tools/ or tests/ script without set -eu is a violation, not a
        warning; SET_EU_EXEMPT and SOURCED_SHELL_FILES are the only ways out."""
        for label, table in (("SET_EU_EXEMPT", toollint.SET_EU_EXEMPT),
                             ("SOURCED_SHELL_FILES", toollint.SOURCED_SHELL_FILES)):
            for rel, reason in table.items():
                with self.subTest(case=f"{label} {rel} is honest"):
                    self.assertTrue((ROOT / rel).exists(), rel)
                    self.assertGreater(len(reason), 20, f"{rel} has no owned reason")
        for lib_rel in toollint.LIB_MODULES:
            with self.subTest(case=f"LIB_MODULES {lib_rel} exists"):
                self.assertTrue((ROOT / lib_rel).exists(), lib_rel)

    def test_has_set_eu_and_experimental_expiry(self):
        with self.subTest(case="has_set_eu skips >15 header comment lines"):
            header = "\n".join(f"# comment {i}" for i in range(20))
            self.assertTrue(toollint.has_set_eu(header + "\nset -eu\necho ok\n"))
            self.assertFalse(toollint.has_set_eu(header + "\necho ok\n"))
        today = dt.date(2026, 12, 9)
        with self.subTest(case="experimental notes accept valid <=60d expiry"):
            self.assertEqual(
                toollint.validate_experimental_notes("issue=T1; expiry=2027-01-08", today=today),
                [],
            )
        with self.subTest(case="experimental notes reject missing/expired/>60d"):
            self.assertTrue(toollint.validate_experimental_notes("issue=T1", today=today))
            self.assertTrue(toollint.validate_experimental_notes("issue=T1; expiry=2026-12-01", today=today))
            self.assertTrue(toollint.validate_experimental_notes("issue=T1; expiry=2027-03-01", today=today))


def toollint_venue(root: Path, tracked: bool) -> Path:
    """A gate venue: the tool, a TOOLS.tsv that registers it, and no shell
    script. `tracked` puts the venue under git; without it git cannot tell."""
    check = root / "tools" / "check"
    check.mkdir(parents=True)
    for name in ("toollint.py", "_common.py"):
        shutil.copy2(ROOT / "tools" / "check" / name, check / name)
    (root / "tools" / "TOOLS.tsv").write_text(
        "\t".join(toollint.HEADER) + "\n"
        "toollint\ttools/check/toollint.py\tThe gate itself\tactive\t"
        "python3 tools/check/toollint.py\tmake check\tCI\t-\n"
        "scratch\ttools/scratch.py\tA tool and no shell script\tactive\t"
        "python3 tools/scratch.py\tmake check\tCI\t-\n",
        encoding="utf-8")
    (root / "tools" / "scratch.py").write_text(
        "import argparse\n\nargparse.ArgumentParser().parse_args()\n",
        encoding="utf-8")
    # The internal helpers the gate requires to exist, none of them shell.
    for lib_rel in sorted(toollint.LIB_MODULES):
        dst = root / lib_rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if lib_rel in ("tools/lglib/__init__.py", "tools/lglib/tsv.py"):
            shutil.copy2(ROOT / lib_rel, dst)
        else:
            dst.write_text("", encoding="utf-8")
    # A shellcheck on PATH, so the empty set reaches the worker count.
    bin_dir = root / "bin"
    bin_dir.mkdir()
    stub = bin_dir / "shellcheck"
    stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    stub.chmod(0o755)
    if tracked:
        git = ["git", "-C", str(root)]
        subprocess.run([*git, "init", "-q"], check=True, capture_output=True)
        subprocess.run([*git, "add", "tools"], check=True, capture_output=True)
        subprocess.run([*git, "-c", "user.email=t@example.invalid",
                        "-c", "user.name=t", "commit", "-q", "-m", "venue"],
                       check=True, capture_output=True)
    return root


def run_toollint(root: Path, *extra: str) -> subprocess.CompletedProcess:
    """The gate as a process, with the venue's shellcheck on PATH."""
    bin_dir = root / "bin"
    env = dict(os.environ, PATH=f"{bin_dir}{os.pathsep}{os.environ.get('PATH', '')}")
    return subprocess.run(
        [sys.executable, str(root / "tools" / "check" / "toollint.py"), *extra],
        capture_output=True, text=True, env=env, cwd=root)


class EmptyShellSetTest(unittest.TestCase):
    def test_the_tracked_set_decides_between_a_pass_and_a_refusal(self):
        """Two empty sets, two verdicts: a tracked tree with no shell script
        has nothing to lint and passes without a worker pool; a tree git
        cannot read has nothing to judge and is refused, under both modes."""
        with self.subTest(case="a tracked tree with no shell script is a pass"):
            with tempfile.TemporaryDirectory() as td:
                venue = toollint_venue(Path(td), tracked=True)
                proc = run_toollint(venue, "--strict")
                self.assertEqual(proc.returncode, 0,
                                 "toollint crashed over an empty shell set:\n"
                                 f"{proc.stdout}{proc.stderr}")
                self.assertIn("toollint: OK", proc.stdout)
        for label, mode in (("default", ()), ("--strict", ("--strict",))):
            with self.subTest(case="a tree git cannot read is refused under %s" % label):
                with tempfile.TemporaryDirectory() as td:
                    venue = toollint_venue(Path(td), tracked=False)
                    proc = run_toollint(venue, *mode)
                    self.assertNotEqual(proc.returncode, 0,
                                        "toollint judged a tree it cannot read:\n"
                                        f"{proc.stdout}{proc.stderr}")
                    self.assertIn("no tracked files", proc.stdout)


if __name__ == "__main__":
    unittest.main()
