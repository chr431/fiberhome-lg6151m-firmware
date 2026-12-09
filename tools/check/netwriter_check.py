#!/usr/bin/env python3
"""The kernel-network writer gate (ADR-0035 rule 1).

ADR-0007 said v5netd is the only kernel writer; audit A19 measured three
resident writers kept in step by marker files and re-run conventions, and
nothing stopped the next script from writing a route. This gate is the
mechanism half of the fix: a shell script under rc.d/, usr/sbin/ or
usr/bin/ that writes kernel network state outside the sanctioned appliers
fails `make check`, so the partition is enforced, not remembered.

What counts as a write: rtnetlink mutations through the ip/brctl/ifconfig
words, redirects into /proc/sys/net, nft/tc rule mutations (the renderers
exist so a script never needs them), and the literal nl80211 mutation
shapes. Reads (`ip addr show`, `brctl show`, `nft list`) do not match. A
variable-indirect call (`"$IW" dev x del`) cannot be judged statically -
that stays a review discipline (AGENTS section 7), and the allowlisted
writers are where those live today.

The allowlist is ADR-0035's, one row per writer-of-record with its owned
reason; a row is deleted when its phase removes the writes (S36wan's is
the first to go), and adding one is an ADR-level decision, not a PR
convenience.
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
IMAGE = ROOT / "rootfs"  # the assembled image tree; paths below are relative to it
SCAN_DIRS = ("etc/rc.d", "usr/sbin", "usr/bin")

# path (rootfs-relative, forward slashes) -> the owned reason, verbatim from
# the model's owned_by notes and ADR-0035's writer list.
ALLOWED = {
    "etc/rc.d/S15netid": "per-unit MAC identity, written before S16netd "
    "enslaves the ports (net.json mac_source)",
    "etc/rc.d/S35lan": "boot repair fallback (ADR-0035 rules 2-3; the "
    "repairs are gated and locked)",
    "etc/rc.d/S36wan": "legacy bridge-membership cleanup (<= alpha.16 "
    "images); the address path is the plan (ADR-0035 rule 3)",
    "etc/rc.d/S18usb": "the USB gadget's own netdev (net.json owned_by)",
    "usr/sbin/v5usb-apply.sh": "USB-C LAN bridge/OOB applier, locked (ADR-0016 2026-12-07 amendment, ADR-0035 rule 2)",
    "usr/sbin/v5wifi-bringup.sh": "the WiFi plane's nl80211 applier - AP "
    "netdev lifecycle, locked (ADR-0035 rule 1)",
}

WRITE_PATTERNS = (
    (re.compile(r"\bip\s+(?:addr|address)\s+(?:add|del|flush|replace|drop)\b"), "ip address write"),
    (re.compile(r"\bip\s+route\s+(?:add|del|replace|flush)\b"), "ip route write"),
    (re.compile(r"\bip\s+link\s+set\b"), "ip link write"),
    (re.compile(r"\bip\s+rule\s+(?:add|del|flush)\b"), "ip rule write"),
    (re.compile(r"\bip\s+(?:neigh|neighbor)\s+(?:add|del|change|flush)\b"), "ip neigh write"),
    (re.compile(r"\bbrctl\s+(?:addbr|delbr|addif|delif|stp)\b"), "brctl write"),
    (re.compile(r"\bifconfig\b(?!\s+-[as])"), "ifconfig write"),
    (re.compile(r"(?:>|>>)\s*/proc/sys/net|tee\s+/proc/sys/net"), "/proc/sys/net write"),
    (re.compile(r"\bnft\s+(?:add|insert|delete|flush|replace)\b"), "direct nft mutation (use v5nft)"),
    (re.compile(r"\btc\s+(?:qdisc|filter|class)\s+(?:add|del|change|replace)\b"), "direct tc mutation (use v5qos)"),
    (re.compile(r"\b(?:iw|v5wifid)\s+[^#\n]*\binterface\s+(?:add|del)\b"), "nl80211 interface mutation"),
    (re.compile(r"\b(?:iw|v5wifid)\s+[^#\n]*\bconnect\b"), "nl80211 station mutation"),
)

COMMENT_RE = re.compile(r"^\s*#")


def is_shell(path: Path) -> bool:
    try:
        with path.open("rb") as fh:
            return fh.read(64).startswith(b"#!")
    except OSError:
        return False


def check(root: Path) -> int:
    findings: list[str] = []
    for rel_dir in SCAN_DIRS:
        base = root / "rootfs" / rel_dir
        if not base.is_dir():
            continue
        for path in sorted(base.iterdir()):
            if not path.is_file() or not is_shell(path):
                continue
            rel = path.relative_to(root / "rootfs").as_posix()
            try:
                lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
            except OSError as exc:
                findings.append(f"{rel}: unreadable ({exc})")
                continue
            for no, line in enumerate(lines, 1):
                if COMMENT_RE.match(line):
                    continue
                for pattern, what in WRITE_PATTERNS:
                    if pattern.search(line):
                        findings.append(f"{rel}:{no}: {what}: {line.strip()}")
    violations = [f for f in findings if f.split(":", 1)[0] not in ALLOWED]
    if violations:
        print("FAIL kernel-network writes outside the ADR-0035 appliers:")
        for v in violations:
            print("  " + v)
        print("\nThe sanctioned writers (ADR-0035 allowlist, one reason each):")
        for name, reason in sorted(ALLOWED.items()):
            print(f"  {name} - {reason}")
        print("\nAdding a writer is an ADR-level decision, not a PR convenience.")
        return 1
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root (tests override)")
    args = ap.parse_args(argv)
    return check(args.root)


if __name__ == "__main__":
    sys.exit(main())
