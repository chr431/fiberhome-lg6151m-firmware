"""tools/check/v5check.py - the generation registry's shape (ADR-0046 T10).

A generation was a label in the prose of flash-state.tsv until the registry
made it a row: gen, status, clock, six digests, the hashes of what it built.
The rule is docs/reference/kernel-build-governance.md section 4.4. These
tests build a small repository - the registry, a VERSIONS.tsv and a
flash-state.tsv of their own - and prove each clause refuses: two rows
current, a current row that is not the slot's, a generation in the ledger
without a row, a recipe that is not the hash of its parts, an unpinned row
that is not retired, and an edit of what is written once.
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))
sys.path.insert(0, str(ROOT / "tools" / "build"))

import kernel_identity as ki  # noqa: E402
import v5check  # noqa: E402


def row(gen: str, **changes) -> dict:
    parts = {name: "a" * 64 for name in ki.PARTS}
    return {"gen": gen, "status": "retired", "clock": "commit", **parts, "recipe": ki.recipe(parts),
            "image_sha256": "b" * 64, "dtb_sha256": "c" * 64, "uts_version": "#1 SMP venue",
            "cpio_mtime": "", "boot_img_sha256": "", "tree_commit": "d" * 40,
            "first_deployed": "2026-11-29", "notes": "", **changes}


class RegistryTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="v5-registry-")
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.home.mkdir(parents=True, exist_ok=True)
        vcheck_write(self.home / "flash-state.tsv",
                     "p25\t<md5>\t33554432\tboot-g19.img\twritten by the update chain\n")
        vcheck_write(self.home / "VERSIONS.tsv",
                     "path\tversion\tkind\ttarget\tsha256\tsource\tnotes\n"
                     "_local/build/g18/boot-g18.img\tg18\tboot\tLG6151M p25\t-\t-\t-\n")
        self.current = row("g19", status="current", clock="legacy")

    def errors(self, *rows) -> list[str]:
        ki.write_registry(self.home, list(rows))
        return v5check.generation_registry(self.home)[1]

    def test_a_well_formed_registry_has_no_errors(self):
        self.assertEqual(self.errors(row("g18"), self.current), [])

    def test_two_rows_current_fail(self):
        errors = self.errors(self.current, row("g20", status="current"))
        self.assertTrue(any("2 rows are current, exactly one must be" in text for text in errors), errors)

    def test_no_row_current_fails(self):
        errors = self.errors(row("g19"))
        self.assertTrue(any("0 rows are current" in text for text in errors), errors)

    def test_the_current_row_is_the_generation_the_slot_holds(self):
        errors = self.errors(row("g19"), row("g20", status="current"))
        self.assertTrue(any("g20 is current but flash-state.tsv names boot-g19" in text for text in errors), errors)

    def test_a_generation_in_the_ledger_needs_a_row(self):
        errors = self.errors(self.current)
        self.assertTrue(any("VERSIONS.tsv records g18 and the registry has no row" in text for text in errors), errors)

    def test_a_recipe_is_the_hash_of_its_five_parts(self):
        errors = self.errors(self.current, row("g20", recipe="e" * 64))
        self.assertTrue(any("g20: recipe is not the hash of its five parts" in text for text in errors), errors)

    def test_a_row_without_a_recipe_is_retired_and_legacy(self):
        unpinned = {name: ki.UNKNOWN for name in (*ki.PARTS, "recipe")}
        errors = self.errors(self.current, row("g20", status="staged", clock="commit", **unpinned))
        self.assertTrue(any("a row without a recipe must be retired and legacy" in text for text in errors), errors)
        self.assertEqual(self.errors(self.current, row("g18", clock="legacy", **unpinned)), [])

    def test_a_status_that_is_not_one_of_the_three_fails(self):
        errors = self.errors(self.current, row("g20", status="old"))
        self.assertTrue(any("status 'old' is not one of" in text for text in errors), errors)

    def test_a_clock_that_is_not_commit_or_legacy_fails(self):
        errors = self.errors(self.current, row("g20", clock="wall"))
        self.assertTrue(any("clock 'wall' is not one of" in text for text in errors), errors)

    def test_an_edit_of_what_is_written_once_fails_against_head(self):
        # the registry as HEAD has it: committed in a repository of the venue's own
        ki.write_registry(self.home, [row("g18"), self.current])
        run = subprocess.run(["git", "-C", str(self.home), "init", "-q"], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)
        for args in (["add", "-A"], ["-c", "user.name=venue", "-c", "user.email=venue@localhost",
                                     "commit", "-q", "-m", "registry"]):
            subprocess.run(["git", "-C", str(self.home), *args], check=True, capture_output=True)
        self.assertEqual(v5check.registry_drift(self.home), [])
        ki.write_registry(self.home, [row("g18"), {**self.current, "image_sha256": "f" * 64},
                                      row("g20")])
        drift = v5check.registry_drift(self.home)
        self.assertEqual(len(drift), 1, drift)
        self.assertIn("g19: image_sha256 is written once", drift[0])

    def test_a_missing_registry_is_an_error(self):
        self.assertTrue(any("missing" in text for text in v5check.generation_registry(self.home)[1]))


def vcheck_write(path: Path, text: str) -> None:
    path.write_text(text, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    unittest.main()
