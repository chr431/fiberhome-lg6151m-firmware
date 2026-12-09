#!/usr/bin/env python3
"""The g18 module carry set: what the kernel carries as modules (ADR-0041).

    kmod_carry.py emit --openwrt DIR --src KERNELSRC --resolved CFG \\
                       --exclude FILE --skip CFG [--skip CFG..] --out FRAGMENT
    kmod_carry.py classify --candidate FRAGMENT --resolved CFG --out FRAGMENT \\
                           [--report OUT.tsv]

`emit` reads every `define KernelPackage/<name>` block under the OpenWrt tree's
package/kernel/linux/modules, expands its KCONFIG line (including the
`$(KCONFIG_...)` macros that include/netfilter.mk defines) and keeps every
symbol the module asks for, with the value it asks for - a bare `CONFIG_X`
means `=m`. A symbol is dropped when

  * the resolved field config already has it on (=y or =m): nothing to carry,
  * a config already in play names it (`--skip`): two values for one symbol in
    one merge layer is a config_merge conflict,
  * the kernel tree does not define it (`--src`, read from its Kconfig files),
  * the exclusion list names its subsystem (`--exclude`).

`classify` closes the loop after `olddefconfig`: `=m` stays (carried), a
requested `=y` that resolved `=y` stays as the switch that keeps a module
subtree reachable, a symbol that resolved `=y` without being asked is already
in the Image, and anything else is absent - its subsystem menu is off.

The output is a fragment, so the resolved-config gate
(tools/build/config_resolved.py) judges it like any other request: a line that
does not survive is a build failure, not a boot surprise.
"""
from __future__ import annotations

import argparse
import glob
import os
import re
from collections import Counter

ASSIGN = re.compile(r"^(CONFIG_[A-Za-z0-9_]+)=(.*)$")
NOTSET = re.compile(r"^# (CONFIG_[A-Za-z0-9_]+) is not set$")
DEFINE = re.compile(r"^define KernelPackage/([A-Za-z0-9_.+-]+)\s*$")
MACRO = re.compile(r"^([A-Za-z0-9_]+)\s*:?=(.*)$")
SYM = re.compile(r"\bCONFIG_([A-Z0-9_]+)(?:=([ymn]))?\b")
KCONFIG_SYM = re.compile(r"^\s*(?:menu)?config\s+([A-Za-z0-9_]+)\s*$", re.M)


def read_lines(path: str) -> list[str]:
    with open(path, encoding="utf-8", errors="replace") as handle:
        return handle.readlines()


def logical(path: str) -> list[str]:
    """Lines with backslash continuations joined."""
    out: list[str] = []
    pending = ""
    for raw in read_lines(path):
        raw = raw.rstrip("\n")
        if pending:
            raw = pending + " " + raw.lstrip()
            pending = ""
        if raw.rstrip().endswith("\\"):
            pending = raw.rstrip()[:-1]
            continue
        out.append(raw)
    if pending:
        out.append(pending)
    return out


def load(path: str) -> dict[str, str]:
    values: dict[str, str] = {}
    for raw in read_lines(path):
        line = raw.strip()
        m = ASSIGN.match(line)
        if m:
            values[m.group(1)] = m.group(2)
            continue
        m = NOTSET.match(line)
        if m:
            values[m.group(1)] = "n"
    return values


def expand(text: str, macros: dict[str, str], depth: int = 0) -> str:
    if depth > 12 or "$" not in text:
        return text

    def sub(m: re.Match) -> str:
        return macros.get(m.group(1), " ")

    return expand(re.sub(r"\$\(([A-Za-z0-9_]+)\)", sub, text), macros, depth + 1)


def macros_of(root: str) -> dict[str, str]:
    macros: dict[str, str] = {}
    paths = glob.glob(os.path.join(root, "include", "*.mk")) + \
        glob.glob(os.path.join(root, "package", "kernel", "linux", "*.mk"))
    for path in paths:
        block_name = None
        block: list[str] = []
        for raw in logical(path):
            line = raw.strip()
            if block_name is not None:
                if line.startswith("endef"):
                    macros[block_name] = " ".join(block)
                    block_name = None
                    continue
                block.append(line)
                continue
            dm = re.match(r"^define\s+([A-Za-z0-9_]+)\s*$", line)
            if dm and dm.group(1).startswith(("KCONFIG", "NF_", "NFT_", "IPT", "XT_", "EBT", "ARP")):
                block_name, block = dm.group(1), []
                continue
            m = MACRO.match(line)
            if m and m.group(1).startswith(("KCONFIG", "NF_", "NFT_", "IPT", "XT_", "EBT", "ARP",
                                            "V4", "V6", "NET_")):
                macros[m.group(1)] = m.group(2)
    return macros


def packages(root: str, macros: dict[str, str]):
    """(file, name, [(symbol, value)]) for every KernelPackage block."""
    pattern = os.path.join(root, "package", "kernel", "linux", "modules", "*.mk")
    for path in sorted(glob.glob(pattern)):
        file = os.path.basename(path)[:-3]
        name = kconf = None
        for raw in logical(path):
            line = raw.strip()
            m = DEFINE.match(line)
            if m:
                name, kconf = m.group(1), ""
                continue
            if name is None:
                continue
            if line.startswith("endef"):
                if kconf:
                    syms = [(s, v or "m") for s, v in SYM.findall(expand(kconf, macros))]
                    yield file, name, list(dict.fromkeys(syms))
                name = None
                continue
            if line.startswith(("KCONFIG:=", "KCONFIG+=")):
                kconf = line.split("=", 1)[1]


def tree_symbols(src: str) -> set[str]:
    found: set[str] = set()
    for root, _dirs, files in os.walk(src):
        for name in files:
            if not name.startswith("Kconfig"):
                continue
            try:
                text = "".join(read_lines(os.path.join(root, name)))
            except OSError:
                continue
            found.update(m.group(1) for m in KCONFIG_SYM.finditer(text))
    return found


def exclusions(path: str) -> list[tuple[str, str]]:
    table: list[tuple[str, str]] = []
    if not path:
        return table
    for raw in read_lines(path):
        if not raw.strip() or raw.lstrip().startswith("#"):
            continue
        prefix, _, reason = raw.rstrip("\n").partition("\t")
        table.append((prefix.strip(), reason.strip()))
    return table


def cmd_emit(args) -> int:
    tree = tree_symbols(args.src)
    if not tree:
        raise SystemExit(f"kmod_carry: no Kconfig symbols under {args.src}")
    current = load(args.resolved)
    spoken: dict[str, str] = {}
    for path in args.skip:
        for sym, value in load(path).items():
            spoken.setdefault(sym, f"{os.path.basename(path)}={value}")
    excluded = exclusions(args.exclude)
    dropped = Counter()

    want: dict[str, tuple[str, list[str]]] = {}
    for file, name, syms in packages(args.openwrt, macros_of(args.openwrt)):
        for sym, value in syms:
            key = "CONFIG_" + sym
            if current.get(key) in ("y", "m") or key in spoken or sym not in tree:
                continue
            hit = next((p for p, _ in excluded if sym.startswith(p)), "")
            if hit:
                dropped[hit] += 1
                continue
            if key not in want:
                want[key] = (value if value in ("y", "m") else "m", [f"{file}/{name}"])
            else:
                have, owners = want[key]
                want[key] = ("y" if "y" in (have, value) else "m", owners + [f"{file}/{name}"])

    by_file: dict[str, list[str]] = {}
    for key, (value, owners) in sorted(want.items()):
        tag = ",".join(sorted({o.split("/")[0] for o in owners}))
        by_file.setdefault(tag, []).append(f"{key}={value}")
    n_y = sum(1 for value, _ in want.values() if value == "y")
    lines = [
        f"# {args.header}" if args.header else "# V5 kernel module carry set (ADR-0041)",
        "#",
        "# Generated by tools/build/kmod_carry.py from the OpenWrt module definitions",
        "# plus this tree: every module those definitions ask for, with the value they",
        "# ask for (a bare CONFIG_X there means =m), minus what the profile already",
        "# builds in, minus the subsystems in configs/kernel/carry-exclusions.conf",
        "# that this board has no path to. Regenerate rather than hand-edit.",
        "#",
    ]
    for tag in sorted(by_file):
        lines.append(f"# {tag} ({len(by_file[tag])})")
        lines.extend(by_file[tag])
        lines.append("")
    with open(args.out, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(lines))
    print(f"kmod_carry emit: {len(want)} symbols in {len(by_file)} groups "
          f"({len(want) - n_y} as m, {n_y} as y) -> {args.out}")
    if dropped:
        print("excluded: " + ", ".join(f"{k}={v}" for k, v in sorted(dropped.items())))
    return 0


def cmd_classify(args) -> int:
    want = load(args.candidate)
    got = load(args.resolved)
    verdicts: dict[str, str] = {}
    for key, value in want.items():
        now = got.get(key)
        if now == "m":
            verdicts[key] = "carried"
        elif now == "y" and value == "y":
            # The switch that keeps a module subtree reachable (HID_SUPPORT and
            # friends). Dropping it orphans every module under it.
            verdicts[key] = "switch"
        elif now == "y":
            verdicts[key] = "built-in"
        else:
            verdicts[key] = "absent"
    counts = Counter(verdicts.values())

    lines = [
        "# V5 kernel module carry set (ADR-0041)",
        "#",
        "# Generated by tools/build/kmod_carry.py; resolved once. Every line below",
        "# survived olddefconfig, so the resolved-config gate is green for it.",
        "# =m is a module the kernel carries; =y is a subsystem switch a carried",
        "# module needs. What the rootfs ships is a separate, reversible choice.",
        "#",
        f"# {counts['carried']} modules and {counts['switch']} switches. The candidate had more",
        "# symbols than this: what did not survive is recorded in the evidence",
        "# directory with its reason, not here.",
        "",
    ]
    for key in sorted(k for k, v in verdicts.items() if v == "carried"):
        lines.append(f"{key}=m")
    for key in sorted(k for k, v in verdicts.items() if v == "switch"):
        lines.append(f"{key}=y")
    with open(args.out, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(lines) + "\n")
    if args.report:
        with open(args.report, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("symbol\trequested\tresolved\tverdict\n")
            for key in sorted(verdicts):
                fh.write(f"{key}\t{want[key]}\t{got.get(key, '-')}\t{verdicts[key]}\n")
    print(f"kmod_carry classify: {len(want)} requested -> "
          + ", ".join(f"{k}={v}" for k, v in sorted(counts.items())))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    e = sub.add_parser("emit", help="OpenWrt module definitions -> candidate fragment")
    e.add_argument("--openwrt", required=True)
    e.add_argument("--src", required=True, help="kernel source tree (Kconfig only is read)")
    e.add_argument("--resolved", required=True, help="the resolved field config")
    e.add_argument("--exclude", default="")
    e.add_argument("--skip", action="append", default=[])
    e.add_argument("--header", default="")
    e.add_argument("--out", required=True)
    e.set_defaults(func=cmd_emit)

    c = sub.add_parser("classify", help="candidate + resolved -> the surviving set")
    c.add_argument("--candidate", required=True)
    c.add_argument("--resolved", required=True)
    c.add_argument("--report", default="")
    c.add_argument("--out", required=True)
    c.set_defaults(func=cmd_classify)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
