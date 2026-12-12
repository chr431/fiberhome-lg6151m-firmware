#!/usr/bin/env python3
"""Validate the health check registry and emit the R4.1 coverage table.

Five rules, each one a defect that would otherwise reach a device
(ADR-0018 rule 9; the contract is docs/reference/reliability.md):

1. Closed sets hold: kind, level and sev come from their three-way sets,
   expect and observe use the declared forms, and a verb is none, a restart
   of a service that has a manifest, or a withdraw of a named set.
2. A fact with no producer is not a check: fact: and delta: rows must name
   the component that publishes the fact.
3. Every check promises a number: cadence is event or a period, and
   max_detect_ms defaults to the cadence rather than pretending to be
   instant (R2.2).
4. Coverage is a gate: every .svc manifest has a process row, and the
   data.free row's ceiling equals partition_bytes - reserve_bytes from the
   storage table, so the free-space floor has one owner.
5. The registry rows survive round-trips: ids are unique and well-formed,
   dwell and coalesce are sane numbers, and the ledger rate limit is set.

Rule 4's process half is identity: a "proc:" row names a unit whose manifest
exists, because that manifest is the exact cmdline the row judges; an "argv0:"
row is the weaker first-token identity and may only name a process that no
manifest already declares (counting a shared argv[0] is how one status client
once read as a second instance).

Rule 6 is capacity: every proc:/argv0: row takes one slot in the plane's
roster (LG_PROC_ROSTER_MAX in src/common/lg_proc.h), and a roster that cannot
fit them fails silently - the row reads "no identity" forever. Measured
2026-11-18: service.v5fw became the 17th row needing a slot while the cap was
16, and service.urngd - the last row in the registry - went `unknown` on the
drill's first boot with the image. The cap is read from the C header so the
two numbers keep one owner.

With --coverage the same parse emits the R4.1 supervision coverage table as
a build artifact (every manifest service, every init-respawned daemon, every
process row), instead of a claim.

Owner: docs/archive/reference/health-plane.md; the decision: ADR-0018.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

# These checkers run as scripts, are imported by host tests, and are loaded
# by path from rootfs_release.py; the shim keeps from _common working in
# all three.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT
TABLE = ROOT / "configs" / "health" / "checks.tsv"
STORAGE_TABLE = ROOT / "configs" / "storage" / "classes.tsv"
MANIFEST_DIR = ROOT / "rootfs" / "etc" / "v5" / "services"
INITTAB = ROOT / "rootfs" / "etc" / "inittab"

COLUMNS = ["id", "kind", "level", "expect", "observe", "producer", "cadence", "max_detect_ms",
           "staleness_ms", "dwell_ms", "coalesce_ms", "sev", "verb", "verb_budget", "excludes"]
DEFAULTS = {"expect": "ok", "producer": "-", "cadence": "1000", "dwell_ms": "2000",
            "coalesce_ms": "60000", "verb": "none", "verb_budget": "2/3600", "excludes": "-"}
KINDS = {"process", "resource", "claim"}
LEVELS = {"L1", "L2", "L3"}
SEVS = {"SEV1", "SEV2", "SEV3"}
OBSERVE_RE = re.compile(
    r"^(fact:[a-z][a-z0-9_.-]+|proc:[a-z0-9][a-z0-9_.-]*|argv0:[A-Za-z0-9_./-]+"
    r"|statvfs:/[^\s]+|age:/[^\s]+"
    r"|delta:[a-z][a-z0-9_.-]+:[a-z][a-z0-9_.-]+:[0-9]+|event:(netlink|uevent|inotify)"
    r"|stats:[a-z][a-z0-9_.-]+)$")
EXPECT_RE = re.compile(r"^(present|absent|ok|eq:[^\t]+|lt:[0-9]+)$")
ID_RE = re.compile(r"^[a-z][a-z0-9_.-]*$")


def parse_storage_scalars(path: Path = STORAGE_TABLE) -> tuple[int, int]:
    """partition_bytes and reserve_bytes, the two numbers data.free depends on."""
    reserve = partition = None
    for line in path.read_text(encoding="utf-8").splitlines():
        m = re.match(r"#\s*(reserve_bytes|partition_bytes)\s+(\d+)", line)
        if m:
            if m.group(1) == "reserve_bytes":
                reserve = int(m.group(2))
            else:
                partition = int(m.group(2))
    return reserve, partition


def parse_manifests(path: Path = MANIFEST_DIR) -> dict[str, str]:
    """name -> exec basename for every .svc manifest in the tree."""
    out: dict[str, str] = {}
    for svc in sorted(path.glob("*.svc")):
        name = exec_path = ""
        for line in svc.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if line.startswith("#") or "=" not in line:
                continue
            key, value = line.split("=", 1)
            key = key.strip()
            value = value.strip()
            if key == "name":
                name = value
            elif key == "exec":
                exec_path = value
        if name and exec_path:
            out[name] = exec_path.rsplit("/", 1)[-1]
    return out


def reject_crlf(path: Path = TABLE) -> None:
    """A CRLF registry is a boot failure, not a formatting preference.

    v5health parses exact tab columns from the bytes; a row ending in CR makes
    its last column "-\r" and the daemon exits ("excludes -\r is not
    -|upstream"), so the whole plane stays down. This gate read the file with
    universal newlines until 2026-11-25 and passed a CRLF file that the box
    then refused: dev.8 booted with v5health in backoff after 27 restarts.
    """
    data = path.read_bytes()
    if b"\r" not in data:
        return
    number = 0
    for i, line in enumerate(data.split(b"\n"), 1):
        if b"\r" in line:
            number = i
            break
    raise SystemExit("healthcheck: %s carries CRLF (first at line %d); v5health "
                     "parses exact columns and would exit" % (path, number))


def parse_table(path: Path = TABLE):
    reject_crlf(path)
    rows = []
    rate = 12
    defaults = dict(DEFAULTS)
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        raw = line.rstrip("\n")
        if not raw.strip():
            continue
        if raw.startswith("#"):
            m = re.match(r"#default\s+(\w+)\s+(\S+)", raw)
            if m:
                if m.group(1) not in DEFAULTS:
                    raise SystemExit("healthcheck: line %d: #default %s is not a column"
                                     % (number, m.group(1)))
                defaults[m.group(1)] = m.group(2)
            else:
                m = re.match(r"#rate_rows_per_min\s+(\d+)", raw)
                if m and int(m.group(1)) > 0:
                    rate = int(m.group(1))
            continue
        fields = raw.split("\t")
        if fields[0] == "id":
            continue
        if len(fields) > len(COLUMNS):
            raise SystemExit("healthcheck: line %d: more than %d columns"
                             % (number, len(COLUMNS)))
        fields += [""] * (len(COLUMNS) - len(fields))
        row = {}
        for i, col in enumerate(COLUMNS):
            value = fields[i]
            if value in ("", "-") and col in defaults:
                value = defaults[col]
            row[col] = value
        # derived defaults: a check without an event source carries its
        # polling period plus its dwell as the detection promise (a promise
        # that ignored the dwell would quote a latency the plane never
        # shows); staleness is three cadences unless the row says otherwise
        # (0 = no bound)
        cadence = row["cadence"]
        if cadence == "event":
            period = 0
        else:
            period = int(cadence)
        if row["max_detect_ms"] in ("", "-"):
            row["max_detect_ms"] = "0" if cadence == "event" else str(period + int(row["dwell_ms"]))
        if row["staleness_ms"] in ("", "-"):
            row["staleness_ms"] = "0" if cadence == "event" else str(period * 3)
        row["_line"] = number
        rows.append(row)
    return rows, rate


def _int(value: str) -> int:
    out = int(value)
    return out


def check(rows, rate, manifests, reserve, partition) -> list[str]:
    errors: list[str] = []
    if not rows:
        return ["no check rows"]
    if rate <= 0:
        errors.append("rate_rows_per_min must be positive")
    ids = set()
    proc_argv0 = set()
    proc_units = set()
    manifest_argv0 = set(manifests.values())
    for r in rows:
        where = "row %s (line %d)" % (r["id"], r["_line"])
        if not ID_RE.match(r["id"]):
            errors.append("%s: id is not <area>.<subject> lower-case" % where)
        if r["id"] in ids:
            errors.append("%s: duplicate id" % where)
        ids.add(r["id"])
        if r["kind"] not in KINDS:
            errors.append("%s: kind %s is not %s" % (where, r["kind"], "|".join(sorted(KINDS))))
        if r["level"] not in LEVELS:
            errors.append("%s: level %s is not L1|L2|L3" % (where, r["level"]))
        if r["sev"] not in SEVS:
            errors.append("%s: sev %s is not SEV1|SEV2|SEV3" % (where, r["sev"]))
        if not OBSERVE_RE.match(r["observe"]):
            errors.append("%s: observe %s is not a declared form" % (where, r["observe"]))
        if not EXPECT_RE.match(r["expect"]):
            errors.append("%s: expect %s is not a declared form" % (where, r["expect"]))
        if r["observe"].startswith(("fact:", "delta:")) and r["producer"] == "-":
            errors.append("%s: a fact with no producer is not a check" % where)
        if r["observe"].startswith("proc:"):
            unit = r["observe"][5:]
            proc_units.add(unit)
            if unit not in manifests:
                errors.append("%s: proc:%s names no manifest; a process row judges a "
                              "unit's exact cmdline, so the unit must have one "
                              "(argv0: is the weaker first-token form)"
                              % (where, unit))
        if r["observe"].startswith("argv0:"):
            token = r["observe"][6:].rsplit("/", 1)[-1]
            if token in manifest_argv0:
                errors.append("%s: argv0:%s is a supervised unit (a manifest declares it); "
                              "use proc:%s so a client of the same binary is not an "
                              "instance" % (where, token, token))
            proc_argv0.add(token)
        if r["observe"].startswith("event:"):
            if r["expect"] not in ("ok", "present", "absent"):
                errors.append("%s: an event check judges presence, not a value" % where)
        try:
            if r["cadence"] == "event":
                cadence = 0
            else:
                cadence = _int(r["cadence"])
                if cadence < 50:
                    errors.append("%s: cadence %d is under 50 ms" % (where, cadence))
            maxdet = _int(r["max_detect_ms"])
            stale = _int(r["staleness_ms"])
            dwell = _int(r["dwell_ms"])
            coalesce = _int(r["coalesce_ms"])
        except ValueError:
            errors.append("%s: a numeric column is not a number" % where)
            continue
        if cadence == 0:
            if maxdet <= 0:
                errors.append("%s: an event check must declare max_detect_ms" % where)
            elif maxdet > 50:
                errors.append("%s: an event check promises %d ms, not single digits"
                              % (where, maxdet))
        elif maxdet < cadence + dwell:
            errors.append("%s: max_detect_ms %d is under cadence+dwell %d; that is not a "
                          "promise the plane can keep" % (where, maxdet, cadence + dwell))
        if stale != 0 and stale < cadence:
            errors.append("%s: staleness_ms %d is under the cadence" % (where, stale))
        if dwell > coalesce:
            errors.append("%s: dwell %d over coalesce %d makes coalesce dead"
                          % (where, dwell, coalesce))
        if r["verb"] != "none":
            if r["verb"].startswith("restart:"):
                target = r["verb"][8:]
                if target not in manifests:
                    errors.append("%s: restart:%s names no manifest" % (where, target))
            elif r["verb"].startswith("withdraw:"):
                if not re.match(r"^[a-z0-9_-]+$", r["verb"][9:]):
                    errors.append("%s: withdraw set is not a name" % where)
            else:
                errors.append("%s: verb %s is not none|restart:|withdraw:" % (where, r["verb"]))
        if not re.match(r"^[0-9]+/[0-9]+$", r["verb_budget"]):
            errors.append("%s: verb_budget %s is not <n>/<window_s>" % (where, r["verb_budget"]))
        if r["excludes"] not in ("-", "upstream"):
            errors.append("%s: excludes %s is not -|upstream" % (where, r["excludes"]))
        if r["kind"] == "process" and r["expect"] not in ("present", "absent"):
            errors.append("%s: a process check expects present or absent" % where)
        if r["observe"].startswith(("statvfs:", "age:")) and not r["expect"].startswith("lt:"):
            errors.append("%s: a local measurement needs an lt: bound" % where)
        if r["observe"].startswith(("fact:", "stats:")) and not r["expect"].startswith("eq:"):
            errors.append("%s: a fact check needs an eq: value" % where)
    # Coverage (R4.1): every manifest has a process row that names the unit.
    for name, argv0 in sorted(manifests.items()):
        if name not in proc_units:
            errors.append("manifest %s (exec %s) has no proc:%s row" % (name, argv0, name))
    # The free-space floor has one owner: the storage table.
    data_free = [r for r in rows if r["id"] == "data.free"]
    if len(data_free) != 1:
        errors.append("the data.free row is the free-space contract; found %d" % len(data_free))
    elif reserve is not None and partition is not None:
        want = "lt:%d" % (partition - reserve)
        if data_free[0]["expect"] != want:
            errors.append("data.free expect %s is not partition_bytes - reserve_bytes (%s); "
                          "the storage table owns the number"
                          % (data_free[0]["expect"], want))
    return errors


def coverage_rows(rows, manifests) -> list[list[str]]:
    """The R4.1 table: who supervises every resident this tree declares.

    A proc: row is a manifest unit, so the manifest loop answers it by name; an
    argv0: row is a process the boot chain launches itself, and the third
    column group lists those so no resident is uncovered.
    """
    out = [["component", "supervision", "row", "kind", "level", "max_detect_ms", "verb"]]
    by_unit = {}
    by_argv0 = {}
    for r in rows:
        if r["observe"].startswith("proc:"):
            by_unit[r["observe"][5:]] = r
        elif r["observe"].startswith("argv0:"):
            by_argv0[r["observe"][6:].rsplit("/", 1)[-1]] = r
    for name, argv0 in sorted(manifests.items()):
        r = by_unit.get(name)
        out.append([name, "v5super (.svc manifest)", r["id"] if r else "-",
                    r["kind"] if r else "-", r["level"] if r else "-",
                    r["max_detect_ms"] if r else "-", r["verb"] if r else "-"])
    if INITTAB.exists():
        for line in INITTAB.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if line.startswith("#") or "::respawn:" not in line:
                continue
            path = line.split("::respawn:", 1)[1].split()[0]
            name = path.rsplit("/", 1)[-1]
            if name in manifests:
                continue
            r = by_argv0.get(name)
            out.append([name, "BusyBox init ::respawn (inittab)", r["id"] if r else "-",
                        r["kind"] if r else "-", r["level"] if r else "-",
                        r["max_detect_ms"] if r else "-", r["verb"] if r else "-"])
    manifest_argv0 = set(manifests.values())
    for r in rows:
        if not r["observe"].startswith("argv0:"):
            continue
        argv0 = r["observe"][6:].rsplit("/", 1)[-1]
        if argv0 in manifest_argv0:
            continue
        out.append([argv0, "boot chain (registry row; no manifest)", r["id"], r["kind"],
                    r["level"], r["max_detect_ms"], r["verb"]])
    return out


def roster_capacity(rows):
    """Rule 6: the registry must fit both the process roster and checks table."""
    errors: list[str] = []
    proc_header = (ROOT / "src" / "common" / "lg_proc.h").read_text(encoding="utf-8")
    m = re.search("#define\\s+LG_PROC_ROSTER_MAX\\s+(\\d+)", proc_header)
    if not m:
        errors.append("LG_PROC_ROSTER_MAX is not declared in src/common/lg_proc.h")
    else:
        cap = int(m.group(1))
        need = sum(1 for r in rows if r["observe"].startswith(("proc:", "argv0:")))
        if need > cap:
            errors.append("the registry needs %d roster slots (proc: and argv0: rows) but "
                          "LG_PROC_ROSTER_MAX is %d; a row past the cap reads 'no identity' "
                          "and never judges anything" % (need, cap))
    health_header = (ROOT / "src" / "v5health" / "v5health.h").read_text(encoding="utf-8")
    cm = re.search("#define\\s+V5_HEALTH_MAX_CHECKS\\s+(\\d+)", health_header)
    if not cm:
        errors.append("V5_HEALTH_MAX_CHECKS is not declared in src/v5health/v5health.h")
    else:
        max_checks = int(cm.group(1))
        if len(rows) > max_checks:
            errors.append("the registry has %d check rows but V5_HEALTH_MAX_CHECKS is %d; "
                          "v5health refuses the table at boot and enters backoff"
                          % (len(rows), max_checks))
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--coverage", metavar="PATH",
                    help="write the R4.1 coverage table to PATH (a build artifact, not CI output)")
    args = ap.parse_args()

    rows, rate = parse_table()
    manifests = parse_manifests()
    reserve, partition = parse_storage_scalars()
    errors = check(rows, rate, manifests, reserve, partition)
    errors.extend(roster_capacity(rows))
    for error in errors:
        print("ERROR healthcheck: " + error)
    if errors:
        print("healthcheck: FAIL (%d errors)" % len(errors))
        return 1
    if args.coverage:
        target = Path(args.coverage)
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("w", encoding="utf-8", newline="\n") as fp:
            for line in coverage_rows(rows, manifests):
                fp.write("\t".join(line) + "\n")
        if not args.quiet:
            print("healthcheck: coverage table at %s" % target)
    if not args.quiet:
        counts = {v: sum(1 for r in rows if r["level"] == v) for v in sorted(LEVELS)}
        print("healthcheck: OK (%d checks, L1=%d L2=%d L3=%d, %d manifests covered, "
              "rate %d rows/min)"
              % (len(rows), counts["L1"], counts["L2"], counts["L3"], len(manifests), rate))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
