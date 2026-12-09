"""tools/build/kernel_base.py - the base is derived from the pinned tarballs, or it is nothing.

Until this tool the base tree was one directory on one disk, made by a script
this repository did not carry. These tests build a venue
(tests/unit/_kernel_venue.py): two tarballs, a sources.lock that names them,
and a lab tree carrying what the V4 script left in its own. What they prove
is the set the ADR asks of T1: a tarball that is not the locked one, a patch
that does not apply, and a difference nobody has attributed each stop the
tool with nothing written.
"""
from __future__ import annotations

import json
import unittest
from pathlib import Path

import _kernel_venue as v

TOOLS = v.ROOT / "tools" / "TOOLS.tsv"


class KernelBaseTest(unittest.TestCase):
    def setUp(self):
        self.tmp = v.temporary()
        self.addCleanup(self.tmp.cleanup)
        self.venue = v.make(Path(self.tmp.name))
        self.out = Path(self.tmp.name) / "derived"

    def locked(self) -> str:
        return (self.venue.repo / "sources.lock").read_text(encoding="utf-8")

    def test_a_tarball_that_is_not_the_locked_one_is_refused(self):
        v.write(self.venue.kernel, "this is not a kernel")
        result = v.derive(self.venue, self.out)
        self.assertEqual(result.returncode, 1)
        self.assertIn("not the locked tarball", result.stderr)
        self.assertFalse(self.out.exists())

    def test_a_patch_that_does_not_apply_stops_the_derive_and_leaves_no_tree(self):
        venue = v.make(Path(self.tmp.name) / "broken", broken=True)
        out = venue.root / "derived"
        result = v.derive(venue, out)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("031-broken.patch", result.stderr)
        self.assertFalse(out.exists(), "a derive that stopped must leave no tree")
        self.assertFalse((out.parent / "derived.partial").exists(), "nor a partial one")

    def test_the_fork_series_applies_as_its_own_build_applies_it(self):
        # 030-needs-fuzz.patch does not apply at fuzz 0. It is the fork's
        # patch, not this repository's, and OpenWrt's build applies it with
        # patch(1)'s default fuzz: the derive does the same and says so.
        result = v.derive(self.venue, self.out)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.out / v.Y).read_text(encoding="utf-8"), "one\ntwo\nTHREE\nfour\nfive\n")
        self.assertEqual((self.out / v.X).read_text(encoding="utf-8"),
                         v.X_SOURCE.replace("int e = 5;", "int e = 50;"))
        for rel in ("drivers/overlaid.c", "drivers/overlaid-too.c", "drivers/overlaid-618.c"):
            self.assertTrue((self.out / rel).is_file(), "an overlay file was not copied: " + rel)
        report = json.loads((self.out.parent / "derive.json").read_text(encoding="utf-8"))
        self.assertEqual((report["applied"], report["failed"], report["fuzz_hunks"]), (2, 0, 1))
        # v5t: invariant a derived tree carries source, never a patch backup or a reject
        self.assertEqual([p.name for p in self.out.rglob("*.orig")], [])

    def test_a_difference_nobody_attributed_refuses_the_registration(self):
        v.derive(self.venue, self.out)
        v.lab_tree(self.out, self.venue.old)
        v.write(self.venue.old / v.Z, "a third difference, edited by hand\n")
        report = Path(self.tmp.name) / "compare.json"
        compared = self.venue.tool("kernel_base.py", "compare", "--a", self.out, "--b", self.venue.old,
                                   "--report", report)
        self.assertEqual(compared.returncode, 0, compared.stderr)
        before = self.locked()
        result = self.venue.tool("kernel_base.py", "register", "--tree", self.out, "--report", report,
                                 "--derivation", v.derivation(self.venue))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(v.Z, result.stderr)
        self.assertIn("no row matches", result.stderr)
        self.assertFalse(self.venue.archive().exists(), "nothing is registered on a refusal")
        self.assertEqual(self.locked(), before)

    def test_a_row_that_matches_nothing_is_a_stale_row(self):
        v.derive(self.venue, self.out)
        v.lab_tree(self.out, self.venue.old)
        report = Path(self.tmp.name) / "compare.json"
        self.venue.tool("kernel_base.py", "compare", "--a", self.out, "--b", self.venue.old, "--report", report)
        stale = Path(self.tmp.name) / "stale.tsv"
        v.write(stale, f"kind\tpattern\tnote\nleftover\t{v.Z}\tnever happened\n")
        result = self.venue.tool("kernel_base.py", "register", "--tree", self.out, "--report", report,
                                 "--derivation", stale)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("match no difference", result.stderr)
        self.assertIn(v.Z, result.stderr)

    def test_the_tool_is_registered(self):
        rows = TOOLS.read_text(encoding="utf-8").splitlines()
        self.assertTrue(any(r.split("\t")[:2] == ["kernel_base", "tools/build/kernel_base.py"] for r in rows))


if __name__ == "__main__":
    unittest.main()
