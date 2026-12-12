"""Host unit tests for tools/check/healthcheck.py, the health registry gate.

Five methods, one per shape of the gate's judgement, each carrying every
refusal that shape has as a subTest case so a failure names what broke:

  * the repository's registry passes every rule, and fits the process roster;
  * the registry carries the promises the plane depends on - a proc: row per
    manifest, the free-space floor the storage table owns, the bus-refusal
    row's eq: bound, and the liveness row's restart verb;
  * a registry that breaks a rule is refused - a proc: row naming no
    manifest, an argv0: row shadowing a supervised unit, a stats: row
    without an eq: bound, a manifest with no row, a fact with no producer, a
    restart naming no manifest, a kind outside the set, a detection promise
    under cadence+dwell, and a roster that cannot fit;
  * the parser - a venue TSV derives its detection promise, a CRLF registry
    is refused, and a #default that is not a column is refused;
  * the coverage table - rectangular, every manifest and every boot-chain
    process named with the row that judges it, and the supervisor itself.

Most methods judge the registry as committed, because the defects they guard
reached a device (dev.8's CRLF registry, web.serve's lost verb, the 17th
roster row); the parser builds its own venue under mkdtemp.
"""
import re
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import healthcheck  # noqa: E402


class RegistryTest(unittest.TestCase):
    def test_the_repository_registry_passes_every_rule(self):
        rows, rate = healthcheck.parse_table()
        manifests = healthcheck.parse_manifests()
        reserve, partition = healthcheck.parse_storage_scalars()
        with self.subTest(case="the registry has rows"):
            self.assertTrue(rows, "the registry parsed no rows")
        with self.subTest(case="the ledger rate limit is set"):
            self.assertGreater(rate, 0, "rate_rows_per_min is not set")
        with self.subTest(case="check() finds no error"):
            self.assertEqual(healthcheck.check(rows, rate, manifests, reserve, partition), [])
        with self.subTest(case="the registry fits the process roster"):
            self.assertEqual(healthcheck.roster_capacity(rows), [])

    def test_the_registry_carries_the_promises_the_plane_depends_on(self):
        """Each promise was bought on the box: a manifest covered only by name
        (2026-11-18), the free-space floor with one owner, the bus-refusal
        claim, and web.serve's verb, absent on 2026-11-23 at 10:37:13. The
        process row is green for as long as the daemon lives, so the liveness
        row is the only one that can see a stopped loop."""
        rows, _ = healthcheck.parse_table()
        manifests = healthcheck.parse_manifests()
        by_id = {r["id"]: r for r in rows}
        with self.subTest(case="every manifest has a proc: row"):
            self.assertTrue(manifests, "no manifests found: the coverage gate measures nothing")
            proc_units = {r["observe"][5:] for r in rows if r["observe"].startswith("proc:")}
            for name in manifests:
                self.assertIn(name, proc_units, "manifest %s has no proc:%s row" % (name, name))
        with self.subTest(case="the free-space floor is the storage table's"):
            reserve, partition = healthcheck.parse_storage_scalars()
            row = by_id.get("data.free")
            self.assertIsNotNone(row, "the data.free row is the free-space contract")
            self.assertEqual(row["expect"], "lt:%d" % (partition - reserve))
        with self.subTest(case="the bus-refusal row reads the bus telemetry"):
            row = by_id.get("table.rejected")
            self.assertIsNotNone(row, "table.rejected is the bus-refusal claim")
            self.assertEqual(row["observe"], "stats:rejected")
            self.assertTrue(row["expect"].startswith("eq:"), row["expect"])
        with self.subTest(case="the liveness row asks for the restart"):
            row = by_id.get("web.serve")
            self.assertIsNotNone(row, "web.serve is the GUI's liveness row")
            self.assertEqual(row["observe"], "age:/run/v5/web.serve")
            self.assertEqual(row["verb"], "restart:v5webd")
            self.assertIn("v5webd", manifests, "restart:v5webd names no manifest")

    def test_a_registry_that_breaks_a_rule_is_refused(self):
        rows, rate = healthcheck.parse_table()
        manifests = healthcheck.parse_manifests()
        reserve, partition = healthcheck.parse_storage_scalars()
        cases = (
            ("a proc: row naming no manifest",
             lambda rs: [dict(r, observe="proc:ghost") if r["observe"].startswith("proc:") else r
                         for r in rs],
             "proc:ghost names no manifest"),
            ("an argv0: row shadowing a supervised unit",
             lambda rs: [dict(r, observe="argv0:v5netd") if r["id"] == "service.v5netd" else r
                         for r in rs],
             "argv0:v5netd is a supervised unit"),
            ("a stats: row without an eq: bound",
             lambda rs: [dict(r, expect="lt:1") if r["observe"].startswith("stats:") else r
                         for r in rs],
             "eq: value"),
            ("a fact with no producer",
             lambda rs: [dict(r, producer="-") if r["observe"].startswith("fact:") else r
                         for r in rs],
             "no producer"),
            ("a restart naming no manifest",
             lambda rs: [dict(r, verb="restart:ghost") if r["verb"].startswith("restart:") else r
                         for r in rs],
             "names no manifest"),
            ("a kind outside the set",
             lambda rs: [dict(rs[0], kind="vibe")] + rs[1:],
             "kind vibe"),
            ("a detection promise under cadence+dwell",
             lambda rs: [dict(r, max_detect_ms="1") if r["cadence"] != "event" else r
                         for r in rs],
             "under cadence+dwell"),
        )
        for case, mutate, expected in cases:
            with self.subTest(case=case):
                errors = healthcheck.check(mutate([dict(r) for r in rows]), rate, manifests,
                                           reserve, partition)
                self.assertTrue(any(expected in e for e in errors), errors)
        with self.subTest(case="a manifest with no row"):
            errors = healthcheck.check(rows, rate, dict(manifests, ghost="v5ghost"),
                                       reserve, partition)
            self.assertTrue(any("ghost" in e for e in errors), errors)
        with self.subTest(case="a roster that cannot fit the registry"):
            # The cap is read from the C header, its one owner, and exceeded by one:
            # a row past it reads "no identity" and never judges anything.
            cap_text = (ROOT / "src" / "common" / "lg_proc.h").read_text(encoding="utf-8")
            cap = int(re.search(r"#define\s+LG_PROC_ROSTER_MAX\s+(\d+)", cap_text).group(1))
            need = sum(1 for r in rows if r["observe"].startswith(("proc:", "argv0:")))
            padded = rows + [dict(rows[0], id="service.padding")] * (cap - need + 1)
            errors = healthcheck.roster_capacity(padded)
            self.assertTrue(any("roster slots" in e for e in errors), errors)
        with self.subTest(case="a registry exceeding V5_HEALTH_MAX_CHECKS is refused"):
            h_text = (ROOT / "src" / "v5health" / "v5health.h").read_text(encoding="utf-8")
            h_cap = int(re.search(r"#define\s+V5_HEALTH_MAX_CHECKS\s+(\d+)", h_text).group(1))
            too_many = rows + [dict(rows[0], id="check.pad.%d" % i, observe="fact:pad.%d" % i)
                               for i in range(h_cap - len(rows) + 1)]
            errors = healthcheck.roster_capacity(too_many)
            self.assertTrue(any("V5_HEALTH_MAX_CHECKS" in e for e in errors), errors)


class ParserTest(unittest.TestCase):
    def test_the_parser_reads_exact_bytes_and_derives_the_promise(self):
        """A CRLF registry is a boot failure, not a formatting preference:
        dev.8 (2026-11-25) booted with v5health in backoff after 27 restarts
        because this gate read the file with universal newlines and passed a
        Windows-written registry whose last column was "-\\r"."""
        with self.subTest(case="a venue table derives its detection promise"):
            with tempfile.TemporaryDirectory() as td:
                table = Path(td) / "checks.tsv"
                # bytes, not write_text: the text form writes CRLF on Windows,
                # and the gate now refuses that on purpose.
                table.write_bytes(
                    b"#default dwell_ms 250\n"
                    b"#rate_rows_per_min 3\n"
                    b"id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\n"
                    b"test.one\tprocess\tL1\tpresent\tproc:v5state\t-\t-\n")
                rows, rate = healthcheck.parse_table(table)
                self.assertEqual(rate, 3)
                self.assertEqual(len(rows), 1)
                row = rows[0]
                self.assertEqual(row["dwell_ms"], "250")
                self.assertEqual(row["cadence"], "1000")
                # Derived: max_detect defaults to cadence + dwell (the promise a
                # display may quote), staleness to three cadences.
                self.assertEqual(row["max_detect_ms"], "1250")
                self.assertEqual(row["staleness_ms"], "3000")
        with self.subTest(case="a CRLF registry is refused"):
            with tempfile.TemporaryDirectory() as td:
                table = Path(td) / "checks.tsv"
                table.write_bytes(b"id\tkind\nwifi.ap\tclaim\t-\r\n")
                with self.assertRaises(SystemExit) as ctx:
                    healthcheck.parse_table(table)
                self.assertIn("CRLF", str(ctx.exception))
        with self.subTest(case="a #default that is not a column is refused"):
            with tempfile.TemporaryDirectory() as td:
                table = Path(td) / "checks.tsv"
                table.write_text("#default vibes high\n", encoding="utf-8")
                with self.assertRaises(SystemExit) as ctx:
                    healthcheck.parse_table(table)
                self.assertIn("is not a column", str(ctx.exception))


class CoverageTableTest(unittest.TestCase):
    def test_the_coverage_table_names_every_resident(self):
        rows, _ = healthcheck.parse_table()
        manifests = healthcheck.parse_manifests()
        lines = healthcheck.coverage_rows(rows, manifests)
        header, entries = lines[0], lines[1:]
        components = {line[0]: line for line in entries}
        with self.subTest(case="the table is rectangular"):
            self.assertTrue(header, "the coverage table has no header row")
            self.assertEqual({len(line) for line in lines}, {len(header)},
                             "a coverage row is not the header's width")
        with self.subTest(case="every manifest is named with the row that judges it"):
            by_unit = {r["observe"][5:]: r for r in rows if r["observe"].startswith("proc:")}
            for name in manifests:
                self.assertIn(name, components, "manifest %s is not in the coverage table" % name)
                self.assertEqual(components[name][1], "v5super (.svc manifest)",
                                 "%s is attributed to no supervisor" % name)
                self.assertEqual(components[name][2], by_unit.get(name, {}).get("id"),
                                 "manifest %s is not joined to the row that judges it" % name)
        with self.subTest(case="every boot-chain process is named with its row"):
            argv0_rows = {r["observe"][6:].rsplit("/", 1)[-1]: r for r in rows
                          if r["observe"].startswith("argv0:")}
            self.assertTrue(argv0_rows, "the boot-chain processes lost their rows")
            for token, row in argv0_rows.items():
                self.assertIn(token, components,
                              "the process %s is not in the coverage table" % token)
                self.assertEqual(components[token][2], row["id"])
        with self.subTest(case="the supervisor itself is in the table"):
            self.assertIn("v5super", [line[0] for line in entries],
                          "the supervisor itself is supervised by init")


if __name__ == "__main__":
    unittest.main()
