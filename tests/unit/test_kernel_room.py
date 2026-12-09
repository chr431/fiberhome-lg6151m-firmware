"""tools/build/kernel_generation.py - room on the build host (ADR-0046 decision 11).

A generation at full size is 20 to 24 GB on the build host, and nothing
removed the old ones: on 2026-12-01 thirteen directories of them, 66 GB,
had filled the disk. The venue here is a kernel root of tiny directories
that carry the two stamps the tools write, and a registry of plain rows.
What is proved is the rule and its refusals: the current generation's
family and one in progress never go; an older family goes, with the build
directories named after it, and only with --apply; what is nobody's by its
stamp, a symlink, a satellite stamped for another generation and a family
written a moment ago stay and are named; a root without a current row
judges nothing; and `prepare` refuses a root that cannot hold a generation
next to what stays.
"""
from __future__ import annotations

import json
import os
import unittest
from pathlib import Path

import _kernel_venue as v
import kernel_generation as kg

ki = v.ki
NOW = 1_800_000_000.0        # the rule is given its clock; none is read here
FRESH = NOW - 60             # written a minute ago: in use
QUIET = NOW - 3 * 3600       # written three hours ago
RECIPE = "r" * 64


def stamp_tree(path: Path, gen: str, role: str = "generation", written: float = QUIET) -> None:
    path.mkdir(parents=True)
    for name, text in ((ki.TREE_MANIFEST, json.dumps(
            {"schema": "v5.tree.v1", "role": role, "gen": gen, "recipe": RECIPE,
             "tree_commit": "c" * 40, "tree": str(path)})),
                       ("Makefile", "# a stand-in tree\n")):
        (path / name).write_text(text, encoding="utf-8")
        os.utime(path / name, (written, written))


def stamp_build(path: Path, gen: str | None, written: float = QUIET) -> None:
    """A build directory: stamped for `gen`, or without a stamp (a satellite of the
    directory it is named after, or a hand-made one)."""
    path.mkdir(parents=True)
    if gen is not None:
        (path / ki.KBUILD_STAMP).write_text(json.dumps(
            {"gen": gen, "recipe": RECIPE, "tree": "/t", "tree_commit": "c" * 40,
             "commit_time": "t"}), encoding="utf-8")
    (path / "Image").write_bytes(b"\0" * 8192)
    for item in path.iterdir():
        os.utime(item, (written, written))


def row(gen: str, status: str) -> dict:
    return {"gen": gen, "status": status, "clock": "commit", "recipe": RECIPE,
            "tree_commit": "c" * 40, "first_deployed": "" if status == "staged" else "2026-12-01"}


def names(items: list[dict]) -> list[str]:
    return sorted(item["name"] for item in items)


class RoomTest(unittest.TestCase):
    def setUp(self):
        self.tmp = v.temporary()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name) / "repo"
        self.repo.mkdir()
        self.root = Path(self.tmp.name) / "v5"

    def judge(self, current: str | None, *others: tuple[str, str], working: str | None = None) -> dict:
        table = [row(gen, status) for gen, status in others]
        if current:
            table.append(row(current, "current"))
        ki.write_registry(self.repo, table)
        return kg.room(self.repo, self.root, working, NOW)

    def left(self) -> list[str]:
        found = []
        for role in ("kernel", "kbuild"):
            parent = self.root / role
            if parent.is_dir():
                found += [f"{role}/{entry.name}" for entry in parent.iterdir()]
        return sorted(found)          # kbuild/ sorts before kernel/

    def test_the_current_family_and_one_in_progress_stay_and_older_families_are_stale(self):
        stamp_tree(self.root / "kernel/g23", "g23")
        stamp_build(self.root / "kbuild/g23", "g23")
        stamp_tree(self.root / "kernel/g24", "g24")
        stamp_tree(self.root / "kernel/g25", "g25")
        stamp_build(self.root / "kbuild/g25", "g25")
        stamp_build(self.root / "kbuild/g26", "g26")
        state = self.judge("g25", ("g23", "staged"), ("g24", "retired"))
        self.assertEqual(state["verdict"], {"g23": "stale", "g24": "stale",
                                            "g25": "current", "g26": "in progress"})
        self.assertEqual(state["working"], "g26")
        # the generation being prepared is the one in progress, whatever its number
        state = kg.room(self.repo, self.root, "g20", NOW)
        self.assertEqual(state["working"], "g20")
        self.assertEqual(state["verdict"]["g26"], "stale")
        self.assertEqual(kg.room(self.repo, self.root, "g25", NOW)["working"], "g25")

    def test_without_exactly_one_current_row_nothing_is_judged_and_nothing_is_removed(self):
        stamp_tree(self.root / "kernel/g25", "g25")
        stamp_build(self.root / "kbuild/g24", "g24")
        for table in ([row("g23", "staged")], [row("g24", "current"), row("g25", "current")]):
            ki.write_registry(self.repo, table)
            state = kg.room(self.repo, self.root, None, NOW)
            self.assertEqual((state["current"], state["working"]), (None, None))
            self.assertEqual(sorted(set(state["verdict"].values())), ["unjudged"])
            with self.assertRaises(kg.GenerationError) as refused:
                kg.prune(self.repo, self.root, apply=True, now=NOW)
            self.assertIn("no current generation", str(refused.exception))
        self.assertEqual(self.left(), ["kbuild/g24", "kernel/g25"])

    def test_a_dry_run_touches_nothing(self):
        stamp_tree(self.root / "kernel/g24", "g24")
        stamp_build(self.root / "kbuild/g24", "g24")
        stamp_build(self.root / "kbuild/g24-update", "g24")
        stamp_tree(self.root / "kernel/g25", "g25")
        before = {path: os.stat(path).st_mtime_ns for path in self.root.glob("*/*/*")}
        self.judge("g25")
        state = kg.prune(self.repo, self.root, now=NOW)
        self.assertEqual(state["verdict"]["g24"], "stale")
        self.assertGreater(state["stale_bytes"], 0)
        self.assertEqual((state["removed"], state["freed"]), ([], 0))
        self.assertEqual(self.left(), ["kbuild/g24", "kbuild/g24-update", "kernel/g24", "kernel/g25"])
        after = {path: os.stat(path).st_mtime_ns for path in self.root.glob("*/*/*")}
        self.assertEqual(after, before)

    def test_apply_removes_a_stale_family_with_its_satellites_and_nothing_else(self):
        stamp_tree(self.root / "kernel/g24", "g24")
        stamp_build(self.root / "kbuild/g24", "g24")
        stamp_build(self.root / "kbuild/g24-update", "g24")
        stamp_build(self.root / "kbuild/g24-wifi", None)       # the WiFi stage's source root
        stamp_tree(self.root / "kernel/g25", "g25")
        stamp_build(self.root / "kbuild/g25", "g25")
        stamp_build(self.root / "kbuild/g25-update", "g24")    # stamped for another generation
        stamp_build(self.root / "kbuild/g26-wifi", None)       # no stamped directory it is named after
        (self.root / "kbuild/by-hand").mkdir()
        stamp_tree(self.root / "kernel/scratch", "scratch")    # not a generation label
        (self.root / "kbuild/g24-link").symlink_to(self.root / "kbuild/g24")
        (self.root / "kernel/notes.txt").write_text("a file where a directory belongs\n")
        os.chmod(self.root / "kernel/g24", 0o555)              # a prepared tree is read-only
        self.judge("g25")
        stale_bytes = kg.room(self.repo, self.root, None, NOW)["stale_bytes"]

        state = kg.prune(self.repo, self.root, apply=True, now=NOW)

        self.assertEqual(names(state["removed"]), ["g24", "g24", "g24-update", "g24-wifi"])
        self.assertEqual(state["freed"], stale_bytes)
        self.assertEqual((state["kept_back"], state["verdict"]["g25"]), ([], "current"))
        self.assertEqual(self.left(), ["kbuild/by-hand", "kbuild/g24-link", "kbuild/g25",
                                       "kbuild/g25-update", "kbuild/g26-wifi", "kernel/g25",
                                       "kernel/notes.txt", "kernel/scratch"])
        self.assertTrue((self.root / "kbuild/g24-link").is_symlink())
        why = {item["name"]: item["why"] for item in state["foreign"]}
        self.assertEqual(why["g25-update"], "stamped for g24, named g25-update")
        self.assertEqual(why["g26-wifi"], f"no {ki.KBUILD_STAMP}")
        self.assertEqual(why["scratch"],
                         f"{ki.TREE_MANIFEST} names generation scratch, not this directory's generation")
        self.assertEqual(why["g24-link"], "a symlink")
        self.assertEqual(why["notes.txt"], "not a directory")

    def test_a_family_written_a_moment_ago_is_in_use(self):
        stamp_tree(self.root / "kernel/g24", "g24")
        stamp_build(self.root / "kbuild/g24", "g24", written=FRESH)
        stamp_tree(self.root / "kernel/g25", "g25")
        stamp_build(self.root / "kbuild/g25", "g25")
        state = self.judge("g25")
        self.assertEqual(state["verdict"]["g24"], "in use")
        self.assertGreater(state["in_use_bytes"], 0)
        state = kg.prune(self.repo, self.root, apply=True, now=NOW)
        self.assertEqual((state["removed"], state["freed"]), ([], 0))
        self.assertEqual(self.left(), ["kbuild/g24", "kbuild/g25", "kernel/g24", "kernel/g25"])
        # once nothing in it was written for a while, it is stale
        for item in (self.root / "kbuild/g24").iterdir():
            os.utime(item, (QUIET, QUIET))
        self.assertEqual(kg.room(self.repo, self.root, None, NOW)["verdict"]["g24"], "stale")

    def test_a_directory_whose_stamp_moved_since_it_was_listed_stays(self):
        stamp_tree(self.root / "kernel/g24", "g24")
        stamp_build(self.root / "kbuild/g24", "g24")
        stamp_tree(self.root / "kernel/g25", "g25")
        self.judge("g25")
        listed = kg.room(self.repo, self.root, None, NOW)
        stamp_build(self.root / "kbuild/g24-other", "g25")     # not in the listing: not touched
        (self.root / "kbuild/g24" / ki.KBUILD_STAMP).write_text(json.dumps({"gen": "g25"}))
        state = kg.prune(self.repo, self.root, apply=True, now=NOW, listed=listed)
        self.assertEqual(names(state["removed"]), ["g24"])
        self.assertEqual(names(state["kept_back"]), ["g24"])
        self.assertTrue((self.root / "kbuild/g24" / "Image").is_file())
        self.assertTrue((self.root / "kbuild/g24-other" / "Image").is_file())

    def test_prepare_refuses_a_root_that_cannot_hold_a_generation_next_to_what_stays(self):
        stamp_tree(self.root / "kernel/g25", "g25")
        stamp_build(self.root / "kbuild/g25", "g25")
        stamp_build(self.root / "kbuild/g24", "g24")
        (self.root / "kbuild/by-hand").mkdir()
        self.judge("g25")
        settled = kg.make_room(self.repo, self.root, "g26", budget_gb=kg.FAMILY_RESERVE_GB + 1, now=NOW)
        self.assertEqual(names(settled["removed"]), ["g24"])
        self.assertEqual(self.left(), ["kbuild/by-hand", "kbuild/g25", "kernel/g25"])
        with self.assertRaises(kg.GenerationError) as refused:
            kg.make_room(self.repo, self.root, "g26", budget_gb=kg.FAMILY_RESERVE_GB, now=NOW)
        self.assertIn(f"the budget is {kg.FAMILY_RESERVE_GB} GiB", str(refused.exception))
        self.assertIn("what is nobody's", str(refused.exception))


if __name__ == "__main__":
    unittest.main()
