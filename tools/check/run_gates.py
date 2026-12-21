#!/usr/bin/env python3
"""Run repository check gates concurrently with deterministic summary output.

Every individual checker script and `make <gate>` target remains standalone.
This runner eliminates sequential process-launch overhead during `make check`
by executing independent read-only gates in a bounded thread pool.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import shlex
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


@dataclass(frozen=True)
class Gate:
    name: str
    group: str
    argv: tuple[str, ...]


def build_gates(python: str, leak_terms_file: str, leak_require_terms: bool,
                leak_args: list[str]) -> list[Gate]:
    leak_cmd = [python, "tools/check/leak_check.py", "--terms-file", leak_terms_file]
    if leak_require_terms:
        leak_cmd.append("--require-terms")
    leak_cmd.extend(leak_args)
    leak_cmd.append("--history")
    return [
        Gate("doccheck", "loop", (python, "tools/check/doccheck.py")),
        Gate("v6_pin_check", "loop", (python, "tools/check/v6_pin_check.py")),
        Gate("v6_single_source_check", "loop", (python, "tools/check/v6_single_source_check.py")),
        Gate("no_v5_identifiers", "loop", (python, "tools/check/no_v5_identifiers.py")),
        Gate("v6_boundary_check", "loop", (python, "tools/check/v6_boundary_check.py")),
        Gate("v6_security_check", "loop", (python, "tools/check/v6_security_check.py")),
        Gate("compile", "loop", (python, "tools/check/compile_check.py")),
        Gate("toollint", "loop", (python, "tools/check/toollint.py", "--strict")),
        Gate("repocheck", "loop", (python, "tools/check/repocheck.py")),
        Gate("keycheck", "loop", (python, "tools/check/keycheck.py")),
        Gate("cvecheck", "loop", (python, "tools/check/cvecheck.py")),
        Gate("checklist", "loop", (python, "tools/checklist/checklist.py", "check")),
        Gate("testlint", "loop", (python, "tools/check/testlint.py")),
        Gate("hygiene", "loop", (python, "tools/check/hygiene.py")),
        Gate("linkcheck", "gate", (python, "tools/check/linkcheck.py")),
        Gate("leak", "gate", tuple(leak_cmd)),
    ]


def _emit(text: str) -> None:
    """Print text safely even on legacy Windows console encodings."""
    enc = getattr(sys.stdout, "encoding", None) or "utf-8"
    try:
        text.encode(enc)
    except (UnicodeEncodeError, LookupError):
        text = text.encode(enc, "replace").decode(enc, "replace")
    print(text)


def run_one(gate: Gate, cwd: Path) -> tuple[Gate, int, str, float]:
    t0 = time.perf_counter()
    try:
        proc = subprocess.run(
            gate.argv,
            cwd=str(cwd),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        rc = proc.returncode
        output = (proc.stdout or "") + (proc.stderr or "")
    except OSError as exc:
        rc = 127
        output = str(exc)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    return gate, rc, output, elapsed_ms


def run_gates(gates: list[Gate], jobs: int, cwd: Path = ROOT,
              verbose: bool = False) -> int:
    t0 = time.perf_counter()
    workers = max(1, min(jobs, len(gates))) if gates else 1
    results: dict[str, tuple[Gate, int, str, float]] = {}
    pool = concurrent.futures.ThreadPoolExecutor(max_workers=workers)
    interrupted = False
    try:
        futures = [pool.submit(run_one, g, cwd) for g in gates]
        for fut in concurrent.futures.as_completed(futures):
            gate, rc, output, elapsed_ms = fut.result()
            results[gate.name] = (gate, rc, output, elapsed_ms)
    except KeyboardInterrupt:
        interrupted = True
        raise
    finally:
        pool.shutdown(wait=not interrupted, cancel_futures=True)

    failed = 0
    for g in gates:
        _, rc, output, elapsed_ms = results[g.name]
        status = "OK" if rc == 0 else f"FAIL(rc={rc})"
        _emit(f"  {g.name:<24} {elapsed_ms:7.1f} ms  {status}")
        if rc != 0:
            failed += 1
            for line in output.rstrip().splitlines():
                _emit(f"    {line}")
        elif verbose and output.strip():
            for line in output.rstrip().splitlines():
                _emit(f"    {line}")

    wall_ms = (time.perf_counter() - t0) * 1000.0
    if failed:
        _emit(f"run_gates: FAIL ({failed}/{len(gates)} failed, wall={wall_ms:.0f} ms, jobs={workers})")
        return 1
    _emit(f"run_gates: OK ({len(gates)} gates, wall={wall_ms:.0f} ms, jobs={workers})")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--group", choices=("loop", "gate", "all"), default="all",
                    help="which gate group to execute")
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4),
                    help="maximum concurrent gates (default: min(8, nproc))")
    ap.add_argument("--verbose", action="store_true",
                    help="print output of passing gates too")
    ap.add_argument("--leak-terms-file", default=os.environ.get("LEAK_TERMS_FILE", "_local/leak_terms.txt"))
    ap.add_argument("--leak-require-terms", action="store_true",
                    default=os.environ.get("LEAK_REQUIRE_TERMS") == "1")
    args = ap.parse_args(argv)

    leak_args = shlex.split(os.environ.get("LEAK_ARGS", ""))
    all_gates = build_gates(sys.executable, args.leak_terms_file, args.leak_require_terms, leak_args)
    selected = all_gates if args.group == "all" else [g for g in all_gates if g.group == args.group]
    return run_gates(selected, jobs=args.jobs, verbose=args.verbose)


if __name__ == "__main__":
    raise SystemExit(main())
