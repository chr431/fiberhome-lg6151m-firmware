#!/usr/bin/env python3
"""Static guardrail against high-risk duplicated crypto/hash and double-JSON links.

Two high-consequence rules only (low-cost defense against regressions):
  1. No hand-rolled hash/HMAC/PBKDF2/constant-time-compare primitives in
     src/**/*.c outside the explicit allowlist (src/common/lg_hash.c for the
     seccomp-isolated v5plugin host).
  2. No new build target in tools/build/build_*.sh links both lg_json.c and
     netjson.c into the same binary outside the frozen legacy allowlist.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT  # noqa: E402

CRYPTO_ALLOWED = {
    "src/common/lg_hash.c": "ADR-0054 seccomp sandbox host (no OpenSSL, 1 MiB cap)",
}

DOUBLE_JSON_ALLOWED = {
    "v5uplink": "legacy link between v5ipc (v5json) and uplink/netjson",
    "v5plugin": "legacy link between v5json and netjson",
}

CRYPTO_DEF_RE = re.compile(
    r"^(?:static\s+|inline\s+)*(?:void|int|size_t|uint\d+_t)\s+"
    r"(?:\w+\s+)*"
    r"\b(sha256_block|sha_block|sha1_block|md5_block|hmac_key|hmac_run|"
    r"pbkdf2_\w+|ct_equal)\s*\(",
    re.MULTILINE,
)

BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.DOTALL)
LINE_COMMENT_RE = re.compile(r"//[^\n]*")
VAR_ASSIGN_RE = re.compile(r'^([A-Z_][A-Z0-9_]*)="((?:[^"\\]|\\.)*)"')
BUILD_HELPER_RE = re.compile(r"^\s*build\s+([A-Za-z0-9_.-]+)\s+(.+)$")
CC_OUT_RE = re.compile(r'-o\s+"?\$OUT/([A-Za-z0-9_.-]+)"?')


def _strip_c_comments(text: str) -> str:
    no_block = BLOCK_COMMENT_RE.sub(lambda m: "\n" * m.group(0).count("\n"), text)
    return LINE_COMMENT_RE.sub("", no_block)


def scan_crypto(root: Path) -> list[str]:
    findings: list[str] = []
    src_dir = root / "src"
    if not src_dir.is_dir():
        return findings
    for path in sorted(src_dir.rglob("*.c")):
        rel = path.relative_to(root).as_posix()
        if rel in CRYPTO_ALLOWED:
            continue
        cleaned = _strip_c_comments(path.read_text(encoding="utf-8", errors="replace"))
        for m in CRYPTO_DEF_RE.finditer(cleaned):
            lineno = cleaned[: m.start()].count("\n") + 1
            findings.append(
                f"{rel}:{lineno}: hand-rolled crypto/hash symbol `{m.group(1)}` "
                f"outside CRYPTO_ALLOWED (use OpenSSL or register exception)"
            )
    return findings


def _logical_lines(text: str) -> list[str]:
    joined = re.sub(r"\\\r?\n", " ", text)
    return joined.splitlines()


def scan_double_json(root: Path) -> list[str]:
    findings: list[str] = []
    build_dir = root / "tools" / "build"
    if not build_dir.is_dir():
        return findings
    for script in sorted(build_dir.glob("build_*.sh")):
        rel = script.relative_to(root).as_posix()
        variables: dict[str, str] = {}
        for lineno, raw in enumerate(_logical_lines(script.read_text(encoding="utf-8", errors="replace")), 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            vm = VAR_ASSIGN_RE.match(line)
            if vm:
                variables[vm.group(1)] = vm.group(2)
                continue
            expanded = line
            for k, v in variables.items():
                expanded = expanded.replace(f"${k}", v).replace(f"${{{k}}}", v)
            target = None
            bm = BUILD_HELPER_RE.match(expanded)
            if bm:
                target = bm.group(1)
            else:
                om = CC_OUT_RE.search(expanded)
                if om and ("$CC" in line or "gcc" in line or "clang" in line or "cc " in line):
                    target = om.group(1)
            if not target:
                continue
            if "lg_json.c" in expanded and "netjson.c" in expanded:
                if target not in DOUBLE_JSON_ALLOWED:
                    findings.append(
                        f"{rel}:{lineno}: binary `{target}` links both lg_json.c and netjson.c "
                        f"outside DOUBLE_JSON_ALLOWED"
                    )
    return findings


def check(root: Path) -> int:
    findings = scan_crypto(root) + scan_double_json(root)
    if findings:
        for item in findings:
            print(f"wheelcheck: FAIL {item}")
        return 1
    print("wheelcheck: ok (0 violations)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root")
    args = ap.parse_args()
    return check(args.root.resolve())


if __name__ == "__main__":
    raise SystemExit(main())
