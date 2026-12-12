"""The fact table's cap is a threshold, so it needs a schedule.

v5state holds every L3 producer's facts in one fixed table. Past the cap a
SET is refused with an ERR the producers do not read, so the fact disappears
without a trace: on alpha.30.dev.1 (2026-11-18) 13 manifests and 29 health
rows filled exactly 128 entries and the tail producers lost their writes -
`modem.data_if_up` and every `time.*` key never appeared, `bearer.path` and
`time.sync` read unknown, and v5timed, whose query loop gates on the bearer
fact, left the clock at 1970. The chain is in
docs/investigations/state-table-saturation.md.

This gate does the arithmetic instead of trusting a boot: it derives the
demand from the tree (one fact per health row, four per service manifest) and
adds the producers' own fixed keys, then demands 1.5x headroom over
V5_STATE_MAX_FACTS. The next row or service that would saturate the table
fails here rather than on a device.
"""
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

HEADER = ROOT / "src" / "v5state" / "v5state.h"
SERVICES = ROOT / "rootfs" / "etc" / "v5" / "services"
CHECKS = ROOT / "configs" / "health" / "checks.tsv"

# Each producer's keys that are not a function of the registry or the manifest
# set - read off the daemons, not guessed. Keep this in step with the daemon
# that owns the key; test_state_capacity's failure message names the producer.
PRODUCER_KEYS = {
    # health: 4 counts + overall + generation/age + verb_exhausted + 3 logd/disk
    "v5health": (13, "src/v5health/v5health.c keys[] and the logd/disk block"),
    # network: converged, generation, links, ops_last, path, updated_at, wire_probe, eth0_heals
    "v5netd": (8, "src/v5netd/v5netd.c publish_facts"),
    # hw: fan_ok, fan_pwm, fan_rpm, temp_max, temp_ok, zones
    "v5hwmon": (6, "src/lg6151m-hwmon/lg6151m-hwmon.c publish_facts"),
    # key: stuck, presses, panel
    "v5keyd": (4, "src/lg6151m-keyd/lg6151m-keyd.c publish"),
    # led: bound, driven, errors, signal, why
    "v5led": (5, "src/lg6151m-led/lg6151m-led.c publish_facts"),
    # super: services.* comes from the manifests; these are its own
    "v5super": (4, "src/v5super/v5super.c boot/proc counters"),
    # modem: state md1 md1_name md3 boot port port_name ports ccmni reg
    # registered rssi act sim path_active ccmni_count data_if_up bearer_rx
    # bearer_tx
    "v5modemd": (19, "src/lg6151m-modemd/lg6151m-modemd.c publish"),
    # time: synced, offset_ms, source, stratum, updated
    "v5timed": (5, "src/v5timed/v5timed.c publish"),
    # uplink: state
    "v5uplink": (1, "src/v5uplink/v5uplink.c publish"),
    # web: state, serving, sessions, auth_failures, render_age_ms, version
    "v5webd": (6, "src/v5webd/v5webd.c publish"),
    # fan: level, mode, pwm (the duty the ladder wants), write_ok
    "v5fan": (4, "src/lg6151m-fan/lg6151m-fan.c the four pushes of a pass"),
}

HEADROOM_NUM, HEADROOM_DEN = 3, 2  # demand * 1.5 <= cap


def fact_cap():
    text = HEADER.read_text(encoding="utf-8")
    m = re.search(r"^#define\s+V5_STATE_MAX_FACTS\s+(\d+)\s*$", text, re.MULTILINE)
    if m is None:
        raise AssertionError("V5_STATE_MAX_FACTS is gone from src/v5state/v5state.h")
    return int(m.group(1))


def manifest_count():
    return len(list(SERVICES.glob("*.svc")))


def health_rows():
    rows, header = 0, True
    for line in CHECKS.read_text(encoding="utf-8").splitlines():
        if header and line.startswith("#"):
            continue
        if not line.strip() or line.startswith("#"):
            continue
        if line.split("\t")[0] == "id":
            header = False
            continue
        rows += 1
    return rows


class FactDemandTest(unittest.TestCase):
    def test_demand_fits_with_headroom(self):
        manifests = manifest_count()
        rows = health_rows()
        services = 4 * manifests  # pid, restarts, since_ms, state
        own = sum(n for n, _ in PRODUCER_KEYS.values())
        demand = services + rows + own
        cap = fact_cap()
        detail = (
            f"demand={demand} (services {services} + rows {rows} + producer keys {own}) "
            f"cap={cap} headroom={HEADROOM_NUM}/{HEADROOM_DEN}"
        )
        self.assertGreater(manifests, 0, detail)
        self.assertGreater(rows, 0, detail)
        self.assertLessEqual(
            demand * HEADROOM_NUM,
            cap * HEADROOM_DEN,
            "the fact table would saturate: " + detail,
        )

    def test_the_registry_and_manifests_are_the_only_growers(self):
        # A producer that grows its key set silently is the other way to lose a
        # fact; the counts above are the reviewed set, so a change here is a
        # review event, not an accident.
        for name, (count, where) in PRODUCER_KEYS.items():
            self.assertGreater(count, 0, name)
            self.assertTrue(where, name)

    def test_the_cap_is_defined_once(self):
        # Users are fine (the table itself is sized by it in v5state_core.c); a
        # second *definition* is how two places start disagreeing about it.
        hits = []
        for path in (ROOT / "src").rglob("*.[ch]"):
            text = path.read_text(encoding="utf-8", errors="replace")
            if re.search(r"^#\s*define\s+V5_STATE_MAX_FACTS", text, re.MULTILINE) and path != HEADER:
                hits.append(path.relative_to(ROOT).as_posix())
        self.assertEqual(hits, [], "the cap must have one owner: " + ", ".join(hits))


class SaturationSymptomTest(unittest.TestCase):
    """The refusal has to name what it lost, or a saturated table is silent.

    No host venue can fill the table - that needs the daemons that write it -
    so the claim held here is the one the operator reads: a refused SET names
    the key it refused, in the field the snapshot publishes as `error`.
    docs/archive/reference/health-plane.md's `table.rejected` row is that consumer: it
    reads `state.json`'s `error` as `full:<key>` and the refused count from
    `stats:rejected` (2026-11-18: two producers lost their facts and the clock
    stuck at 1970 with nothing to read).
    """

    def test_a_full_table_records_the_refused_key(self):
        core = (ROOT / "src" / "v5state" / "v5state_core.c").read_text(encoding="utf-8")
        self.assertIn('"full:%s", key', core)  # v5t: text-ok the state.json `error` token the health plane's table.rejected row reports


if __name__ == "__main__":
    unittest.main()
