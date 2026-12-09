#!/usr/bin/env python3
"""Unit tests for tools/check/capcheck.py (the capability inventory gate).

Five methods, one per shape of the gate's judgement, each carrying every
refusal that shape has as a subTest case so a failure names what broke:

  * a clean document - the normal path, and the counts stats() reports;
  * a malformed row - eight cells, contiguous numbering, one row per
    capability, a state word that starts the V5 cell, a verdict glyph in
    both comparison cells;
  * an evidence pointer - present, resolving, not external, and a c<N> that
    names a checklist row;
  * the join rule refusing - a verdict stronger than the weakest checklist
    row a capability cites;
  * the join rule allowing - weaker, unmeasured, or parity where the
    checklist row permits it.

The venue is built here: a two-section document, a four-row checklist and the
evidence files its rows point at. Nothing reads this repository, so the test
keeps meaning when the real inventory changes shape.
"""
from __future__ import annotations

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))


def load_module():
    spec = importlib.util.spec_from_file_location("v5_capcheck", ROOT / "tools" / "check" / "capcheck.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HEADER = (
    "| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |",
    "|---:|---|---|---|---|:-:|:-:|---|",
)


def row(n: int, cap: str, v5: str, verdict: str, v5v4: str = "=", ev: str = "[doc](note.md)") -> str:
    return f"| {n} | {cap} | does it | has it | {v5} | {verdict} | {v5v4} | {ev} |"


class CapcheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_module()
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "note.md").write_text("# note\n", encoding="utf-8")
        # c1 done, c2 todo, c3 na, c4 partial - one row per checklist state the
        # join rule caps differently.
        (self.root / "checklist.tsv").write_text(
            "# reviewed: 2026-11-20\nid\tstate\tevidence\tnote\n"
            "1\tdone\tdocs/x.md\tdone thing\n"
            "2\ttodo\tdocs/y.md\topen thing\n"
            "3\tna\tdocs/z.md\tnot on this board\n"
            "4\tpartial\tdocs/w.md\thalf a thing\n",
            encoding="utf-8",
        )

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def write_doc(self, *rows: str) -> Path:
        body = "\n".join(["# Inventory", "", "## 1. Boot", "", *HEADER, *rows, ""])
        path = self.root / "inventory.md"
        path.write_text(body, encoding="utf-8")
        return path

    def problems(self, *rows: str) -> list[str]:
        doc = self.write_doc(*rows)
        found, _ = self.mod.check(doc, self.root / "checklist.tsv")
        return found

    def test_a_clean_document_passes_and_counts_its_rows(self) -> None:
        """A row whose pointer resolves and whose verdict its checklist row
        allows is no problem; stats() counts what parse() found, per verdict,
        per state word and per section."""
        with self.subTest(case="a clean document"):
            self.assertEqual(
                self.problems(row(1, "A/B slots", "`shipped` two of them", "=", "=",
                                  "[doc](note.md) c1")),
                [])
        with self.subTest(case="stats counts rows by verdict, state and domain"):
            doc = self.write_doc(
                row(1, "one", "`shipped` x", "="),
                row(2, "two", "`partial` y", "\u25bc"),
                row(3, "three", "`absent` z", "\u2717"),
            )
            got = self.mod.stats(doc)
            self.assertEqual(got["verdict"]["="], 1)
            self.assertEqual(got["verdict"]["\u25bc"], 1)
            self.assertEqual(got["state"]["absent"], 1)
            self.assertEqual(sum(got["domain"].values()), 3)

    def test_a_malformed_row_is_refused(self) -> None:
        """The row's own shape: eight cells, contiguous numbering from 1, one
        row per capability, a state word in backticks that the vocabulary
        knows, and a verdict glyph in both comparison cells."""
        cases = (
            ("a row one cell short",
             ("| 1 | one | does it | has it | `shipped` x | = | [doc](note.md) |",),
             "7 cells, expected 8"),
            ("numbering with a gap",
             (row(1, "one", "`shipped` x", "="), row(3, "two", "`shipped` y", "=")),
             "where 2 was expected"),
            ("the same capability twice",
             (row(1, "Same thing", "`shipped` x", "="),
              row(2, "same thing", "`shipped` y", "=")),
             "already on row"),
            ("a V5 cell with no state word",
             (row(1, "one", "shipped without backticks", "="),),
             "state word"),
            ("a state word outside the vocabulary",
             (row(1, "one", "`done` x", "="),),
             "unknown state word"),
            ("a V5/vendor cell that is not a glyph",
             (row(1, "one", "`shipped` x", "yes"),),
             "not a verdict glyph"),
            ("a V5/V4 cell that is not a glyph",
             (row(1, "one", "`shipped` x", "=", "~"),),
             "not a verdict glyph"),
        )
        for case, rows, expected in cases:
            with self.subTest(case=case):
                got = self.problems(*rows)
                self.assertTrue(any(expected in p for p in got), got)

    def test_an_evidence_pointer_must_resolve(self) -> None:
        """Every row points at what it claims: a pointer at all, a link under
        this document that exists, never an external one, and every c<N> a
        checklist row."""
        cases = (
            ("no pointer at all", row(1, "one", "`shipped` x", "=", "=", ""),
             "no evidence pointer"),
            ("a link to a file that moved",
             row(1, "one", "`shipped` x", "=", "=", "[doc](gone.md)"), "does not resolve"),
            ("a link outside the repository",
             row(1, "one", "`shipped` x", "=", "=", "[doc](https://example.com/a)"),
             "external link"),
            ("a c-reference no checklist row has",
             row(1, "one", "`shipped` x", "=", "=", "[doc](note.md) c99"),
             "c99 is not a checklist row"),
        )
        for case, line, expected in cases:
            with self.subTest(case=case):
                got = self.problems(line)
                self.assertTrue(any(expected in p for p in got), got)

    def test_the_join_rule_refuses_a_verdict_its_checklist_row_cannot_support(self) -> None:
        """todo and na cap at weaker/unmeasured/absent, partial caps at parity;
        a row citing several checklist rows is capped by the weakest of them."""
        cases = (
            ("a todo row claiming parity", row(1, "one", "`shipped` x", "=", "=",
                                               "[doc](note.md) c2")),
            ("an na row claiming parity", row(1, "one", "`n/a` x", "=", "=",
                                              "[doc](note.md) c3")),
            ("a partial row claiming stronger", row(1, "one", "`partial` x", "\u25b2", "=",
                                                    "[doc](note.md) c4")),
            ("the weakest cited row capping", row(1, "one", "`shipped` x", "\u25b2", "=",
                                                  "[doc](note.md) c1 c2")),
        )
        for case, line in cases:
            with self.subTest(case=case):
                got = self.problems(line)
                self.assertTrue(any("outruns" in p for p in got), got)
        # The message is the join: it names the row that capped the claim.
        with self.subTest(case="the refusal names the capping checklist row"):
            got = self.problems(row(1, "one", "`shipped` x", "\u25b2", "=",
                                    "[doc](note.md) c1 c2"))
            self.assertTrue(any("c2=todo" in p and "allowed" in p for p in got), got)

    def test_the_join_rule_allows_a_verdict_within_its_checklist_row(self) -> None:
        """The other side of the join: todo may be weaker or unmeasured, na may
        be unmeasured, and partial may reach parity - all no problem."""
        cases = (
            ("todo, weaker", row(1, "one", "`partial` x", "\u25bc", "=", "[doc](note.md) c2")),
            ("todo, unmeasured", row(1, "one", "`unproven` x", "?", "=", "[doc](note.md) c2")),
            ("na, unmeasured", row(1, "one", "`n/a` x", "\u00b7", "=", "[doc](note.md) c3")),
            ("partial, parity", row(1, "one", "`partial` x", "=", "=", "[doc](note.md) c4")),
        )
        for case, line in cases:
            with self.subTest(case=case):
                self.assertEqual(self.problems(line), [])


if __name__ == "__main__":
    unittest.main()
