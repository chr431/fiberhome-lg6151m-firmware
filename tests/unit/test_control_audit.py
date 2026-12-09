"""A control apply leaves a start row before its child can hang.

The 2026-11-23 wedge stopped the GUI serve loop inside a control apply and
left no row at all, because the ledger only wrote on completion (wedge open
item 4). The start row names the domain that was in flight even when the
answer never comes; the completion row still follows on the normal path.

Both are held where a host can still see them: the apply path has no host venue
(it forks the engine and waits), so what stands here is that the start row is
written before the job slot is marked used, and that every row the daemon writes
still has the ledger's five columns and a result word the column can carry. A
row broken either way stops `ctl_last` answering /api/v1/control from the same
file.
"""
import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SOURCE = REPO / "src" / "v5webd" / "v5webd.c"

# ts_ms, domain, changed, result, reverted - what ctl_audit writes and ctl_last
# splits on tabs.
COLUMNS = 5


def audit_calls(text: str) -> list[list[str]]:
    """Every ctl_audit(...) call, as the arguments it passes."""
    return [body.split(",") for body in re.findall(r"ctl_audit\((.*?)\);", text)]


class ControlStartRowTest(unittest.TestCase):
    def setUp(self):
        self.text = SOURCE.read_text(encoding="utf-8")

    def test_a_start_row_is_written_before_the_child_state(self):
        marker = "ctl_audit(d, dom->name, \"-\", \"started\", 0);"
        call = self.text.index(marker)
        job = self.text.index("job->used = 1;", call)
        self.assertLess(call, job)

    def test_every_row_has_the_ledgers_columns_and_a_word_the_column_can_hold(self):
        calls = audit_calls(self.text)
        self.assertTrue(calls, "ctl_audit is still called")
        for args in calls:
            self.assertEqual(len(args), COLUMNS, "a row is five columns: %r" % (args,))
            # The result column holds one bare word - ctl_last splits the row
            # on tabs and shows the field, so a space or a tab in it moves the
            # columns the GUI reads.
            words = re.findall(r'"([^"]*)"', args[3])
            self.assertTrue(words, "the result column is a literal: %r" % (args,))
            for word in words:
                self.assertRegex(word, r"^[a-z]+$", "not a ledger word: %r" % word)

    def test_the_apply_path_still_writes_its_start_and_completion_rows(self):
        # The two rows the wedge left out: the start row names the domain in
        # flight, the completion row names what changed. Both must survive; the
        # words between them are the ledger's.
        words = {w for args in audit_calls(self.text) for w in re.findall(r'"([^"]*)"', args[3])}
        self.assertLessEqual({"started", "ok"}, words)


if __name__ == "__main__":
    unittest.main()
