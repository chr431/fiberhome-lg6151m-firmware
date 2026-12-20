"""Host unit tests for tools/check/cvecheck.py, the SBOM/advisory gate.

Five methods, one per shape of what the gate decides:

  * the repository view - the committed tables pass their own gate, and every
    advisory row joins a component the SBOM states;
  * the normal path - a clean venue, silence about a component, an exception
    that still holds, a medium advisory below the threshold, and the report of
    a component whose version the SBOM cannot state;
  * the advisory disposition - each clause of the rule that refuses a view
    nobody settled (untriaged, unrated, unaccepted at both gating severities,
    cleared by version over an unversioned pin, stale), plus the age bound;
  * the tables and exceptions - a row that contradicts the SBOM or itself
    (no basis, a version over a commit pin, a bad header, a missing file
    named rather than traced), an exception for nothing, one that has run out;
  * the two surfaces an operator reads - the --json run record, and the
    refresh tool's refusal to write its draft into packages/ or to call an
    unbanded advisory anything but open.

Every venue is built under mkdtemp: the gate reads four files under a root, so
a test root is four small files and never a system path. Each refusal is a
subTest case, so a failure names the shape that broke.
"""
import contextlib
import datetime as dt
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))
sys.path.insert(0, str(ROOT / "tools" / "build"))

import cvecheck  # noqa: E402
import cve_refresh  # noqa: E402

TODAY = dt.date(2026, 11, 18)
SOURCE_HEADER = "name\turl\tref\tsha256\tlicense\tnotes\n"
COMPONENT_HEADER = "component\tadvisory_version\tfeed\tbasis\n"
ADVISORY_HEADER = ("advisory\tcomponent\tseverity\tstatus\taffects\tbasis\tsource\tchecked\n")
EXCEPTION_HEADER = "advisory\treason\towner\taccepted\texpires\n"


def build_venue(root: Path, sources: dict, components: str = "", advisories: str = "",
                exceptions: str = "") -> Path:
    """A tree with sources.lock and the three state tables; empty tables are headers only."""
    (root / "packages").mkdir(parents=True, exist_ok=True)
    body = "".join("%s\thttps://example.invalid/%s.tar.xz\t%s\t%s\tMIT\t-\n"
                   % (name, name, version, "0" * 64) for name, version in sources.items())
    (root / "sources.lock").write_text(SOURCE_HEADER + body, encoding="utf-8")
    (root / "packages" / "cve-components.tsv").write_text(
        "# components\n" + COMPONENT_HEADER + components, encoding="utf-8")
    (root / "packages" / "cve-advisories.tsv").write_text(
        "# advisories\n# refreshed: %s\n" % TODAY.isoformat() + ADVISORY_HEADER + advisories, encoding="utf-8")
    (root / "packages" / "cve-exceptions.tsv").write_text(
        "# exceptions\n" + EXCEPTION_HEADER + exceptions, encoding="utf-8")
    return root


@contextlib.contextmanager
def venue(**tables):
    """A venue under mkdtemp: sources.lock plus the state tables a case needs."""
    with tempfile.TemporaryDirectory() as td:
        yield build_venue(Path(td), tables.pop("sources", {"alpha-1.0": "1.0"}), **tables)


def adv(ident: str = "CVE-2026-0001", component: str = "alpha-1.0", severity: str = "high",
        status: str = "applies", basis: str = "reachable",
        checked: str = "2026-11-18") -> str:
    """One advisory row: the range is always stated, the review is this one."""
    return ("%s\t%s\t%s\t%s\tintroduced=0\t%s\treviewed\t%s\n"
            % (ident, component, severity, status, basis, checked))


def exc(ident: str = "CVE-2026-0001", reason: str = "no patch upstream; reachable only "
        "from the LAN", owner: str = "security", accepted: str = "2026-11-18",
        expires: str = "2999-12-31") -> str:
    """One exception row, accepted by the security owner."""
    return "%s\t%s\t%s\t%s\t%s\n" % (ident, reason, owner, accepted, expires)


def rules(errors) -> list:
    return [rule for rule, _message in errors]


def refused(root: Path) -> list:
    """The (rule, message) pairs the gate refuses this tree with, judged on TODAY."""
    return cvecheck.run(root, TODAY)[-1]


def run_cli(root: Path, *extra: str):
    return subprocess.run([sys.executable, str(ROOT / "tools" / "check" / "cvecheck.py"),
                           "--root", str(root), *extra], capture_output=True, text=True)


class RepositoryViewTests(unittest.TestCase):
    def test_the_repository_view_passes_its_own_gate(self):
        """The committed tables are judged by the rule they state (read-only),
        and the join holds: every advisory names a component the SBOM lists and
        none is left open for a reader to triage."""
        with self.subTest(case="the committed tables are clean"):
            _sbom, _components, _advisories, _exceptions, errors = cvecheck.run(
                ROOT, dt.date.today())
            self.assertEqual(errors, [])
        with self.subTest(case="every advisory row joins the SBOM"):
            sbom = cvecheck.parse_sbom(ROOT / "sources.lock")
            for row in cvecheck.advisory_rows(ROOT / "packages" / "cve-advisories.tsv"):
                self.assertIn(row["component"], sbom, row["advisory"])
                self.assertNotEqual(row["status"], "open", row["advisory"])


class NormalPathTests(unittest.TestCase):
    def test_a_venue_with_nothing_to_report_passes(self):
        """What a pass looks like: a clean tree and its OK line, silence about a
        component, an exception that has not expired accepting a high advisory,
        a medium advisory below the threshold recorded rather than failed, an
        unversioned component accepted as applying, and the unversioned report."""
        with self.subTest(case="a clean venue"):
            with venue() as root:
                proc = run_cli(root)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn("cvecheck: OK (1 components, 0 advisories, 0 exceptions)",
                              proc.stdout)
        with self.subTest(case="silence about a component is not a finding"):
            with venue(sources={"alpha-1.0": "1.0", "beta-2.0": "2.0"},
                       components="alpha-1.0\tsbom\t-\t-\n") as root:
                self.assertEqual(run_cli(root).returncode, 0)
                self.assertEqual(refused(root), [])
        with self.subTest(case="an unexpired exception accepts a high advisory"):
            with venue(advisories=adv(), exceptions=exc()) as root:
                self.assertEqual(refused(root), [])
                self.assertEqual(run_cli(root).returncode, 0)
        with self.subTest(case="a medium advisory below the threshold is recorded"):
            with venue(advisories=adv(severity="medium")) as root:
                self.assertEqual(refused(root), [])
        with self.subTest(case="an unversioned component may be accepted as applying"):
            with venue(sources={"gamma-abc": "0" * 39 + "a"},
                       components="gamma-abc\tunknown\t-\tthe pin is a commit\n",
                       advisories=adv(component="gamma-abc", severity="medium")) as root:
                self.assertEqual(refused(root), [])
        with self.subTest(case="a component the SBOM cannot state a version for is reported"):
            with venue(sources={"alpha-1.0": "1.0", "gamma-abc": "deadbeef" * 5},
                       components="gamma-abc\tunknown\t-\tthe pin is a commit\n") as root:
                proc = run_cli(root)
                self.assertEqual(proc.returncode, 0, proc.stdout)
                self.assertIn("1 of 2 components have no version the SBOM can state: gamma-abc",
                              proc.stdout)


class AdvisoryRuleTests(unittest.TestCase):
    def test_an_advisory_the_view_has_not_settled_is_refused(self):
        """Each advisory clause of the rule: open is untriaged, applies at an
        unknown severity is unrated, applies at high or critical needs an
        accepted exception, a row naming a component the SBOM lacks is an
        orphan, a version clearance needs a version, and an aged judgement is
        stale - with the remedy, and with the bound it is aged by."""
        cases = (
            ("an open advisory nobody triaged",
             {"advisories": adv(severity="high", status="open", basis="-")},
             "advisory-untriaged"),
            ("an applied advisory nobody rated",
             {"advisories": adv(severity="unknown")}, "advisory-unrated"),
            ("a high advisory applying with no exception",
             {"advisories": adv(severity="high")}, "advisory-unaccepted"),
            ("a critical advisory applying with no exception",
             {"advisories": adv(severity="critical")}, "advisory-unaccepted"),
            ("an advisory for a component the SBOM does not list",
             {"advisories": adv(component="beta-9.9", severity="medium",
                                status="not-affected")}, "component-orphan"),
            ("a clearance by version over an unversioned component",
             {"sources": {"gamma-abc": "0" * 39 + "a"},
              "components": "gamma-abc\tunknown\t-\tthe pin is a commit\n",
              "advisories": adv(component="gamma-abc", severity="medium",
                                status="not-affected")},
             "unversioned-clearance"),
            ("a judgement older than the bound",
             {"advisories": adv(severity="low", status="fixed", basis="patched upstream",
                                checked=(TODAY - dt.timedelta(
                                    days=cvecheck.MAX_ADVISORY_AGE_DAYS + 1)).isoformat())},
             "advisory-stale"),
        )
        for case, tables, expected in cases:
            with self.subTest(case=case), venue(**tables) as root:
                self.assertEqual(rules(refused(root)), [expected])
        with self.subTest(case="the stale refusal names the remedy"):
            old = (TODAY - dt.timedelta(days=cvecheck.MAX_ADVISORY_AGE_DAYS + 1)).isoformat()
            with venue(advisories=adv(severity="low", status="fixed",
                                      basis="patched upstream", checked=old)) as root:
                errors = refused(root)
                self.assertTrue(any("make cve-refresh" in message for _rule, message in errors),
                                errors)
        with self.subTest(case="a judgement exactly at the bound is not stale"):
            self.assertEqual(cvecheck.MAX_ADVISORY_AGE_DAYS, 120,
                             "the charter's quarterly refresh plus a month")
            bound = (TODAY - dt.timedelta(days=cvecheck.MAX_ADVISORY_AGE_DAYS)).isoformat()
            with venue(advisories=adv(severity="low", status="fixed",
                                      basis="patched upstream", checked=bound)) as root:
                self.assertEqual(refused(root), [])
        with self.subTest(case="the CLI exits 1 and names the first rule"):
            with venue(advisories=adv(severity="high", status="open", basis="-")) as root:
                proc = run_cli(root)
                self.assertEqual(proc.returncode, 1)
                self.assertIn("advisory-untriaged", proc.stdout)
                self.assertIn("first rule: advisory-untriaged", proc.stdout)


class TableRuleTests(unittest.TestCase):
    def test_a_table_or_an_exception_that_contradicts_itself_is_refused(self):
        """The state files: a triaged row states its basis, a component may not
        claim a version the SBOM pin cannot state, an exception must name a
        real advisory and must not have run out - and a file that is missing or
        headed wrong is named as the table clause, never traced."""
        cases = (
            ("a triaged row that states no basis",
             {"advisories": adv(severity="low", status="not-affected", basis="-")}, "table"),
            ("a component claiming a version over a commit pin",
             {"sources": {"gamma-abc": "0" * 39 + "a"},
              "components": "gamma-abc\tsbom\t-\t-\n"}, "table"),
            ("an exception naming no advisory row",
             {"exceptions": exc(ident="CVE-2026-0999")}, "exception-invalid"),
            ("an exception that has run out",
             {"advisories": adv(), "exceptions": exc(accepted="2020-01-01",
                                                     expires="2020-06-30")},
             "exception-expired"),
        )
        for case, tables, expected in cases:
            with self.subTest(case=case), venue(**tables) as root:
                self.assertEqual(rules(refused(root)), [expected])
        with self.subTest(case="a version claimed over a commit pin says why"):
            with venue(sources={"gamma-abc": "0" * 39 + "a"},
                       components="gamma-abc\tsbom\t-\t-\n") as root:
                errors = refused(root)
                self.assertTrue(any("not a release version" in message
                                    for _rule, message in errors), errors)
        with self.subTest(case="an expired exception is what the CLI reports"):
            with venue(advisories=adv(),
                       exceptions=exc(accepted="2020-01-01", expires="2020-06-30")) as root:
                proc = run_cli(root)
                self.assertEqual(proc.returncode, 1)
                self.assertIn("exception-expired", proc.stdout)
        with self.subTest(case="a missing state file is named, not traced"):
            with venue() as root:
                (root / "packages" / "cve-exceptions.tsv").unlink()
                proc = run_cli(root)
                self.assertEqual(proc.returncode, 1)
                self.assertIn("cvecheck: table: cve-exceptions.tsv: missing state file",
                              proc.stdout)
                self.assertNotIn("Traceback", proc.stdout + proc.stderr)
        with self.subTest(case="a bad header is named"):
            with venue() as root:
                (root / "packages" / "cve-advisories.tsv").write_text(
                    "# advisories\nadvisory\tcomponent\n", encoding="utf-8")
                proc = run_cli(root)
                self.assertEqual(proc.returncode, 1)
                self.assertIn("cvecheck: table:", proc.stdout)


class RecordAndDraftTests(unittest.TestCase):
    def test_the_run_record_and_the_refresh_draft(self):
        """The two surfaces around the gate: the --json record an evidence
        directory keeps, and the fetch tool's draft - which refuses to land in
        packages/, writes a row open and unbased with the feed's band, and bands
        a CVSS vector the way the spec's own examples say."""
        with self.subTest(case="the --json record states the run"):
            with venue(components="alpha-1.0\tsbom\tDebian:13/alpha\t-\n",
                       advisories=adv(), exceptions=exc()) as root:
                proc = run_cli(root, "--json", str(root / "run.json"))
                self.assertEqual(proc.returncode, 0, proc.stdout)
                record = json.loads((root / "run.json").read_text(encoding="utf-8"))
                self.assertEqual(record["verdict"], "ok")
                self.assertEqual(record["counts"], {"components": 1, "advisories": 1,
                                                    "exceptions": 1, "errors": 0})
                self.assertEqual(record["components"][0]["advisory_version"], "sbom")
                self.assertEqual(record["advisories"][0]["exception"], "2999-12-31")
        with self.subTest(case="the draft refuses to land in packages/"):
            with venue() as root:
                proc = subprocess.run(
                    [sys.executable, str(ROOT / "tools" / "build" / "cve_refresh.py"),
                     "--root", str(root), "--out", "packages/cve-advisories.tsv"],
                    capture_output=True, text=True)
                self.assertEqual(proc.returncode, 1)
                self.assertIn("refusing to write a draft into packages/", proc.stderr)
                committed = (root / "packages" / "cve-advisories.tsv").read_text(
                    encoding="utf-8")
                self.assertEqual(committed.count("advisory\tcomponent"), 1,
                                 "the committed view was left as it was")
        with self.subTest(case="a draft row is open and carries the feed's band"):
            entry = {"id": "CVE-2026-0010",
                     "severity": [{"type": "CVSS_V3",
                                   "score": "CVSS:3.1/AV:A/AC:L/PR:N/UI:N/S:U/C:L/I:N/A:N"}],
                     "affected": [{"package": {"ecosystem": "Debian:13", "name": "alpha"},
                                   "ranges": [{"type": "ECOSYSTEM",
                                               "events": [{"introduced": "0"}]}]}]}
            row = cve_refresh.rows_for(entry, "alpha-1.0", "Debian:13", "alpha", "2026-11-18")
            self.assertEqual(row["status"], "open")
            self.assertEqual(row["basis"], "-")
            self.assertEqual(row["severity"], "medium")
            self.assertEqual(row["affects"], "introduced=0")
        with self.subTest(case="the cvss bands match the spec's examples"):
            cases = {
                "CVSS:3.1/AV:L/AC:L/PR:H/UI:N/S:U/C:N/I:N/A:H": (4.4, "medium"),
                "CVSS:3.1/AV:N/AC:L/PR:N/UI:N/S:U/C:N/I:N/A:L": (5.3, "medium"),
                "CVSS:3.1/AV:N/AC:H/PR:N/UI:N/S:C/C:N/I:H/A:N": (6.8, "medium"),
                "CVSS:3.1/AV:N/AC:L/PR:N/UI:N/S:C/C:H/I:H/A:H": (10.0, "critical"),
                "CVSS:3.1/AV:N/AC:L/PR:N/UI:N/S:U/C:H/I:H/A:H": (9.8, "critical"),
            }
            for vector, (score, band) in cases.items():
                self.assertEqual(cve_refresh.base_score(vector), score, vector)
                self.assertEqual(cve_refresh.severity_band(vector), band, vector)
            self.assertEqual(cve_refresh.severity_band(None), "unknown")
            self.assertEqual(cve_refresh.severity_band("CVSS:4.0/AV:N"), "unknown")
        with self.subTest(case="an empty advisory table without refreshed date fails stale"):
            with venue() as root:
                (root / "packages" / "cve-advisories.tsv").write_text(
                    "# advisories\n" + ADVISORY_HEADER, encoding="utf-8")
                self.assertIn("advisory-stale", rules(refused(root)))


if __name__ == "__main__":
    unittest.main()
