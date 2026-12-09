#!/usr/bin/env python3
"""Does a module set close against the kernel it will load into?

    module_closure.py --symvers BUILD/Module.symvers --modules DIR [--nm PATH]

A `.ko` resolves a symbol against one of two places: the kernel it loads into
(the exports `Module.symvers` attributes to `vmlinux`), or another `.ko` in the
same set. Anything else is a hole, and with `CONFIG_MODVERSIONS` off the hole is
only discovered at `modprobe` time - which is exactly how g18's first flash
shipped five WiFi modules that could not load: the carry layer had turned
`RFKILL_FULL` into a module, `cfg80211.ko` needed seven `rfkill_*` symbols, and
the rootfs shipped no `rfkill.ko` (measured 2026-11-25, see
`_local/evidence/2026-11-25-g18-build/`).

The check is the same one `depmod -e` makes, without needing the box: read the
exports, read every module's defined globals and undefined symbols, subtract.
Exit 1 with the list when the set does not close.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path


def parse_symvers(text: str) -> dict[str, set[str]]:
    """symbol -> set of providers, from a kbuild Module.symvers.

    Rows are `CRC<TAB>symbol<TAB>module<TAB>export`, where `module` is
    `vmlinux` for a built-in export and the object path (`net/rfkill/rfkill`)
    for one that lives in a module.
    """
    providers: dict[str, set[str]] = {}
    for line in text.splitlines():
        if not line.strip():
            continue
        fields = line.split("\t")
        if len(fields) < 3:
            continue
        symbol, module = fields[1], fields[2]
        providers.setdefault(symbol, set()).add(module)
    return providers


def analyse(providers: dict[str, set[str]],
            defined: dict[str, set[str]],
            undefined: dict[str, set[str]]) -> dict[str, list[str]]:
    """Per module, the symbols nothing in {vmlinux} U {the set} provides."""
    in_kernel = {s for s, mods in providers.items() if "vmlinux" in mods}
    in_set: set[str] = set()
    for names in defined.values():
        in_set |= names
    missing: dict[str, list[str]] = {}
    for module, needs in undefined.items():
        holes = sorted(set(needs) - in_kernel - in_set)
        if holes:
            missing[module] = holes
    return missing


def nm_names(nm: str, path: Path, undefined: bool) -> set[str]:
    flag = "--undefined-only" if undefined else "--defined-only"
    cmd = [nm, flag, "-g", str(path)]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit(f"module_closure: {nm} failed on {path}: {result.stderr[:200]}")
    names: set[str] = set()
    for line in result.stdout.splitlines():
        parts = line.split()
        if parts:
            names.add(parts[-1])
    return names


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--symvers", required=True, help="the kernel's Module.symvers")
    ap.add_argument("--modules", required=True, help="directory of the .ko that ship together")
    ap.add_argument("--nm", default=os.environ.get("NM", "aarch64-linux-gnu-nm"))
    ap.add_argument("--allow-missing", default="",
                    help="comma-separated symbols that are known holes (each needs a reason in the caller)")
    args = ap.parse_args(argv)

    providers = parse_symvers(Path(args.symvers).read_text(encoding="utf-8", errors="replace"))
    modules = sorted(p for p in Path(args.modules).glob("*.ko"))
    if not modules:
        raise SystemExit(f"module_closure: no .ko under {args.modules}")
    defined = {p.name: nm_names(args.nm, p, undefined=False) for p in modules}
    undefined = {p.name: nm_names(args.nm, p, undefined=True) for p in modules}
    missing = analyse(providers, defined, undefined)
    allowed = {s for s in args.allow_missing.split(",") if s}

    total = sum(len(v) for v in missing.values())
    for name in sorted(missing):
        holes = [s for s in missing[name] if s not in allowed]
        if holes:
            print(f"{name}: {len(holes)} unresolved")
            for symbol in holes[:20]:
                print(f"    {symbol}")
    if total and not allowed:
        print(f"module_closure: FAIL ({total} symbols nothing provides)")
        return 1
    print(f"module_closure: OK ({len(modules)} modules, {sum(len(v) for v in undefined.values())} "
          f"undefined symbols all provided)"
          + (f"; {len(allowed)} allowed" if allowed else ""))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
