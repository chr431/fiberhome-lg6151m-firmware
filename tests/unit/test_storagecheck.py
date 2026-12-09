"""Host unit tests for tools/check/storagecheck.py, the storage budget gate.

Four methods, one per shape of the gate's judgement, each carrying every
refusal that shape has as a subTest case so a failure names what broke:

  * the repository's table passes both halves - the arithmetic, and every
    /data/v5 writer named in tracked code having a class or a SMALL reason;
  * the arithmetic refuses a budget that does not fit the disk - caps past
    total_cap_bytes, a budget past the partition, a reserve over a quarter
    of it;
  * a malformed class is refused - a path outside /data, a cap that is not
    positive, a class that neither yields nor is counted, a negative
    evict_order, a duplicate name;
  * the table's parser over a venue TSV - the scalars, a seven-cell row, and
    a row of the wrong width refused with what it expects.

The first two judge the table as committed, because a budget that does not
fit the disk it describes is the defect the gate exists for; the parser
builds its own venue under mkdtemp.
"""
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import storagecheck  # noqa: E402


class BudgetTableTest(unittest.TestCase):
    def test_the_repository_table_passes_both_halves(self):
        with self.subTest(case="the arithmetic holds"):
            reserve, total, partition, classes = storagecheck.parse_table()
            self.assertTrue(classes, "the table parsed no class rows")
            self.assertEqual(storagecheck.check(reserve, total, partition, classes), [])
        with self.subTest(case="no writer escapes the table"):
            _, _, _, classes = storagecheck.parse_table()
            self.assertEqual(storagecheck.uncovered_writers(classes), [])

    def test_the_arithmetic_refuses_a_budget_that_does_not_fit(self):
        reserve, total, partition, classes = storagecheck.parse_table()
        with self.subTest(case="caps summing past total_cap_bytes"):
            past = [dict(classes[0], cap=total)] + classes[1:]
            errors = storagecheck.check(reserve, total, partition, past)
            self.assertTrue(any("past total_cap_bytes" in e for e in errors), errors)
        with self.subTest(case="the budget not fitting the partition"):
            errors = storagecheck.check(len(classes), partition, partition, classes)
            self.assertTrue(any("does not fit" in e for e in errors), errors)
        with self.subTest(case="a reserve over a quarter of the partition"):
            errors = storagecheck.check(partition // 2, total, partition, classes)
            self.assertTrue(any("over a quarter" in e for e in errors), errors)

    def test_a_malformed_class_is_refused(self):
        reserve, total, partition, classes = storagecheck.parse_table()
        cases = (
            ("a path outside /data", {"path": "data/v5/x"}, "not under /data"),
            ("a cap that is not positive", {"cap": 0}, "cap must be positive"),
            ("neither yielding nor counted", {"keep": 0, "order": 0}, "unbounded"),
            ("a negative evict_order", {"order": -1}, "evict_order must be >= 0"),
        )
        for case, change, expected in cases:
            with self.subTest(case=case):
                bad = [dict(classes[0], **change)] + classes[1:]
                errors = storagecheck.check(reserve, total, partition, bad)
                self.assertTrue(any(expected in e for e in errors), errors)
        with self.subTest(case="a duplicate class name"):
            errors = storagecheck.check(reserve, total, partition, classes + [dict(classes[0])])
            self.assertTrue(any("duplicate name" in e for e in errors), errors)

    def test_the_parser_reads_the_scalars_and_a_seven_cell_row(self):
        with self.subTest(case="a venue table"):
            with tempfile.TemporaryDirectory() as td:
                path = Path(td) / "classes.tsv"
                path.write_text(
                    "#reserve_bytes\t1024\n#total_cap_bytes\t4096\n#partition_bytes\t1048576\n"
                    "class\tpath\tglob\tcap_bytes\tkeep_newest\tevict_order\towner\n"
                    "x\t/data/v5/x\t*\t1024\t1\t1\ttest\n", encoding="utf-8")
                reserve, total, partition, classes = storagecheck.parse_table(path)
                self.assertEqual((reserve, total, partition), (1024, 4096, 1048576))
                self.assertEqual([c["name"] for c in classes], ["x"])
        with self.subTest(case="a class row of the wrong width is refused"):
            with tempfile.TemporaryDirectory() as td:
                path = Path(td) / "classes.tsv"
                path.write_text("#reserve_bytes\t1024\n"
                                "class\tpath\tglob\tcap_bytes\n", encoding="utf-8")
                with self.assertRaises(SystemExit) as ctx:
                    storagecheck.parse_table(path)
                self.assertIn("7 fields", str(ctx.exception))


if __name__ == "__main__":
    unittest.main()
