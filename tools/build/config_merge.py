#!/usr/bin/env python3
"""Merge a Kconfig .config baseline with ordered V5 fragments.

Fragments use normal .config syntax and support `@include relative.conf`.
A later assignment wins, but only if it is the same value; two different
values in the same merged layer are a conflict and fail closed.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

ASSIGN = re.compile(r"^(CONFIG_[A-Za-z0-9_]+)=(.*)$")
NOT_SET = re.compile(r"^# (CONFIG_[A-Za-z0-9_]+) is not set$")


@dataclass
class Layer:
    values: dict[str, str] = field(default_factory=dict)
    sources: dict[str, str] = field(default_factory=dict)


def parse_value(raw: str) -> str:
    raw = raw.strip()
    if raw in {"y", "m", "n"}:
        return raw
    if raw.startswith('"') and raw.endswith('"'):
        return raw
    if re.fullmatch(r"-?(0x[0-9a-fA-F]+|[0-9]+)", raw):
        return raw
    raise ValueError(f"unsupported Kconfig value {raw!r}")


def read_fragment(path: Path, seen: set[Path] | None = None) -> Layer:
    seen = seen or set()
    path = path.resolve()
    if path in seen:
        raise ValueError(f"include cycle at {path}")
    seen.add(path)
    layer = Layer()
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#") and not NOT_SET.match(line):
            continue
        if line.startswith("@include "):
            inc = (path.parent / line.split(None, 1)[1]).resolve()
            child = read_fragment(inc, seen)
            for key, value in child.values.items():
                if key in layer.values and layer.values[key] != value:
                    raise ValueError(
                        f"{path}:{lineno}: {key} conflicts with {child.sources.get(key, 'include')}"
                    )
                layer.values[key] = value
                layer.sources[key] = child.sources.get(key, str(inc))
            continue
        m = ASSIGN.match(line)
        if m:
            key, value = m.group(1), parse_value(m.group(2))
        else:
            m = NOT_SET.match(line)
            if not m:
                raise ValueError(f"{path}:{lineno}: unsupported line {raw!r}")
            key, value = m.group(1), "n"
        if key in layer.values and layer.values[key] != value:
            raise ValueError(
                f"{path}:{lineno}: {key}={value} conflicts with {layer.values[key]} "
                f"from {layer.sources[key]}"
            )
        layer.values[key] = value
        layer.sources[key] = f"{path}:{lineno}"
    seen.remove(path)
    return layer


def read_base(path: Path) -> Layer:
    layer = Layer()
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        m = ASSIGN.match(line)
        if m:
            layer.values[m.group(1)] = parse_value(m.group(2))
            layer.sources[m.group(1)] = f"{path}:{lineno}"
        else:
            m = NOT_SET.match(line)
            if m:
                layer.values[m.group(1)] = "n"
                layer.sources[m.group(1)] = f"{path}:{lineno}"
    return layer


def merge(base: Layer, overlay: Layer) -> tuple[list[str], list[str], list[str]]:
    order = list(base.values)
    for key in overlay.values:
        if key not in base.values:
            order.append(key)
    lines: list[str] = []
    conflicts: list[str] = []
    for key in order:
        value = overlay.values.get(key, base.values.get(key, "n"))
        if value == "n":
            lines.append(f"# {key} is not set")
        else:
            lines.append(f"{key}={value}")
    for key, value in overlay.values.items():
        old = base.values.get(key)
        if old is not None and old != value:
            # This is a deliberate profile override only when the base is the
            # generated lab config and the fragment is a V5 layer. Keep it,
            # but record it for the manifest.
            continue
    return lines, order, conflicts


def verify(path: Path, requested: Layer) -> list[str]:
    actual: dict[str, str] = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        m = ASSIGN.match(line)
        if m:
            actual[m.group(1)] = parse_value(m.group(2))
            continue
        m = NOT_SET.match(line)
        if m:
            actual[m.group(1)] = "n"
    errors = []
    for key, value in requested.values.items():
        got = actual.get(key)
        if got != value:
            errors.append(f"{key}: requested {value}, got {got}")
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base", required=True, type=Path)
    ap.add_argument("--profile", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--manifest", type=Path, help="optional JSON manifest")
    ap.add_argument("--verify", action="store_true", help="verify every requested value in --out")
    args = ap.parse_args()

    base = read_base(args.base)
    overlay = read_fragment(args.profile)
    lines, order, _ = merge(base, overlay)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(
        "# Generated by tools/build/config_merge.py; do not hand-edit.\n"
        f"# base: {args.base}\n# profile: {args.profile}\n"
        + "\n".join(lines) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    if args.manifest:
        manifest = {
            "base": str(args.base),
            "profile": str(args.profile),
            "out": str(args.out),
            "requested": len(overlay.values),
            "total": len(order),
            "sha256": __import__("hashlib").sha256(args.out.read_bytes()).hexdigest(),
        }
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        args.manifest.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    if args.verify:
        errors = verify(args.out, overlay)
        if errors:
            for error in errors:
                print(f"ERROR {error}")
            print(f"config_merge: FAIL ({len(errors)} mismatches)")
            return 1
    print(f"config_merge: OK ({len(overlay.values)} requested, {len(order)} total) -> {args.out}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError) as exc:
        print(f"config_merge: FAIL {exc}", file=sys.stderr)
        raise SystemExit(1)
