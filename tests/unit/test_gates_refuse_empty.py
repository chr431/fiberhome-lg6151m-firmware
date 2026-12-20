"""The gates that scan tracked files refuse a set with nothing in it.

hygiene, keycheck and repocheck each judged whatever `git ls-files` returned.
When git could not answer, `_common.tracked_files()` returned [] - and zero
files scanned was reported as a pass (measured 2026-12-12 over a copy of the
tree without `.git`: "hygiene: 0 tracked files", "keycheck: tier 1 OK ...
0 tracked files carry no private material", "repocheck: OK", all exit 0).

A gate that scans tracked files has nothing to judge when the set is absent,
so it refuses. Two causes are kept apart in the message: a tree git cannot
read, and a repository that tracks nothing.

Each venue copies one gate, the shared helper and the data it reads, under
`mkdtemp`. GIT_CEILING_DIRECTORIES stops git at the venue's parent, so the
result does not depend on whether the test runner sits inside a checkout.
"""
from __future__ import annotations

import base64
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

# What each gate reads before it reaches the tracked set. A missing file would
# make the gate fail for another reason and hide the refusal under test.
DATA = {
    "hygiene": (),
    "keycheck": (
        "docs/reference/key-custody.md",
        "openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub",
    ),
    "repocheck": (
        "VERSION",
        "CHANGELOG.md",
        "COMPATIBILITY.md",
        "VERSIONS.tsv",
        "sources.lock",
        "firmware.lock",
        "toolchain.lock",
    ),
}


def venue(gate: str, root: Path) -> Path:
    """The gate, its helper and its data, with no repository around them."""
    check = root / "tools" / "check"
    check.mkdir(parents=True)
    for name in (gate + ".py", "_common.py"):
        shutil.copy2(ROOT / "tools" / "check" / name, check / name)
    lglib = root / "tools" / "lglib"
    lglib.mkdir(parents=True)
    for name in ("__init__.py", "tsv.py"):
        shutil.copy2(ROOT / "tools" / "lglib" / name, lglib / name)
    if gate == "repocheck":
        shutil.copy2(ROOT / "tools" / "_release_contract.py",
                     root / "tools" / "_release_contract.py")
    for rel in DATA[gate]:
        target = root / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / rel, target)
    if gate == "keycheck":
        pub = root / "openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub"
        pub.write_text("untrusted comment: test\n"
                       + base64.b64encode(b"\x02" * 42).decode() + "\n",
                       encoding="utf-8")
        (root / "docs/reference/key-custody.md").write_text(
            "openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub docs/reference/release_allowed_signers\n"
            "_local/keys/v5-update/update.key _local/keys/release_ed25519\n",
            encoding="utf-8")
    return root


def run_gate(gate: str, root: Path) -> subprocess.CompletedProcess:
    env = dict(os.environ)
    env["GIT_CEILING_DIRECTORIES"] = str(root.parent)
    return subprocess.run([sys.executable, str(root / "tools" / "check" / (gate + ".py"))],
                          capture_output=True, text=True, cwd=root, env=env)


class GateRefusalTests(unittest.TestCase):
    def assert_refuses(self, gate: str) -> None:
        """Both absences are refused, each naming its own cause."""
        for label, init_repo, expected in (
                ("a tree git cannot read", False, "git cannot list the tracked files"),
                ("a repository with no tracked files", True, "no tracked files")):
            with self.subTest(gate=gate, case=label):
                with tempfile.TemporaryDirectory() as td:
                    root = venue(gate, Path(td))
                    if init_repo:
                        subprocess.run(["git", "-C", str(root), "init", "-q"],
                                       check=True, capture_output=True)
                    proc = run_gate(gate, root)
                    text = proc.stdout + proc.stderr
                    self.assertNotEqual(proc.returncode, 0,
                                        "%s judged a tracked set it did not have:\n%s"
                                        % (gate, text))
                    self.assertIn(expected, text,
                                  "%s refused without naming the cause:\n%s" % (gate, text))

    def test_hygiene_refuses_a_tracked_set_it_does_not_have(self):
        self.assert_refuses("hygiene")

    def test_keycheck_refuses_a_tracked_set_it_does_not_have(self):
        self.assert_refuses("keycheck")

    def test_repocheck_refuses_a_tracked_set_it_does_not_have(self):
        self.assert_refuses("repocheck")


if __name__ == "__main__":
    unittest.main()
