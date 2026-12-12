"""Image wiring for v5qos: the document, the unit, the rows and the names.

The decisions are test_v5qos's business and the registry's consistency is
healthcheck.py's; this module owns the joins that neither can see - the fact
name the producer pushes is the fact name the registry judges, the manifest's
args are the document path the image ships, and the build actually produces the
binary the manifest execs.
"""
from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MANIFEST = ROOT / "rootfs" / "etc" / "v5" / "services" / "v5qos.svc"
DOC = ROOT / "configs" / "net" / "qos.json"
BUILD = ROOT / "tools" / "build" / "build_services.sh"
CHECKS = ROOT / "configs" / "health" / "checks.tsv"
DAEMON = ROOT / "src" / "v5qos" / "v5qos.c"
GUI = ROOT / "src" / "v5webd" / "v5webd.c"


def manifest_values() -> dict[str, str]:
    values: dict[str, str] = {}
    for line in MANIFEST.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        values[key.strip()] = value.strip()
    return values


def check_row(row_id: str) -> list[str]:
    for line in CHECKS.read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or not line.strip():
            continue
        cols = line.split("\t")
        if cols[0] == row_id:
            return cols
    raise AssertionError("no health row " + row_id)


def pushed_facts() -> set[str]:
    """The fact names the daemon publishes: what its lg_state_push calls name."""
    return set(re.findall(r'lg_state_push\([^,]+,\s*"([A-Za-z0-9_.]+)"',
                          DAEMON.read_text(encoding="utf-8")))


def registered_facts(producer: str) -> set[str]:
    """The fact names the health registry observes from one producer."""
    facts = set()
    for line in CHECKS.read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or not line.strip():
            continue
        cols = line.split("\t")
        if len(cols) > 5 and cols[5] == producer and cols[4].startswith("fact:"):
            facts.add(cols[4].split(":", 1)[1])
    return facts


class QosImageTests(unittest.TestCase):
    def test_document_is_shipped(self) -> None:
        self.assertTrue(DOC.is_file(), "configs/net/qos.json is the image's copy")
        # rootfs_release.py copies every configs/net/*.json to /etc/v5/net/,
        # which is where the daemon's default and the unit's --config point.
        release = (ROOT / "tools" / "build" / "rootfs_release.py").read_text(encoding="utf-8")
        self.assertIn('(repo / "configs/net").glob("*.json")', release)

    def test_unit_points_at_the_shipped_document(self) -> None:
        values = manifest_values()
        self.assertEqual(values["name"], "v5qos")
        self.assertEqual(values["exec"], "/usr/sbin/v5qos")
        self.assertIn("--config /etc/v5/net/qos.json", values["args"])
        self.assertIn("--tc /sbin/tc", values["args"])
        self.assertIn("--state-socket /run/v5/state.sock", values["args"])
        self.assertEqual(values.get("required"), "0")
        # The manifest parser refuses a value at 128 bytes; the daemon's
        # defaults keep this line short on purpose.
        self.assertLess(len(values["args"]), 128)

    def test_build_produces_the_binary_the_unit_execs(self) -> None:
        text = BUILD.read_text(encoding="utf-8")
        self.assertIn('build v5qos "$ROOT/src/v5qos/qos_core.c" '
                      '"$ROOT/src/v5qos/v5qos.c"', text)
        self.assertRegex(text, r"for bin in [^\n]*\bv5qos\b")
        self.assertIn('"$OUT/v5qos"', text)

    def test_producer_and_registry_agree_on_the_fact_names(self) -> None:
        row = check_row("net.qos")
        # id, kind, level, expect, observe, producer, cadence, ...
        self.assertEqual(row[1], "claim")
        self.assertEqual(row[4], "fact:net.qos_ok")
        self.assertEqual(row[5], "v5qos")
        # The names are one set: a fact the daemon pushes that no row judges is
        # a value nobody reads, and a row that observes a name the daemon does
        # not push reads unknown forever. The old whole-answer push ("net.qos")
        # was the first kind: a fact value is bounded to 192 bytes (v5state.h),
        # so it was refused on every tick and nothing could read it (measured on
        # dev.10 2026-11-20). The one-byte verdict is the fact; the whole answer
        # is the file the GUI reads.
        pushed = pushed_facts()
        observed = registered_facts("v5qos")
        self.assertTrue(pushed, "the daemon's lg_state_push calls are not visible")
        self.assertLessEqual(pushed, observed,
                             "pushed with no health row to judge it: %s"
                             % sorted(pushed - observed))
        self.assertLessEqual(observed, pushed,
                             "a row observes a fact this daemon does not push: %s"
                             % sorted(observed - pushed))

    def test_the_gui_reads_the_document_the_daemon_writes(self) -> None:
        # One path, two defaults: v5qos writes the per-device answer and the GUI
        # serves it. A mismatch leaves the page reading an empty file with both
        # daemons healthy.
        written = re.search(r'state_file = "([^"]+)"',
                            DAEMON.read_text(encoding="utf-8"))
        served = re.search(r'qos_state = "([^"]+)"',
                           GUI.read_text(encoding="utf-8"))
        self.assertIsNotNone(written, "v5qos still writes a per-device document")
        self.assertIsNotNone(served, "the GUI still reads one")
        self.assertEqual(written.group(1), served.group(1),
                         "the writer's default and the reader's must be one path")

    def test_process_row_is_manifest_exact(self) -> None:
        row = check_row("service.v5qos")
        self.assertEqual(row[1], "process")
        self.assertEqual(row[4], "proc:v5qos")
        self.assertEqual(row[12], "restart:v5qos")


if __name__ == "__main__":
    unittest.main()
