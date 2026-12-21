#!/usr/bin/env python3
"""svc_probe.py - the client-side service-outage sampler (reliability R3.1-R3.4).

The contract lives in docs/reference/reliability.md; this tool is its client
side. It samples one access path at a fixed cadence, decides outages by the
R3.1 rule (two consecutive failures = an outage, back to back), attributes each
outage and writes the two ledgers the contract names:

  svc_outages.tsv   start  end  dur_ms  path  probe  severity  attrib  excluded  detail
  svc_daily.tsv     day  path  lt5s  s5_20s  gt20s  excluded  probes  fails

Rules that make the numbers honest:

* A failure is not an outage. Two consecutive failed samples are (R3.1), so a
  single lost packet is not counted; the minimum verdictable outage is about
  two cadences.
* An idle path is not a fault of the firmware. The WAN is sampled alongside the
  path: if the path is down while the WAN is down, the row is attributed
  `upstream` and excluded (R3.4) - an upstream outage is not the box's.
* A planned reboot window is excluded by marker, not by guesswork: --reboot-ts
  or a marker file written at the reboot marks a window (+/- --window).
* Nothing here needs root: the probes are TCP connects (or the platform ping).
  A probe that needs a privilege it does not have is reported, never silently
  green.

usage:
  svc_probe.py --path wired --gateway 192.168.9.1 --probe tcp:22 --out DIR \
               [--cadence 1.0] [--wan 223.5.5.5:53] [--duration 3600]
  svc_probe.py --selftest
"""
from __future__ import annotations

import argparse
import os
import socket
import subprocess
import time
from dataclasses import dataclass, field
from pathlib import Path

CADENCE = 1.0
TIMEOUT = 0.4
BANDS = (5_000, 20_000)  # <5 s, 5-20 s, >20 s (R3.3)


# ---- pure logic --------------------------------------------------------


@dataclass
class Outage:
    start: float
    end: float
    dur_ms: int
    path: str
    probe: str
    attrib: str
    excluded: int
    detail: str = ""

    def severity(self) -> str:
        # R1.2: >20 s is SEV1, 5-20 s SEV2, <5 s SEV3.
        return "SEV1" if self.dur_ms > BANDS[1] else "SEV2" if self.dur_ms >= BANDS[0] else "SEV3"

    def band(self) -> str:
        return "lt5s" if self.dur_ms < BANDS[0] else "s5_20s" if self.dur_ms <= BANDS[1] else "gt20s"


@dataclass
class Sampler:
    """Turns a stream of (ts, path_ok, wan_ok) samples into outage events."""

    path: str
    probe: str
    fails_to_open: int = 2
    window_s: float = 120.0
    reboot_ts: float | None = None
    _fails: int = 0
    _opened: float | None = None
    _wan_fail_win: int = 0
    _ticks: int = 0
    _fails_total: int = 0
    last_detail: str = ""
    outages: list[Outage] = field(default_factory=list)

    def tick(self, ts: float, path_ok: bool, wan_ok: bool, detail: str = "") -> Outage | None:
        self._ticks += 1
        if self._opened is not None and not wan_ok:
            # Counted across the whole window: the upstream is usually back by
            # the time the path recovers, so sampling only the closing tick
            # would attribute every carrier outage to the firmware.
            self._wan_fail_win += 1
        if self._opened is None:
            if not path_ok:
                self._fails += 1
                self._fails_total += 1
                if self._fails >= self.fails_to_open:
                    self._opened = ts - (self._fails - 1) * CADENCE
                    self.last_detail = detail
                    self._wan_fail_win = 0 if wan_ok else 1
            else:
                self._fails = 0
            return None
        if path_ok:
            started = self._opened
            end = ts
            self._opened = None
            self._fails = 0
            dur_ms = int(round((end - started) * 1000))
            # Upstream: the WAN was unreachable at some point inside the window.
            upstream = self._wan_fail_win > 0
            self._wan_fail_win = 0
            excluded = 1 if (upstream or self._in_reboot_window(started)) else 0
            attrib = "upstream" if upstream else ("reboot" if self._in_reboot_window(started) else "firmware")
            outage = Outage(started, end, dur_ms, self.path, self.probe, attrib, excluded,
                            getattr(self, "last_detail", ""))
            self.outages.append(outage)
            return outage
        self._fails += 1
        self._fails_total += 1
        return None

    def _in_reboot_window(self, ts: float) -> bool:
        return self.reboot_ts is not None and abs(ts - self.reboot_ts) <= self.window_s

    def close(self, ts: float) -> Outage | None:
        """An outage still open when the sampler stops is reported as open."""
        if self._opened is None:
            return None
        started = self._opened
        self._opened = None
        outage = Outage(started, ts, int(round((ts - started) * 1000)), self.path, self.probe,
                        "unknown", 0, "sampler stopped while the path was down")
        self.outages.append(outage)
        return outage


def daily_rows(outages: list[Outage], path: str, probes: int, fails: int) -> dict[str, dict[str, int]]:
    """Aggregate by UTC day, path; excluded rows are counted apart (R3.4)."""
    out: dict[str, dict[str, int]] = {}
    for o in outages:
        day = time.strftime("%Y-%m-%d", time.gmtime(o.start))
        row = out.setdefault(day, {"lt5s": 0, "s5_20s": 0, "gt20s": 0, "excluded": 0})
        if o.excluded:
            row["excluded"] += 1
        else:
            row[o.band()] += 1
    for row in out.values():
        row.setdefault("probes", probes)
        row.setdefault("fails", fails)
    return out


def verdict(outages: list[Outage]) -> tuple[bool, str]:
    """The M3 three-band contract over the counted (non-excluded) rows."""
    counted = [o for o in outages if not o.excluded]
    lt5 = sum(1 for o in counted if o.band() == "lt5s")
    s5 = sum(1 for o in counted if o.band() == "s5_20s")
    gt20 = sum(1 for o in counted if o.band() == "gt20s")
    ok = lt5 < 5 and s5 < 1 and gt20 < 1
    return ok, "lt5s=%d s5_20s=%d gt20s=%d excluded=%d" % (
        lt5, s5, gt20, len(outages) - len(counted))


# ---- probes ------------------------------------------------------------


def probe_tcp(host: str, port: int, timeout: float) -> tuple[bool, str]:
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True, ""
    except OSError as exc:
        return False, type(exc).__name__


def probe_icmp(host: str, timeout: float) -> tuple[bool, str]:
    # No privilege here: the platform ping is used, and its absence is reported.
    flag = "-n" if os.name == "nt" else "-c"
    wait = "-w" if os.name == "nt" else "-W"
    count = "1"
    try:
        proc = subprocess.run(["ping", flag, count, wait, str(int(timeout)), host],
                              capture_output=True, text=True, timeout=timeout + 2)
    except (OSError, subprocess.TimeoutExpired):
        return False, "no-ping"
    return proc.returncode == 0, "" if proc.returncode == 0 else "timeout"


def make_probe(spec: str, timeout: float, default_host: str | None = None):
    """tcp:PORT (host from --gateway) | tcp:HOST:PORT | icmp[:HOST]."""
    kind, _, target = spec.partition(":")
    if kind == "tcp":
        host, _, port = target.rpartition(":")
        if not port:
            raise SystemExit("tcp probe needs a port: %r" % spec)
        if not host:
            if not default_host:
                raise SystemExit("tcp:%s needs --gateway (or tcp:HOST:PORT)" % port)
            host = default_host
        return lambda: probe_tcp(host, int(port), timeout)
    if kind == "icmp":
        host_opt = target or default_host
        if not host_opt:
            raise SystemExit("icmp probe needs a host (or --gateway)")
        return lambda: probe_icmp(host_opt, timeout)
    raise SystemExit("unknown probe %r (tcp:PORT | tcp:HOST:PORT | icmp[:HOST])" % spec)


# ---- ledgers -----------------------------------------------------------


OUTAGE_HEADER = ["start", "end", "dur_ms", "path", "probe", "severity", "attrib", "excluded", "detail"]


def append_outage(path: Path, o: Outage) -> None:
    new = not path.exists()
    with path.open("a", encoding="utf-8") as fh:
        if new:
            fh.write("# " + "\t".join(OUTAGE_HEADER) + "\n")
        fh.write("\t".join([
            time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(o.start)),
            time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(o.end)),
            str(o.dur_ms), o.path, o.probe, o.severity(), o.attrib, str(o.excluded), o.detail,
        ]) + "\n")


def read_outages(path: Path) -> list[dict[str, str]]:
    """The ledger is the source: the daily view is recomputed from it, so a
    restart of the sampler never loses or double-counts an earlier row."""
    rows: list[dict[str, str]] = []
    if not path.exists():
        return rows
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    header = None
    for line in lines:
        if not line or line.startswith("#"):
            continue
        cells = line.split("\t")
        if header is None:
            header = OUTAGE_HEADER
        rows.append(dict(zip(header, cells, strict=False)))
    return rows


def aggregate(rows: list[dict[str, str]], probes: int, fails: int,
              today: float | None = None) -> dict[str, dict[str, int]]:
    out: dict[str, dict[str, int]] = {}
    for row in rows:
        day = row.get("start", "")[:10]
        if not day:
            continue
        bucket = out.setdefault(day, {"lt5s": 0, "s5_20s": 0, "gt20s": 0, "excluded": 0,
                                      "probes": 0, "fails": 0})
        if row.get("excluded") == "1":
            bucket["excluded"] += 1
            continue
        try:
            dur = int(row.get("dur_ms", "0"))
        except ValueError:
            dur = 0
        bucket["lt5s" if dur < BANDS[0] else "s5_20s" if dur <= BANDS[1] else "gt20s"] += 1
    stamp = time.strftime("%Y-%m-%d", time.gmtime(today if today is not None else time.time()))
    day_row = out.setdefault(stamp, {"lt5s": 0, "s5_20s": 0, "gt20s": 0, "excluded": 0,
                                     "probes": 0, "fails": 0})
    day_row["probes"] = probes
    day_row["fails"] = fails
    return out


def write_daily(path: Path, rows: dict[str, dict[str, int]]) -> None:
    with path.open("w", encoding="utf-8") as fh:
        fh.write("# day\tlt5s\ts5_20s\tgt20s\texcluded\tprobes\tfails\n")
        for day in sorted(rows):
            row = rows[day]
            fh.write("%s\t%d\t%d\t%d\t%d\t%d\t%d\n" % (
                day, row["lt5s"], row["s5_20s"], row["gt20s"], row["excluded"],
                row["probes"], row["fails"]))


# ---- main --------------------------------------------------------------


def selftest() -> int:
    # One lost sample is not an outage; two are; recovery closes it.
    s = Sampler("wired", "tcp:22")
    assert s.tick(0.0, False, True) is None
    assert s.tick(1.0, True, True) is None
    assert s.tick(2.0, False, True) is None
    assert s.tick(3.0, False, True) is None
    o = s.tick(4.0, True, True)
    assert o is not None and o.dur_ms == 2000 and o.band() == "lt5s"
    assert o.excluded == 0 and o.attrib == "firmware"
    # WAN down at the same time is an upstream outage, excluded.
    s2 = Sampler("wired", "tcp:22")
    for t in range(4):
        s2.tick(float(t), False, False)
    o2 = s2.tick(4.0, True, True)
    assert o2 is not None and o2.excluded == 1 and o2.attrib == "upstream"
    # Bands: 6 s is 5-20 s, 25 s is >20 s and SEV1.
    s3 = Sampler("wired", "tcp:22")
    for t in range(7):
        s3.tick(float(t), False, True)
    o3 = s3.tick(7.0, True, True)
    assert o3 is not None and o3.band() == "s5_20s" and o3.severity() == "SEV2", o3
    s4 = Sampler("wired", "tcp:22")
    for t in range(27):
        s4.tick(float(t), False, True)
    o4 = s4.tick(27.0, True, True)
    assert o4 is not None and o4.band() == "gt20s" and o4.severity() == "SEV1", o4
    # A reboot window excludes by marker.
    s5 = Sampler("wired", "tcp:22", reboot_ts=10.0)
    for t in range(9):
        s5.tick(float(t), False, True)
    o5 = s5.tick(11.0, True, True)
    assert o5 is not None and o5.excluded == 1 and o5.attrib == "reboot", o5
    # The verdict is the M3 contract over counted rows only.
    ok, text = verdict(s.outages + s2.outages)
    assert ok, text
    ok2, _ = verdict([Outage(0, 30, 30000, "w", "p", "firmware", 0)])
    assert not ok2
    # Daily aggregation splits bands and keeps excluded apart.
    rows = daily_rows([Outage(0, 2, 2000, "w", "p", "firmware", 0),
                       Outage(0, 30, 30000, "w", "p", "upstream", 1)], "w", 10, 3)
    day = next(iter(rows.values()))
    assert day["lt5s"] == 1 and day["excluded"] == 1 and day["gt20s"] == 0, day
    print("svc_probe selftest: OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--path", default="wired", help="the access path being judged (wired|wifi|usb)")
    ap.add_argument("--gateway", help="path gateway (for the detail line)")
    ap.add_argument("--probe", default="tcp:22", help="tcp:host:port | icmp:host")
    ap.add_argument("--wan", default="223.5.5.5:53", help="upstream probe host:port for attribution")
    ap.add_argument("--out", default="svc", help="output directory for the two ledgers")
    ap.add_argument("--cadence", type=float, default=CADENCE)
    ap.add_argument("--timeout", type=float, default=TIMEOUT)
    ap.add_argument("--duration", type=float, default=0.0, help="seconds; 0 = until interrupted")
    ap.add_argument("--reboot-ts", type=float, default=None, help="epoch seconds of a planned reboot")
    ap.add_argument("--window", type=float, default=120.0, help="+/- seconds excluded around it")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()

    if args.selftest:
        return selftest()

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    outages_path = out / "svc_outages.tsv"
    daily_path = out / "svc_daily.tsv"

    path_probe = make_probe(args.probe, args.timeout, default_host=args.gateway)
    wan_probe = make_probe("tcp:" + args.wan, args.timeout)
    sampler = Sampler(args.path, args.probe, window_s=args.window, reboot_ts=args.reboot_ts)
    started = time.time()
    tick = 0

    def record(o: Outage | None) -> None:
        if o is None:
            return
        append_outage(outages_path, o)
        write_daily(daily_path, aggregate(read_outages(outages_path), sampler._ticks,
                                          sampler._fails_total))
        print("%s %s dur=%dms %s excluded=%d %s" % (o.probe, o.severity(), o.dur_ms, o.attrib,
                                                    o.excluded, o.detail), flush=True)

    try:
        while True:
            now = time.time()
            if args.duration and now - started >= args.duration:
                break
            ok, detail = path_probe()
            wan_ok, _ = wan_probe()
            record(sampler.tick(now, ok, wan_ok, detail))
            tick += 1
            time.sleep(max(0.0, args.cadence - (time.time() - now)))
    except KeyboardInterrupt:
        pass
    record(sampler.close(time.time()))
    write_daily(daily_path, aggregate(read_outages(outages_path), sampler._ticks,
                                      sampler._fails_total))
    ok, text = verdict(sampler.outages)
    print("done: %d probes, %d failures, %s -> %s" % (sampler._ticks, sampler._fails_total, text,
                                                      "PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
