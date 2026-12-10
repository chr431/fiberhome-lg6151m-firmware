#!/usr/bin/env python3
"""unit_run.py - the unit suite, one process per module, modules in flight.

`python -m unittest discover` runs the whole suite in one process. Measured on
the 32-core workstation, 2026-11-18: 221 s. The modules are independent
processes by construction - a host test builds its own venue under `mkdtemp` -
so the suite runs them concurrently, and the critical path is the slowest
module rather than the sum.

What runs, and what it may need, is not this file's to remember: it is
`tests/TESTS.tsv`, one row per module (tier, needs, budget). The tiers are
owned by docs/reference/test-discipline.md:

  loop        deterministic, no wall-clock assertion
  gate        what only the gate judges: doc joins, the long replay
  contracts   real-time contracts, a job of their own
  nightly     the venue's own artifacts and long replays

Two rules the runner keeps honest:

* A module that skipped must name a `needs` this venue does not meet; a skip
  with no such need is a coverage hole and fails the run (audit W2).
* A module over its `budget_s` is red - on the workstation, where the budget
  is the developer's own iteration time. `--budget report`, or the run's
  `V5_BUDGET=report`, only says so: CI judges no wall time (ADR-0045, amended
  2026-12-01), a hosted runner's speed being neither ours nor a measure of
  the work. A tier's own budget is `v5t`'s to judge: it is the wall of the
  whole command, gates included.

Every wall time is recorded in `out/test-times.json`, so a budget is set from
a measurement and `v5t report` reads one place. A module may print
`MEASURE <what> <value>` lines, and the summary repeats them: that is how the
contracts tier's measurements reach the log.

usage: unit_run.py [--tiers loop,gate] [--jobs N] [--list] [--root DIR]
                   [--timeout S] [--budget enforce|report] [--modules a,b]
                   [--scope docs] [--rerun-failed N]
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import pathlib
import re
import subprocess
import sys
import time

from _common import NEEDS, ROOT, read_tsv_rows, venue_needs

LEDGER = ("module", "tier", "needs", "budget_s", "scope", "note")
TIERS = ("loop", "gate", "contracts", "nightly")
MODES = ("enforce", "report")


class BudgetModeError(ValueError):
    """A word that is neither mode: a budget nobody can say is judged or not
    is worse than either."""


def budget_mode(given: str | None) -> str:
    """`--budget` wins, then the run's `V5_BUDGET`, then `enforce`.

    CI sets `V5_BUDGET=report` for every job: a hosted runner's speed is not
    ours, and its wall times do not measure the work (ADR-0045, amended
    2026-12-01). The workstation keeps `enforce`.
    """
    mode = (given or os.environ.get("V5_BUDGET") or "enforce").strip()
    if mode not in MODES:
        raise BudgetModeError("the budget mode must be enforce or report, not %r "
                              "(--budget, or V5_BUDGET)" % mode)
    return mode

RAN = re.compile(r"^Ran (\d+) tests? in ([0-9.]+)s", re.M)
SKIPPED = re.compile(r"skipped=(\d+)")


def ledger(root: pathlib.Path) -> list[dict]:
    """The rows of tests/TESTS.tsv, one per module under tests/unit/.

    A module without a row, a row without a module, an unknown tier or an
    unknown need is an error here: the ledger is what the runner trusts.
    """
    path = root / "tests" / "TESTS.tsv"
    if not path.is_file():
        raise SystemExit("unit_run: no tests/TESTS.tsv under %s" % root)
    rows: list[dict] = []
    seen: set[str] = set()
    for cells in read_tsv_rows(path, header=LEDGER):
        if len(cells) != len(LEDGER):
            raise SystemExit("unit_run: %s: a row is not %d cells: %r"
                             % (path.name, len(LEDGER), cells))
        module, tier, needs, budget_s, scope, _note = cells
        if tier not in TIERS:
            raise SystemExit("unit_run: %s: unknown tier %r" % (module, tier))
        if module in seen:
            raise SystemExit("unit_run: %s: two rows for %s" % (path.name, module))
        seen.add(module)
        wanted = [] if needs in ("", "-") else [n.strip() for n in needs.split(",") if n.strip()]
        unknown = [n for n in wanted if n not in NEEDS]
        if unknown:
            raise SystemExit("unit_run: %s: unknown need %s (vocabulary: %s)"
                             % (module, ", ".join(unknown), ", ".join(NEEDS)))
        try:
            budget = None if budget_s in ("", "-") else float(budget_s)
        except ValueError:
            raise SystemExit("unit_run: %s: budget_s %r is not a number" % (module, budget_s))
        rows.append({"module": module, "tier": tier, "needs": wanted, "scope": scope,
                     "budget_s": budget})
    present = {p.stem for p in (root / "tests" / "unit").glob("test_*.py")}
    missing = sorted(present - seen)
    gone = sorted(seen - present)
    if missing:
        raise SystemExit("unit_run: no row in tests/TESTS.tsv for %s - a module "
                         "without a tier is run by no tier" % ", ".join(missing))
    if gone:
        raise SystemExit("unit_run: tests/TESTS.tsv names a module that is gone: %s"
                         % ", ".join(gone))
    return rows


def modules(root: pathlib.Path, tiers: tuple[str, ...], names: list[str] | None = None,
            scope: str = "") -> list[dict]:
    rows = ledger(root)
    if scope:
        rows = [r for r in rows if scope in r["scope"].split(",")]
    if names:
        absent = sorted(set(names) - {r["module"] for r in ledger(root)})
        if absent:
            raise SystemExit("unit_run: no such module: %s" % ", ".join(absent))
        return sorted((r for r in rows if r["module"] in names), key=lambda r: r["module"])
    if scope:
        return sorted(rows, key=lambda r: r["module"])
    return sorted((r for r in rows if r["tier"] in tiers), key=lambda r: r["module"])


def module_timeout(explicit: float, budget_s: float | None, reported: bool = False) -> float:
    """A module with a budget cannot hang the gate for ten minutes. Where the
    budget is only reported - CI - it is not the module's deadline either: a
    slow runner's module may take its time, and ten minutes is a hang."""
    if explicit:
        return explicit
    if not budget_s:
        return 600.0
    if reported:
        return max(600.0, 6 * budget_s)
    return max(30.0, 6 * budget_s)


def as_text(value: str | bytes | None) -> str:
    """What a killed process said, whatever shape the exception kept it in.

    TimeoutExpired carries what the child wrote before the deadline as bytes
    or as text - depending on how run() was called - and either half may be
    None or empty. Concatenating the halves before normalizing them is the
    crash: a module that overran its deadline took the whole run down with a
    TypeError instead of a TIMEOUT line (2026-12-10).
    """
    if value is None:
        return ""
    return value.decode("utf-8", "replace") if isinstance(value, bytes) else value


def run_one(root: pathlib.Path, name: str, timeout: float) -> dict:
    t0 = time.time()
    try:
        proc = subprocess.run(
            [sys.executable, "-m", "unittest", "tests.unit." + name],
            cwd=str(root), capture_output=True, text=True, timeout=timeout,
            encoding="utf-8", errors="replace",
        )
        out = proc.stdout + proc.stderr
        rc = proc.returncode
    except subprocess.TimeoutExpired as exc:
        out = as_text(exc.stdout) + as_text(exc.stderr)
        out += "\nTIMEOUT after %gs\n" % timeout
        rc = 124
    ran = RAN.search(out)
    skipped = SKIPPED.search(out)
    return {
        "name": name, "rc": rc, "out": out,
        "tests": int(ran.group(1)) if ran else 0,
        "skipped": int(skipped.group(1)) if skipped else 0,
        "seconds": time.time() - t0,
    }


def undeclared_skips(results: list[dict], chosen: list[dict], have: dict[str, bool]) -> list[dict]:
    """The modules that skipped while the venue meets every need they name."""
    needs = {r["module"]: r["needs"] for r in chosen}
    return [r for r in results if r["skipped"]
            and all(have.get(n) for n in needs.get(r["name"], []))]


def record_times(root: pathlib.Path, results: list[dict], tiers: tuple[str, ...]) -> pathlib.Path | None:
    """Merge this run's wall times into out/test-times.json (best effort)."""
    path = root / "out" / "test-times.json"
    try:
        data = json.loads(path.read_text(encoding="utf-8")) if path.is_file() else {}
    except (OSError, ValueError):
        data = {}
    modules_seen = data.setdefault("modules", {})
    for r in results:
        modules_seen[r["name"]] = {
            "seconds": round(r["seconds"], 2), "tests": r["tests"],
            "tier": ",".join(tiers), "skipped": r["skipped"],
            "at": time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime()),
        }
    data["last_run"] = {"tiers": list(tiers),
                        "at": time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime()),
                        "platform": sys.platform, "python": sys.version.split()[0]}
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(data, indent=1, sort_keys=True) + "\n",
                        encoding="utf-8", newline="\n")
    except OSError:
        return None
    return path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tiers", default="loop,gate",
                    help="which tiers to judge (default loop,gate: the gate's set)")
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4),
                    help="modules in flight (default: 8, or the core count)")
    ap.add_argument("--modules", default="", help="only these modules, whatever their tier")
    ap.add_argument("--list", action="store_true", help="list the chosen modules and stop")
    ap.add_argument("--root", default=str(ROOT))
    ap.add_argument("--timeout", type=float, default=0.0,
                    help="seconds per module (default: the module's budget x 6, else 600)")
    ap.add_argument("--budget", choices=MODES, default=None,
                    help="a module over its budget is red (enforce) or only reported; "
                         "default: the run's V5_BUDGET, else enforce")
    ap.add_argument("--scope", default="",
                    help="only the modules whose ledger scope names this (CI's docs job: docs)")
    ap.add_argument("--rerun-failed", type=int, default=0,
                    help="rerun a failed module this many times; a pass on a rerun is a "
                         "FLAKY line, never a quiet one (the contracts job uses 1)")
    args = ap.parse_args()
    # CI judges no wall time: its jobs set V5_BUDGET=report (ADR-0045, amended
    # 2026-12-01). The workstation keeps enforce, where the budget is the
    # developer's own iteration time.
    try:
        args.budget = budget_mode(args.budget)
    except BudgetModeError as exc:
        ap.error(str(exc))  # a usage error, like an unknown tier
    reported = args.budget == "report"

    root = pathlib.Path(args.root).resolve()
    tiers = tuple(t.strip() for t in args.tiers.split(",") if t.strip())
    bad = [t for t in tiers if t not in TIERS]
    if bad or not tiers:
        ap.error("--tiers: unknown %s (vocabulary: %s)" % (", ".join(bad), ", ".join(TIERS)))
    names = [n.strip() for n in args.modules.split(",") if n.strip()]
    chosen = modules(root, tiers, names, args.scope)
    have = venue_needs(root)

    if args.list:
        for r in chosen:
            over = [n for n in r["needs"] if not have.get(n)]
            print("%-32s %-9s %-14s%s" % (r["module"], r["tier"], ",".join(r["needs"]) or "-",
                                          "  (venue lacks %s)" % ",".join(over) if over else ""))
        return 0
    if not chosen:
        print("unit_run: no modules in tier %s%s" % (",".join(tiers),
                                                     " with scope " + args.scope if args.scope else ""))
        return 0

    t0 = time.time()
    results: list[dict] = []
    timeouts = {r["module"]: module_timeout(args.timeout, r["budget_s"], reported)
                for r in chosen}
    # Longest first: the ledger's budgets are measurements, so submitting the
    # heavy modules first keeps a short module from being the only work left
    # when the rest of the pool is idle. The report is sorted by name below,
    # so the transcript does not move.
    scheduled = sorted(chosen, key=lambda r: r["budget_s"] or 0.0, reverse=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        futures = [ex.submit(run_one, root, r["module"], timeouts[r["module"]]) for r in scheduled]
        for fut in concurrent.futures.as_completed(futures):
            results.append(fut.result())
    flaky: list[dict] = []
    if args.rerun_failed:
        # The contracts tier waits on real seconds on a shared runner: one
        # rerun of the same tree separates a flake from a failure, and the
        # flake is printed as what it is.
        for attempt in range(args.rerun_failed):
            broken = [r for r in results if r["rc"] != 0]
            if not broken:
                break
            again = {r["name"]: run_one(root, r["name"], timeouts[r["name"]]) for r in broken}
            for r in broken:
                if again[r["name"]]["rc"] == 0:
                    flaky.append(dict(r, again=again[r["name"]]))
            results = [again.get(r["name"], r) if r["rc"] != 0 else r for r in results]
    results.sort(key=lambda r: r["name"])
    wall = time.time() - t0

    row_of = {r["module"]: r for r in chosen}
    over: list[tuple[str, float, float]] = []
    if reported:
        print("unit_run: budgets are reported here, not judged (--budget report)")
    for r in results:
        row = row_of[r["name"]]
        flag = "ok" if r["rc"] == 0 else "FAIL"
        extra = " skipped=%d" % r["skipped"] if r["skipped"] else ""
        mark = ""
        if row["budget_s"] is not None and r["seconds"] > row["budget_s"]:
            mark = " OVER BUDGET (%gs)" % row["budget_s"]
            over.append((r["name"], r["seconds"], row["budget_s"]))
        print("%-32s %-9s %-4s %6.1fs %4d tests%s%s"
              % (r["name"], row["tier"], flag, r["seconds"], r["tests"], extra, mark))
    print("")
    # A module may publish what it measured on a MEASURE line - the contracts
    # do - and the summary repeats it: a number nobody prints is a number
    # nobody reads.
    measures = [(r["name"], line[len("MEASURE "):]) for r in results
                for line in r["out"].splitlines() if line.startswith("MEASURE ")]
    for name, line in measures:
        print("%-32s %s" % (name, line))
    if measures:
        print("")
    for r in flaky:
        first = r["out"].rstrip().splitlines()[-1] if r["out"].rstrip() else ""
        print("FLAKY: %s failed and passed on a rerun of the same tree (%s: %s)"
              % (r["name"], r["seconds"], first[:160]))
        print("::warning title=flaky contract scenario::%s failed and passed on a rerun" % r["name"])

    bad_results = [r for r in results if r["rc"] != 0]
    for r in bad_results:
        print("=" * 72)
        print("FAILED: " + r["name"])
        print(r["out"].rstrip()[-4000:])
    record_times(root, results, tiers)

    tests = sum(r["tests"] for r in results)
    skipped = sum(r["skipped"] for r in results)
    summary = "%d tests over %d modules in %.1fs" % (tests, len(results), wall)
    if bad_results:
        print("%d of %d modules failed, %s" % (len(bad_results), len(results), summary))
        return 1

    for r in undeclared_skips(results, chosen, have):
        print("ERROR %s skipped %d test(s) while the venue meets every need it names; "
              "name the need in tests/TESTS.tsv, or make it run" % (r["name"], r["skipped"]))
    for r in results:
        row = row_of[r["name"]]
        if not r["skipped"] and any(not have.get(n) for n in row["needs"]):
            print("WARN %s skipped nothing although the venue lacks a need it names"
                  % r["name"])
    if undeclared_skips(results, chosen, have):
        print("%s - but %d module(s) skipped undeclared"
              % (summary, len(undeclared_skips(results, chosen, have))))
        return 1

    for name, spent, cap in over:
        print("%s%s: %.1fs against its %gs budget"
              % ("ERROR " if not reported else "WARN ", name, spent, cap))
    unit = "test" if tests == 1 else "tests"
    print("%d %s OK (skipped=%d) over %d modules in %.1fs%s"
          % (tests, unit, skipped, len(results), wall,
             " - OVER BUDGET" if over and not reported else ""))
    return 1 if over and not reported else 0


if __name__ == "__main__":
    sys.exit(main())
