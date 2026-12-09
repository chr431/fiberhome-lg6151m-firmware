"""Host unit tests for the checklist's quoted figures (AGENTS, project-state).

Two prose files copy the numbers tools/checklist/checklist.py computes. A guard
that cannot fail is not a guard, so the second test makes one stale on purpose.
"""
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "checklist"))

import checklist  # noqa: E402

CAP_PATTERN = (r"\*\*Capability:\*\*\s*(\d+) of (\d+) rows done", ("done", "total"))


class QuotedFiguresTest(unittest.TestCase):
    def setUp(self):
        self.items = checklist.merged(checklist.parse_matrix(), checklist.load_state())

    def test_the_live_tree_agrees_with_the_computed_figures(self):
        self.assertEqual(checklist.quoted_figures(self.items), [])

    def test_a_stale_number_is_an_error(self):
        stale = checklist.counts(self.items)["done"] - 1
        total = checklist.progress(self.items)["total"]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "AGENTS.md"
            path.write_text(
                "- **Capability:** %d of %d rows done." % (stale, total),
                encoding="utf-8")
            errors = checklist.quoted_figures(self.items, [(path, [CAP_PATTERN])])
        self.assertEqual(len(errors), 1, errors)
        self.assertIn("quotes done as %d" % stale, errors[0])

    def test_a_missing_figure_is_an_error(self):
        """A file that stops quoting the number is a defect too: nothing is checked."""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "project-state.md"
            path.write_text("no numbers here", encoding="utf-8")
            errors = checklist.quoted_figures(self.items, [(path, [CAP_PATTERN])])
        self.assertEqual(len(errors), 1, errors)
        self.assertIn("no quoted figure matches", errors[0])


if __name__ == "__main__":
    unittest.main()
