"""Host tests for tools/test/svc_probe.py (the client-side outage sampler).

The tool is the client half of the reliability contract (R3.1-R3.4), so what is
tested here is the judgement, not the plumbing: two consecutive failures are an
outage and one is not, the three bands are the contract's, an upstream outage is
excluded, a planned reboot is excluded by marker, and a clean run still leaves a
daily row with its probe count (an empty ledger would read as "no data", not as
"no outage").
"""
from __future__ import annotations

import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOLS = REPO / "tools" / "test"

sys.path.insert(0, str(TOOLS))

import svc_probe  # noqa: E402


class JudgementTests(unittest.TestCase):
    def test_one_lost_sample_is_not_an_outage(self) -> None:
        s = svc_probe.Sampler("wired", "tcp:22")
        self.assertIsNone(s.tick(0.0, False, True))
        self.assertIsNone(s.tick(1.0, True, True))
        self.assertEqual(s.outages, [])

    def test_two_consecutive_failures_open_and_recovery_closes(self) -> None:
        s = svc_probe.Sampler("wired", "tcp:22")
        s.tick(0.0, False, True)
        s.tick(1.0, False, True)
        outage = s.tick(2.0, True, True)
        self.assertIsNotNone(outage)
        assert outage is not None
        # R3.1: duration runs from the FIRST failure to the FIRST success, so
        # two failed samples and a recovery cost two seconds, not one.
        self.assertEqual(outage.dur_ms, 2000)
        self.assertEqual(outage.band(), "lt5s")
        self.assertEqual(outage.attrib, "firmware")
        self.assertEqual(outage.excluded, 0)

    def test_bands_and_severities_are_the_contract(self) -> None:
        for seconds, band, sev in ((3, "lt5s", "SEV3"), (7, "s5_20s", "SEV2"),
                                   (25, "gt20s", "SEV1")):
            with self.subTest(seconds=seconds):
                o = svc_probe.Outage(0.0, float(seconds), seconds * 1000, "w", "p", "firmware", 0)
                self.assertEqual(o.band(), band)
                self.assertEqual(o.severity(), sev)

    def test_an_upstream_outage_is_excluded_and_attributed(self) -> None:
        s = svc_probe.Sampler("wired", "tcp:22")
        for t in range(4):
            s.tick(float(t), False, False)
        outage = s.tick(4.0, True, True)
        assert outage is not None
        self.assertEqual(outage.attrib, "upstream")
        self.assertEqual(outage.excluded, 1)

    def test_a_planned_reboot_window_is_excluded_by_marker(self) -> None:
        s = svc_probe.Sampler("wired", "tcp:22", reboot_ts=10.0)
        for t in range(9):
            s.tick(float(t), False, True)
        outage = s.tick(11.0, True, True)
        assert outage is not None
        self.assertEqual(outage.attrib, "reboot")
        self.assertEqual(outage.excluded, 1)

    def test_the_verdict_ignores_excluded_rows(self) -> None:
        ok, _ = svc_probe.verdict([svc_probe.Outage(0, 30, 30000, "w", "p", "upstream", 1)])
        self.assertTrue(ok)
        ok, _ = svc_probe.verdict([svc_probe.Outage(0, 30, 30000, "w", "p", "firmware", 0)])
        self.assertFalse(ok)


class LedgerTests(unittest.TestCase):
    def test_a_clean_run_still_leaves_a_daily_row(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out = Path(td)
            rows = svc_probe.aggregate([], probes=12, fails=0, today=1_700_000_000.0)
            svc_probe.write_daily(out / "svc_daily.tsv", rows)
            text = (out / "svc_daily.tsv").read_text(encoding="utf-8")
            self.assertIn("probes", text.splitlines()[0])
            body = [row for row in text.splitlines() if not row.startswith("#")]
            self.assertEqual(len(body), 1)
            self.assertTrue(body[0].endswith("\t12\t0"), body)

    def test_the_daily_view_is_recomputed_from_the_outage_ledger(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "svc_outages.tsv"
            svc_probe.append_outage(path, svc_probe.Outage(
                1_700_000_000.0, 1_700_000_002.0, 2000, "wired", "tcp:22", "firmware", 0))
            svc_probe.append_outage(path, svc_probe.Outage(
                1_700_000_100.0, 1_700_000_130.0, 30000, "wired", "tcp:22", "upstream", 1))
            rows = svc_probe.aggregate(svc_probe.read_outages(path), probes=2, fails=2,
                                       today=1_700_000_200.0)
            day = sorted(rows)[0]
            self.assertEqual(rows[day]["lt5s"], 1)
            self.assertEqual(rows[day]["excluded"], 1)
            self.assertEqual(rows[day]["gt20s"], 0)
            self.assertEqual(rows[day]["probes"], 2)


class ProbeTests(unittest.TestCase):
    def test_tcp_probe_speaks_to_a_local_listener(self) -> None:
        srv = socket.socket()
        srv.bind(("127.0.0.1", 0))
        srv.listen(4)
        port = srv.getsockname()[1]

        def accept() -> None:
            try:
                conn, _ = srv.accept()
                conn.close()
            except OSError:
                pass

        t = threading.Thread(target=accept, daemon=True)
        t.start()
        ok, detail = svc_probe.probe_tcp("127.0.0.1", port, 1.0)
        srv.close()
        self.assertTrue(ok, detail)
        self.assertEqual(detail, "")

    def test_a_closed_port_is_a_failure_not_an_exception(self) -> None:
        srv = socket.socket()
        srv.bind(("127.0.0.1", 0))
        port = srv.getsockname()[1]
        srv.close()
        ok, detail = svc_probe.probe_tcp("127.0.0.1", port, 0.3)
        self.assertFalse(ok)
        self.assertTrue(detail)

    def test_a_probe_without_a_host_is_refused_early(self) -> None:
        with self.assertRaises(SystemExit):
            svc_probe.make_probe("tcp:22", 0.3)
        probe = svc_probe.make_probe("tcp:22", 0.3, default_host="127.0.0.1")
        self.assertTrue(callable(probe))

    def test_the_selftest_runs(self) -> None:
        proc = subprocess.run([sys.executable, str(TOOLS / "svc_probe.py"), "--selftest"],
                              capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("OK", proc.stdout)


if __name__ == "__main__":
    unittest.main()
