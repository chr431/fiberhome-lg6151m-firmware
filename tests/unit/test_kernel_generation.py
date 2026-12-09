"""tools/build/kernel_generation.py - a tree proves itself before any compiler runs (ADR-0046).

The near-miss of 2026-11-28 was a kernel built from the base tree, labelled a
generation and packed: nothing compared a tree to the repository. The venue
(tests/unit/_kernel_venue.py) goes through the real landing - derive, compare,
register - and then prepares a tree with the tool. What is proved is each
refusal of `verify` with what it names, and the two of `prepare` and
`register` that keep a tree a function of a commit.
"""
from __future__ import annotations

import json
import os
import unittest
from pathlib import Path

import _kernel_venue as v

FIRST = "0001-x-change-b.patch"
SECOND = "0002-x-change-c.patch"


class GenerationTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.shared = v.temporary()
        cls.addClassCleanup(cls.shared.cleanup)
        cls.shared_venue = v.make(Path(cls.shared.name))
        v.registered(cls.shared_venue)

    def setUp(self):
        self.tmp = v.temporary()
        self.addCleanup(self.tmp.cleanup)
        self.venue = v.clone(self.shared_venue, Path(self.tmp.name))
        self.tree = v.tree_of(self.venue)

    def prepare(self) -> object:
        return v.prepare(self.venue)

    def verify(self, *more: str):
        return self.venue.tool("kernel_generation.py", "verify", "--dir", self.tree, *more)

    def manifest(self) -> dict:
        return json.loads((self.tree / v.ki.TREE_MANIFEST).read_text(encoding="utf-8"))

    def edit(self, rel: str, text: str) -> None:
        path = self.tree / rel
        path.chmod(0o644)
        v.write(path, text)

    def test_prepare_cuts_a_tree_that_verifies_and_is_read_only(self):
        result = self.prepare()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.tree / v.X).read_text(encoding="utf-8"),
                         v.X_SOURCE.replace("int b = 2;", "int b = 20;")
                         .replace("int c = 3;", "int c = 30;").replace("int e = 5;", "int e = 50;"))
        self.assertEqual((self.tree / v.ki.TREE_DTS).read_bytes(), v.ki.compose_dt(self.venue.repo))
        checked = self.verify("--gen", v.GEN)
        self.assertEqual(checked.returncode, 0, checked.stderr)
        self.assertEqual(json.loads(checked.stdout)["recipe"], self.manifest()["recipe"])
        for path in (self.tree, self.tree / v.X, self.tree / v.ki.TREE_MANIFEST):
            self.assertEqual(path.stat().st_mode & 0o222, 0, str(path))

    def test_verify_refuses_a_tree_that_lacks_a_patch_and_names_it(self):
        self.prepare()
        # what the tree would be had 0002 never been applied
        self.edit(v.X, v.X_SOURCE.replace("int b = 2;", "int b = 20;").replace("int e = 5;", "int e = 50;"))
        result = self.verify()
        self.assertEqual(result.returncode, 1)
        self.assertIn(SECOND, result.stderr)
        self.assertIn("does not reverse", result.stderr)

    def test_one_patch_of_the_series_does_not_reverse_alone_on_a_correct_tree(self):
        # why verify reverses in reverse order on a scratch copy: 0002's
        # context is the line 0001 changed (as 0006's is 0004's in the real series)
        self.prepare()
        alone = v.ki.run_patch(self.tree, self.venue.repo / v.ki.PATCH_DIR / FIRST, "-R", "--dry-run")
        self.assertNotEqual(alone.returncode, 0, "0001 must not reverse alone once 0002 is on top of it")
        self.assertEqual(self.verify().returncode, 0)

    def test_verify_refuses_a_tree_whose_dt_is_not_the_composed_one(self):
        self.prepare()
        # a line no patch touches, added to the DT as the series leaves it:
        # the series still reverses, the DT is not the tracked one composed
        patched = v.ki.compose_dt(self.venue.repo).decode()
        self.edit(v.ki.TREE_DTS, "/memreserve/ 0x0 0x1000;\n" + patched)
        result = self.verify()
        self.assertEqual(result.returncode, 1)
        self.assertIn("not the tracked DT", result.stderr)

    def test_verify_refuses_a_tree_without_a_manifest(self):
        # the lab tree: real files, no manifest - a hand-made copy looks the same
        result = self.venue.tool("kernel_generation.py", "verify", "--dir", self.venue.old)
        self.assertEqual(result.returncode, 1)
        self.assertIn("not a generation tree", result.stderr)

    def test_verify_refuses_an_edit_outside_every_hunk(self):
        self.prepare()
        self.edit(v.Y, "one\ntwo\nTHREE\nfour\nFIVE\n")
        result = self.verify()
        self.assertEqual(result.returncode, 1)
        self.assertIn("differs from its manifest", result.stderr)

    def test_verify_refuses_a_recipe_that_moved_under_the_tree(self):
        self.prepare()
        with (self.venue.repo / v.ki.PROFILE).open("a", encoding="utf-8", newline="\n") as handle:
            handle.write("CONFIG_MOVED=y\n")
        result = self.verify()
        self.assertEqual(result.returncode, 1)
        self.assertIn("the recipe moved", result.stderr)
        self.assertIn("config", result.stderr)

    def test_prepare_refuses_a_repository_that_is_not_clean(self):
        v.write(self.venue.repo / "uncommitted.txt", "work in progress\n")
        result = self.prepare()
        self.assertEqual(result.returncode, 1)
        self.assertIn("not clean", result.stderr)
        self.assertFalse(self.tree.exists())

    def test_an_existing_tree_is_replaced_only_when_asked(self):
        self.assertEqual(self.prepare().returncode, 0)
        again = self.prepare()
        self.assertEqual(again.returncode, 1)
        self.assertIn("--replace", again.stderr)
        replaced = v.prepare(self.venue, v.GEN, "--replace")
        self.assertEqual(replaced.returncode, 0, "a tree is prepared again, never repaired")

    def test_register_refuses_a_label_that_names_another_recipe(self):
        self.prepare()
        record = Path(self.tmp.name) / "kernel-build.json"
        base = {"schema": "v5.kernel-build.v1", "gen": v.GEN, "clock": "commit",
                "image": {"sha256": "a" * 64}, "dtb": {"sha256": "b" * 64},
                "uts_version": "#1 SMP venue", "tree_commit": "c" * 40}
        first = record.with_name("first.json")
        v.write(first, json.dumps({**base, **{name: self.manifest()[name] for name in v.ki.PARTS},
                                   "recipe": self.manifest()["recipe"]}))
        registered = self.venue.tool("kernel_generation.py", "register", "--gen", v.GEN, "--build", first)
        self.assertEqual(registered.returncode, 0, registered.stderr)
        v.write(record, json.dumps({**base, **{name: self.manifest()[name] for name in v.ki.PARTS},
                                    "recipe": "f" * 64}))
        second = self.venue.tool("kernel_generation.py", "register", "--gen", v.GEN, "--build", record)
        self.assertEqual(second.returncode, 1)
        self.assertIn("is another generation", second.stderr)
        self.assertEqual([item["recipe"] for item in v.ki.registry(self.venue.repo)],
                         [self.manifest()["recipe"]])

    def test_prepare_removes_what_the_room_rule_calls_stale_and_keeps_the_rest(self):
        first = self.prepare()
        self.assertEqual(first.returncode, 0, first.stderr)
        # the generation is on the box: a row says so, and the repository is clean again
        manifest = self.manifest()
        v.ki.write_registry(self.venue.repo, [
            {"gen": v.GEN, "status": "current", "clock": "commit", "recipe": manifest["recipe"],
             "tree_commit": manifest["tree_commit"], "first_deployed": "2026-12-01"}])
        self.venue.commit()
        # an older generation's family, as an earlier session left it, and a hand-made directory
        managed = self.venue.root / "managed"
        older = {"gen": "g6", "role": "generation", "recipe": manifest["recipe"],
                 "tree_commit": manifest["tree_commit"]}
        for path, name in ((managed / "kernel" / "g6", v.ki.TREE_MANIFEST),
                           (managed / "kbuild" / "g6", v.ki.KBUILD_STAMP)):
            path.mkdir(parents=True)
            v.write(path / name, json.dumps(older))
            os.utime(path / name, (0, 0))
        (managed / "kbuild" / "by-hand").mkdir()
        second = v.prepare(self.venue, v.GEN, "--replace")
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertIn("room: removed g6", second.stderr)
        self.assertEqual([path.name for path in (managed / "kernel").iterdir()], [v.GEN])
        self.assertEqual([path.name for path in (managed / "kbuild").iterdir()], ["by-hand"])
        self.assertEqual(self.manifest()["gen"], v.GEN)


if __name__ == "__main__":
    unittest.main()
