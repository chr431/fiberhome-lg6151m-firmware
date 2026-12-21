import pytest

pytestmark = [pytest.mark.gate, pytest.mark.docs, pytest.mark.needs('pillow')]

import datetime as dt
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "checklist"))

import checklist  # noqa: E402


class MatrixTests(unittest.TestCase):
    def test_frozen_inventory(self):
        rows = checklist.parse_matrix()
        self.assertEqual([r["id"] for r in rows], list(range(1, 76)))
        self.assertEqual(len({r["feature"] for r in rows}), 75)

    def test_areas_cover_every_row(self):
        for row in checklist.parse_matrix():
            self.assertNotEqual(row["area"], "Other", row["id"])
            self.assertIn(row["klass"], checklist.CLASS_WEIGHTS, row["id"])

    def test_area_boundaries(self):
        self.assertEqual(checklist.area_of(1), "Boot")
        self.assertEqual(checklist.area_of(5), "Boot")
        self.assertEqual(checklist.area_of(6), "Kernel")
        self.assertEqual(checklist.area_of(45), "Modem")
        self.assertEqual(checklist.area_of(72), "Reliability and cutover")
        self.assertEqual(checklist.area_of(73), "OpenWrt plane")
        self.assertEqual(checklist.area_of(74), "OpenWrt plane")
        self.assertEqual(checklist.area_of(75), "Stock round trip")


class StateTests(unittest.TestCase):
    def test_repository_state_is_complete_and_valid(self):
        matrix = checklist.parse_matrix()
        state = checklist.load_state()
        self.assertEqual(len(state), 75)
        self.assertEqual(checklist.validate(matrix, state), [])

    def test_missing_row_is_an_error(self):
        matrix = checklist.parse_matrix()
        state = checklist.load_state()
        state.pop(7)
        errors = checklist.validate(matrix, state)
        self.assertTrue(any("row 7: no state row" in e for e in errors), errors)

    def test_orphan_row_is_an_error(self):
        matrix = checklist.parse_matrix()
        state = checklist.load_state()
        state[99] = {"state": "done", "evidence": "x", "note": ""}
        errors = checklist.validate(matrix, state)
        self.assertTrue(any("row 99" in e for e in errors), errors)

    def test_done_needs_evidence(self):
        matrix = checklist.parse_matrix()
        state = checklist.load_state()
        state[1] = {"state": "done", "evidence": "", "note": ""}
        self.assertTrue(any("row 1" in e for e in checklist.validate(matrix, state)))

    def test_bad_state_word(self):
        matrix = checklist.parse_matrix()
        state = checklist.load_state()
        state[2] = {"state": "finished", "evidence": "x", "note": ""}
        self.assertTrue(any("invalid state" in e for e in checklist.validate(matrix, state)))

    def test_na_needs_note(self):
        matrix = checklist.parse_matrix()
        state = checklist.load_state()
        state[27] = {"state": "na", "evidence": "", "note": ""}
        self.assertTrue(any("na needs a note" in e for e in checklist.validate(matrix, state)))


class ViewTests(unittest.TestCase):
    def setUp(self):
        self.items = checklist.merged(checklist.parse_matrix(), checklist.load_state())

    def test_html_is_self_contained_and_complete(self):
        html = checklist.build_html(self.items, "2026-11-10 00:00 local")
        self.assertNotIn("__DATA__", html)
        self.assertIn("Export TSV", html)
        self.assertIn("localStorage", html)
        self.assertEqual(html.count('"klass":'), 75)
        for row_id in (1, 36, 72, 73, 75):
            self.assertIn('"id": %d' % row_id, html)

    def test_html_escapes_no_raw_script_break(self):
        html = checklist.build_html(self.items, "stamp")
        self.assertEqual(html.count("<script>"), 1)
        self.assertEqual(html.count("</script>"), 1)

    def test_png_renders(self):
        try:
            from PIL import Image  # noqa: F401
        except ImportError:
            self.skipTest("Pillow not installed")
        with tempfile.TemporaryDirectory() as td:
            path = checklist.build_png(self.items, "stamp", Path(td) / "c.png")
            self.assertTrue(path.is_file())
            self.assertGreater(path.stat().st_size, 1000)

    def test_progress_and_gaps(self):
        progress = checklist.progress(self.items)
        self.assertEqual(progress["total"], 75)
        gaps = checklist.must_gaps(self.items)
        self.assertTrue(all(g["klass"] == "must" and g["state"] not in ("done", "na")
                            for g in gaps))
        # the list is ordered blocked -> todo -> partial, then by id. Assert the
        # policy, not one row's state: a state word changes as work lands.
        rank = {"blocked": 0, "todo": 1, "partial": 2}
        keys = [(rank[g["state"]], g["id"]) for g in gaps]
        self.assertEqual(keys, sorted(keys))
        self.assertEqual(gaps[0]["id"], min(g["id"] for g in gaps if g["state"] == gaps[0]["state"]))


class BetaGateTests(unittest.TestCase):
    """The charter's beta criterion (section 5.1, 2026-12-03), as the tool judges it."""

    @staticmethod
    def item(row_id, state, klass="must"):
        return {"id": row_id, "feature": "row %d" % row_id, "state": state, "klass": klass,
                "area": "Test", "evidence": "", "note": ""}

    def test_the_table_names_must_rows_only(self):
        rows = checklist.parse_matrix()
        measured = checklist.parse_measured()
        self.assertTrue(measured)
        self.assertEqual(checklist.measure_problems(rows, measured), [])
        for row in rows:
            if row["id"] in measured:
                self.assertEqual(row["klass"], "must", row["id"])

    def test_a_table_row_that_is_not_a_must_row_is_an_error(self):
        rows = [{"id": 1, "feature": "a", "klass": "must"},
                {"id": 2, "feature": "b", "klass": "should"}]
        errors = " | ".join(checklist.measure_problems(rows, {1, 2, 3}))
        self.assertEqual(len(checklist.measure_problems(rows, {1, 2, 3})), 2)
        self.assertIn("row 2: b is a should row", errors)
        self.assertIn("row 3: not a matrix row", errors)

    def test_a_must_row_the_table_does_not_name_blocks_beta(self):
        # The default fails closed: an unlisted must row is functional.
        items = [self.item(2, "partial"), self.item(31, "todo"), self.item(36, "partial"),
                 self.item(52, "done"), self.item(75, "todo", "should")]
        self.assertEqual([i["id"] for i in checklist.beta_gaps(items, {2, 31})], [36])
        # The views' order inside the group too: todo before partial, then id.
        self.assertEqual([i["id"] for i in checklist.measure_gaps(items, {2, 31})], [31, 2])
        # A done row belongs to neither group, and a should row never does.
        self.assertEqual(checklist.beta_gaps([self.item(9, "done")], set()), [])
        self.assertEqual(checklist.measure_gaps([self.item(9, "todo", "should")], {9}), [])

    def test_the_summary_names_both_groups(self):
        items = [self.item(2, "partial"), self.item(36, "partial")]
        text = checklist.summary(items, {2})
        self.assertIn("beta gate: functional must rows open: 1", text)
        self.assertIn("finished during beta: measurement rows open: 1", text)
        self.assertIn("row 36", text)

    def test_the_page_judges_the_gate_on_every_item(self):
        items = [dict(self.item(2, "partial"), area="Boot"),
                 dict(self.item(36, "done"), area="WiFi")]
        html = checklist.build_html(items, "stamp", {2})
        self.assertIn('"measured": true', html)
        self.assertIn('"measured": false', html)
        self.assertIn("Beta gate:", html)

    def test_a_row_the_lead_decided_not_to_build_is_closed(self):
        # na carries its reason in the checklist; it is closed, not achieved,
        # so it holds neither gate open and counts in no done figure.
        items = [self.item(59, "partial"), self.item(72, "na"), self.item(71, "todo")]
        self.assertEqual([i["id"] for i in checklist.must_gaps(items)], [71, 59])
        self.assertEqual([i["id"] for i in checklist.beta_gaps(items, {71})], [59])
        self.assertEqual([i["id"] for i in checklist.measure_gaps(items, {71})], [71])
        progress = checklist.progress(items)
        self.assertEqual((progress["done"], progress["partial"]), (0, 1))

class EvidenceAndFreshnessTests(unittest.TestCase):
    """Rules added after the 2026-11-16 doc-drift audit."""

    def test_evidence_path_must_exist(self):
        matrix = checklist.parse_matrix()
        state = checklist.load_state()
        state[1] = dict(state[1], evidence="docs/reference/not-a-document.md")
        self.assertTrue(any("does not exist" in e for e in checklist.validate(matrix, state)))

    def test_evidence_may_not_point_at_a_retired_document(self):
        with tempfile.TemporaryDirectory() as td:
            retired = Path(td) / "docs" / "archive" / "retired.md"
            retired.parent.mkdir(parents=True)
            retired.write_text("# Retired\n", encoding="utf-8")
            orig_root = checklist.ROOT
            try:
                checklist.ROOT = Path(td)
                self.assertTrue(checklist._is_retired_doc(retired))
            finally:
                checklist.ROOT = orig_root

    def test_review_note_states_the_age(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "state.tsv"
            path.write_text("# reviewed: 2026-01-01\nid\tstate\tevidence\tnote\n", encoding="utf-8")
            note = checklist.review_note(path, dt.date(2026, 11, 16))
            self.assertIsNotNone(note)
            self.assertIn("2026-01-01", note)
            path.write_text("# reviewed: 2026-11-16\nid\tstate\tevidence\tnote\n", encoding="utf-8")
            self.assertIsNone(checklist.review_note(path, dt.date(2026, 11, 16)))

    def test_review_note_needs_the_line(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "state.tsv"
            path.write_text("id\tstate\tevidence\tnote\n", encoding="utf-8")
            self.assertIn("no '# reviewed:", checklist.review_note(path, dt.date(2026, 11, 16)))

    def test_the_repository_state_has_a_review_line(self):
        self.assertIsNotNone(checklist.review_date())


if __name__ == "__main__":
    unittest.main()
