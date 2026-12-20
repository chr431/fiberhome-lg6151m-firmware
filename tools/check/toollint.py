#!/usr/bin/env python3
"""Validate tools/TOOLS.tsv and basic tool hygiene."""
from __future__ import annotations

import argparse
import concurrent.futures
import csv
import datetime as dt
import py_compile
import re
import shutil
import subprocess
from pathlib import Path

from _common import ROOT, parse_date, tracked_files

HEADER = ["name", "path", "purpose", "status", "entrypoint", "test", "consumer", "notes"]
STATUS = {"active", "experimental", "archived"}

# Host shell scripts explicitly exempted from `set -eu`, each with an owned reason.
SET_EU_EXEMPT: dict[str, str] = {}

# Shell fragments sourced by host test runners rather than executed standalone.
# A shell file that is *sourced* rather than run cannot carry `set -eu`, so
# it is exempt by name with its reason. None is left: the C unit runners that
# sourced a flags script went with the V5 suite, and a V6 runner takes its
# flags from the Makefile. The table stays, so the exemption is a decision
# rather than a hole.
SOURCED_SHELL_FILES: dict[str, str] = {}

# Non-CLI internal helper modules under tools/ (not registered as standalone tools).
LIB_MODULES = {
    "tools/devkit/rawshell.py",
    "tools/devkit/serialio.py",
    "tools/devkit/sshopts.py",
    "tools/lglib/__init__.py",
    "tools/lglib/hashing.py",
    "tools/lglib/tsv.py",
}
SHELL_SHEBANG = re.compile(rb"^#!.*\b(?:ba|a|da)?sh\b")
EXPIRY_RE = re.compile(r"(?:^|[\s;])expiry=([^\s;]+)", re.IGNORECASE)
ISSUE_RE = re.compile(r"(?:^|[\s;])issue=([^\s;]+)", re.IGNORECASE)


SHELL_SCRIPT_DIRS = (
    "/lib/preinit/",
    "/etc/hotplug.d/",
    "/etc/uci-defaults/",
    "/etc/init.d/",
    "/lib/upgrade/",
)


def is_shell_script(path: Path) -> bool:
    """A shell script: a .sh suffix, a shell shebang, or an OpenWrt runtime hook dir."""
    if not path.is_file():
        return False
    if path.suffix == ".sh":
        return True
    posix = path.as_posix()
    if path.suffix in {"", ".init", ".defaults"} and "/keep.d/" not in posix and any(d in posix for d in SHELL_SCRIPT_DIRS):
        return True
    try:
        with path.open("rb") as fh:
            return bool(SHELL_SHEBANG.match(fh.readline(120)))
    except OSError:
        return False


def tracked_shell_files(tracked: list[str] | None = None) -> list[Path]:
    """Every tracked shell script, wherever it lives (audit W3: coverage is
    not a tools/ privilege - the update init and the boot scripts are shell)."""
    files = [ROOT / name for name in (tracked_files() if tracked is None else tracked)]
    return sorted(p for p in files if is_shell_script(p))


def has_set_eu(text: str) -> bool:
    """Return True if `set -eu` appears within the first 15 non-comment code lines."""
    code_lines = [
        line for line in text.splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    ][:15]
    return any("set -eu" in line for line in code_lines)


def validate_experimental_notes(notes: str, today: dt.date | None = None) -> list[str]:
    """Validate issue= and expiry=YYYY-MM-DD (<= 60 days, not expired) for experimental tools."""
    errs: list[str] = []
    if today is None:
        today = dt.date.today()
    if not ISSUE_RE.search(notes):
        errs.append("experimental needs issue= in notes")
    m = EXPIRY_RE.search(notes)
    if not m:
        errs.append("experimental needs expiry=YYYY-MM-DD in notes")
        return errs
    expiry = parse_date(m.group(1))
    if expiry is None:
        errs.append(f"experimental invalid expiry={m.group(1)!r} (expected YYYY-MM-DD)")
        return errs
    if expiry < today:
        errs.append(f"experimental expired on {expiry.isoformat()}")
    elif (expiry - today).days > 60:
        errs.append(f"experimental expiry {expiry.isoformat()} exceeds 60-day cap")
    return errs


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--strict", action="store_true", help="fail on warnings")
    ap.add_argument("--allow-no-shellcheck", action="store_true",
                    help="say explicitly that this run has no shellcheck (CI installs it)")
    args = ap.parse_args()
    errors: list[str] = []
    warnings: list[str] = []
    tsv = ROOT / "tools" / "TOOLS.tsv"
    if not tsv.exists():
        print("toollint: FAIL missing tools/TOOLS.tsv")
        return 1
    with tsv.open(encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh, delimiter="\t")
        if reader.fieldnames != HEADER:
            print(f"toollint: FAIL header {reader.fieldnames}")
            return 1
        rows = list(reader)
    names: set[str] = set()
    registered_paths: set[str] = set()
    for row in rows:
        name = row["name"]
        rel_path = row["path"]
        if not name or name in names:
            errors.append(f"duplicate/empty tool name {name!r}")
        names.add(name)
        status = row["status"]
        if status not in STATUS:
            errors.append(f"{name}: invalid status {status!r}")
        if not rel_path.startswith("tools/"):
            errors.append(f"{name}: path {rel_path!r} must live under tools/")
        if rel_path in LIB_MODULES:
            errors.append(f"{name}: internal library {rel_path!r} must not be registered in TOOLS.tsv")
        registered_paths.add(rel_path)
        path = ROOT / rel_path
        if not path.exists():
            errors.append(f"{name}: path missing {rel_path}")
            continue
        if status == "active":
            if rel_path.startswith(("tools/experimental/", "tools/archive/")):
                errors.append(f"{name}: active tool must not live in {rel_path}")
            for key in ["entrypoint", "test", "consumer"]:
                if not row[key] or row[key] == "-":
                    errors.append(f"{name}: active requires {key}")
            text = path.read_text(encoding="utf-8", errors="replace")
            if "--help" not in text and "ArgumentParser" not in text and path.suffix == ".py":
                errors.append(f"{name}: no --help/ArgumentParser")
        elif status == "experimental":
            if not rel_path.startswith("tools/experimental/"):
                errors.append(f"{name}: experimental tool must live under tools/experimental/")
            for msg in validate_experimental_notes(row["notes"]):
                errors.append(f"{name}: {msg}")
        elif status == "archived":
            if not rel_path.startswith("tools/archive/"):
                errors.append(f"{name}: archived tool must live under tools/archive/")

    for lib_rel in sorted(LIB_MODULES):
        if not (ROOT / lib_rel).exists():
            errors.append(f"missing LIB_MODULES entry: {lib_rel}")

    tracked = tracked_files()
    if not tracked:
        errors.append("no tracked files: git ls-files gave nothing, "
                      "so there is nothing here to judge")
    for rel in tracked:
        if not rel.startswith("tools/"):
            continue
        p = Path(rel)
        if p.suffix not in {".py", ".sh"}:
            continue
        if rel.startswith("tools/archive/") or p.name.startswith("_") or rel in LIB_MODULES:
            continue
        if rel not in registered_paths:
            errors.append(f"unregistered tool: {rel}")

    shellcheck = shutil.which("shellcheck")
    if shellcheck is None:
        if args.allow_no_shellcheck:
            print("WARN shellcheck not found: --allow-no-shellcheck says this run "
                  "has no shell coverage")
        else:
            errors.append("shellcheck not found: install it (CI does) or pass "
                          "--allow-no-shellcheck explicitly")
    shell_files = tracked_shell_files(tracked)
    checked: dict[Path, subprocess.CompletedProcess] = {}
    if shellcheck is not None and shell_files:
        # One shellcheck per script, in flight: run one after another they were
        # 3.1 s of every gate (2026-11-28), nearly all of it process start-up.
        # An empty set has nothing to check, and a pool needs a worker.
        def check(path: Path) -> subprocess.CompletedProcess:
            return subprocess.run([shellcheck, "-S", "error", str(path)],
                                  capture_output=True, text=True)

        with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, len(shell_files))) as pool:
            checked = dict(zip(shell_files, pool.map(check, shell_files), strict=True))
    for path in shell_files:
        rel = path.relative_to(ROOT).as_posix()
        data = path.read_bytes()
        if b"\r\n" in data:
            errors.append(f"{rel}: CRLF")
        text = data.decode("utf-8", "replace")
        if (rel.startswith(("tools/", "tests/"))
                and not rel.startswith("tools/archive/")
                and rel not in SOURCED_SHELL_FILES
                and rel not in SET_EU_EXEMPT):
            if not has_set_eu(text):
                errors.append(f"{rel}: no set -eu in first 15 code lines")
        if shellcheck is not None:
            proc = checked[path]
            if proc.returncode != 0:
                errors.append(f"{rel}: shellcheck: "
                              f"{proc.stderr.strip() or proc.stdout.strip()}")

    for path in sorted((ROOT / "tools").rglob("*.py")):
        try:
            py_compile.compile(str(path), doraise=True)
        except py_compile.PyCompileError as exc:
            errors.append(f"{path.relative_to(ROOT)}: compile: {exc.msg}")

    for warning in warnings:
        print(f"WARN {warning}")
    if args.strict and warnings:
        errors.extend(warnings)
    if errors:
        for error in errors:
            print(f"ERROR {error}")
        print(f"toollint: FAIL ({len(errors)} errors)")
        return 1
    print(f"toollint: OK ({len(rows)} tools, {len(warnings)} warnings)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
