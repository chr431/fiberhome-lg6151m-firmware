import csv
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import _common  # noqa: E402
import doccheck  # noqa: E402
import docindex  # noqa: E402


class GovernanceTests(unittest.TestCase):
    def test_front_matter_is_detected(self):
        self.assertTrue(_common.has_front_matter("---\nstatus: active\n---\n\n# Title\n"))
        self.assertFalse(_common.has_front_matter("# Title\n\nBody.\n"))

    def test_title_of_reads_heading(self):
        self.assertEqual(_common.title_of("# My Title\n\nBody.\n", "fallback"), "My Title")
        self.assertEqual(_common.title_of("No heading here.\n", "fallback"), "fallback")

    def test_the_front_door_stays_within_its_budget(self):
        """AGENTS.md is the file every round is tempted to add to.

        The budget is enforced by doccheck on every run; this is the same number
        from the same constant, so a reader of the suite sees the promise too.
        """
        lines = (ROOT / "AGENTS.md").read_text(encoding="utf-8").count("\n") + 1
        self.assertLessEqual(lines, doccheck.AGENTS_MAX_LINES,
                             "AGENTS.md is over its budget: move the detail to the document "
                             "that owns it")

    def test_the_docs_catalog_is_what_the_generator_builds(self):
        """docs/README.md's catalog block is tools/check/docindex.py's output.

        The two markers are that tool's interface: it reads the block between
        them and `--write` replaces it. What this judges is the generated
        catalogue itself - every non-archived document, titled from its `#`
        heading, in its section - so a stale or hand-edited block is the one
        finding, and a reader is pointed at the command that fixes it.
        """
        text = (ROOT / "docs" / "README.md").read_text(encoding="utf-8")
        if docindex.BEGIN not in text or docindex.END not in text:
            self.fail("docs/README.md has no DOCINDEX block for docindex.py to own")
        block = text.split(docindex.BEGIN, 1)[1].split(docindex.END, 1)[0].strip()
        self.assertEqual(block, docindex.build().strip(),
                         "the catalog is stale: run python tools/check/docindex.py --write")

    def test_binary_inventory_schema(self):
        path = ROOT / "docs" / "reference" / "binary-inventory.tsv"
        with path.open(encoding="utf-8", newline="") as fh:
            reader = csv.DictReader(fh, delimiter="\t")
            self.assertEqual(len(reader.fieldnames or []), 12)
            rows = list(reader)
        self.assertGreater(len(rows), 200)
        self.assertEqual({r["tier"] for r in rows}, {"B0", "B1", "B2", "B3", "B4"})

    def test_source_lock_hashes(self):
        path = ROOT / "sources.lock"
        with path.open(encoding="utf-8", newline="") as fh:
            rows = list(csv.DictReader(fh, delimiter="\t"))
        self.assertGreaterEqual(len(rows), 2)
        for row in rows:
            self.assertRegex(row["sha256"], r"^[0-9a-f]{64}$")

class DoccheckRuleTests(unittest.TestCase):
    """Rules for directory-as-status docs and device claims."""

    def test_docindex_excludes_archive(self):
        catalog = docindex.build()
        self.assertNotIn("0002-openwrt-mt6990-base.md", catalog)
        self.assertIn("0001-new-repository.md", catalog)

    def test_text_hygiene_rules(self):
        self.assertEqual(doccheck.text_hygiene_problems("docs/ok.md", b"# Ok\n"), [])
        self.assertTrue(doccheck.text_hygiene_problems("docs/中文.md", b"# Ok\n"))
        self.assertTrue(doccheck.text_hygiene_problems("docs/bom.md", b"\xef\xbb\xbf# Ok\n"))
        self.assertTrue(doccheck.text_hygiene_problems("docs/crlf.md", b"# Ok\r\n"))
        self.assertTrue(doccheck.text_hygiene_problems("docs/noeol.md", b"# Ok"))

    def test_language_rules_and_readme_exemption(self):
        self.assertEqual(doccheck.language_problems("docs/ok.md", "# Title\n\nEnglish body.\n"), [])
        self.assertEqual(
            doccheck.language_problems("docs/quote.md", "# Title\n\nSilkscreen: WAN 指示灯 (`LED-WAN`) and plenty of English text around it.\n"),
            [],
        )
        self.assertTrue(doccheck.language_problems("docs/bad.md", "# 中文标题\n\nBody.\n"))
        self.assertTrue(doccheck.language_problems("docs/zh.md", "# Title\n\n" + "中文内容" * 20 + "\n"))
        self.assertEqual(
            doccheck.language_problems("README.zh-CN.md", "# 中文说明\n\n" + "中文内容" * 20 + "\n"),
            [],
        )

    def test_naming_and_adr_uniqueness_rules(self):
        good = [
            "docs/adr/0001-init.md",
            "docs/archive/adr/0002-old.md",
            "docs/incidents/2026-12-01-panic.md",
            "docs/runbooks/recovery.md",
            "docs/releases/v5.0.0-beta.1.md",
            "docs/investigations/some-topic.md",
            "docs/reference/V5_PARITY_MATRIX.md",
            "docs/reference/board-facts.md",
        ]
        self.assertEqual(doccheck.naming_problems(good), [])
        self.assertTrue(doccheck.naming_problems(["docs/adr/no-number.md"]))
        self.assertTrue(doccheck.naming_problems(["docs/incidents/no-date.md"]))
        self.assertTrue(doccheck.naming_problems(["docs/runbooks/BadCase.md"]))
        self.assertTrue(doccheck.naming_problems(["docs/releases/beta1.md"]))
        dup = ["docs/adr/0002-new.md", "docs/archive/adr/0002-old.md"]
        self.assertTrue(any("duplicate ADR ID 0002" in e for e in doccheck.naming_problems(dup)))

    def test_device_claim_must_match_flash_state(self):
        body = "The device is on slot A\nrunning `5.0.0-alpha.19.dev.4`, restored on 2026-11-14."
        problems = doccheck.device_claim_problems("docs/reference/x.md", body, "5.0.0-alpha.23")
        self.assertEqual(len(problems), 1)
        self.assertIn("5.0.0-alpha.19", problems[0])
        self.assertIn("5.0.0-alpha.23", problems[0])
        ok = "The device is running `5.0.0-alpha.23` today."
        self.assertEqual(doccheck.device_claim_problems("docs/reference/x.md", ok, "5.0.0-alpha.23"), [])
        # a dated record may name the release it was written against
        self.assertEqual(
            doccheck.device_claim_problems("docs/releases/v5.0.0-alpha.19.md", body, "5.0.0-alpha.23"), [])

    def test_device_release_is_read_from_flash_state(self):
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "flash-state.tsv").write_text(
                "p26\t0123456789abcdef0123456789abcdef\t100\trootfs-5.0.0-beta.1.dev.2.squashfs\tnote\n",
                encoding="utf-8",
            )
            release = doccheck.device_release(Path(td))
            self.assertEqual(release, "5.0.0-beta.1.dev.2")
        # Absent flash-state.tsv returns None (clean checkout / CI)
        with tempfile.TemporaryDirectory() as empty_td:
            self.assertIsNone(doccheck.device_release(Path(empty_td)))

    def test_the_newest_row_is_what_slot_a_holds(self):
        """The ledger is chronological: the last p26 row owns the present.

        Reading the first row judged every claim against the oldest image in the
        file for as long as this check has existed; it only fired once something
        claimed a dev version (2026-11-22).
        """
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "flash-state.tsv").write_text(
                "p26\told\t1\trootfs-5.0.0-alpha.20.squashfs\tn\n"
                "p25\told\t1\tboot-old.img\tn\n"
                "p26\tnew\t2\trootfs-5.0.0-alpha.36.dev.7.squashfs\tn\n",
                encoding="utf-8")
            self.assertEqual(doccheck.device_release(Path(td)),
                             "5.0.0-alpha.36.dev.7")

    def test_the_newest_row_of_either_slot_is_what_the_device_runs(self):
        """A deploy writes the inactive slot (ADR-0050), so B's p39 is a claim too.

        Until 2026-12-03 only p26 rows were read, and the ledger said
        alpha.43.dev.2 while the box ran dev.3 on B.
        """
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "flash-state.tsv").write_text(
                "p26\tnew\t2\trootfs-5.0.0-alpha.43.dev.2.squashfs\tn\n"
                "p38\tnew\t2\tout/release/boot-g26.img\tn\n"
                "p39\tnew\t2\trootfs-5.0.0-alpha.43.dev.3.squashfs\tn\n",
                encoding="utf-8")
            self.assertEqual(doccheck.device_release(Path(td)), "5.0.0-alpha.43.dev.3")
            with open(Path(td) / "flash-state.tsv", "a", encoding="utf-8") as fh:
                fh.write("p26\tnew\t3\trootfs-5.0.0-alpha.43.dev.4.squashfs\tn\n")
            self.assertEqual(doccheck.device_release(Path(td)), "5.0.0-alpha.43.dev.4")

    def test_a_dev_image_claim_matches_a_dev_row(self):
        body = "The device is on slot A running `5.0.0-alpha.36.dev.7` today."
        self.assertEqual(doccheck.device_claim_problems(
            "docs/reference/x.md", body, "5.0.0-alpha.36.dev.7"), [])
        # ...and the base version is a different claim from the dev image.
        self.assertEqual(len(doccheck.device_claim_problems(
            "docs/reference/x.md", body, "5.0.0-alpha.36")), 1)

    def test_a_beta_or_rc_or_plain_image_is_a_claim_too(self):
        # The names are the charter's ladder; the gate used to know alpha only,
        # and would have gone silent at the first beta.
        with tempfile.TemporaryDirectory() as td:
            ledger = Path(td)
            for version in ("5.0.0-beta.1.dev.2", "5.0.0-rc.1", "5.0.0"):
                (ledger / "flash-state.tsv").write_text(
                    "p26\tnew\t2\trootfs-%s.squashfs\tn\n" % version, encoding="utf-8")
                self.assertEqual(doccheck.device_release(ledger), version)
                body = "The device is on slot B running `%s` today." % version
                self.assertEqual(doccheck.device_claim_problems(
                    "docs/reference/x.md", body, version), [])
                other = "5.0.0-alpha.99" if version != "5.0.0-alpha.99" else "5.0.0-beta.1"
                self.assertEqual(len(doccheck.device_claim_problems(
                    "docs/reference/x.md", body, other)), 1, version)


class AdrStatusRuleTests(unittest.TestCase):
    """An ADR states its status on one line beneath its title (audit B24).

    Four spellings and a template with no line at all: a new record could not
    be right by imitation, and a reader could not find the state without
    reading prose. The line is the state and the day the decision was taken;
    amendment and supersession stay pointers, not states.
    """

    def test_the_canonical_line_passes(self):
        for line in (
            "Status: **accepted 2026-12-09**",
            "Status: **accepted 2026-12-09** (Lead).",
            "Status: **proposed 2026-11-28**; landed in part on 2026-11-29.",
            "Status: **draft 2026-11-08**",
            "> Status: **accepted 2026-12-02** by the Lead. A top note may be a blockquote.",
        ):
            with self.subTest(line=line):
                body = f"# ADR-0001: a title\n\n{line}\n\n## Context\n\nBody.\n"
                self.assertEqual(doccheck.adr_status_problems("docs/adr/0001-x.md", body), [])

    def test_a_record_with_no_status_line_is_refused(self):
        for body in ("# ADR-0001: a title\n", "# ADR-0001: a title\n\n## Context\n\nBody.\n"):
            with self.subTest(body=body):
                problems = doccheck.adr_status_problems("docs/adr/0001-x.md", body)
                self.assertTrue(problems)
                self.assertIn("status line", problems[0])

    def test_the_line_must_be_the_first_thing_beneath_the_title(self):
        body = ("# ADR-0001: a title\n\n> **Amended by [ADR-0002](0002-y.md).**\n\n"
                "Status: **accepted 2026-12-09**\n")
        self.assertTrue(doccheck.adr_status_problems("docs/adr/0001-x.md", body))

    def test_a_date_that_is_not_a_calendar_day_is_refused(self):
        for day in ("2026-13-01", "2026-02-30", "09/12/2026", "2026-12-9"):
            with self.subTest(day=day):
                body = f"# ADR-0001: a title\n\nStatus: **accepted {day}**\n"
                self.assertTrue(doccheck.adr_status_problems("docs/adr/0001-x.md", body))

    def test_a_state_outside_the_closed_set_is_refused(self):
        body = "# ADR-0001: a title\n\nStatus: **ratified 2026-12-09**\n"
        problems = doccheck.adr_status_problems("docs/adr/0001-x.md", body)
        self.assertTrue(any("unknown ADR state" in problem for problem in problems))


if __name__ == "__main__":
    unittest.main()
