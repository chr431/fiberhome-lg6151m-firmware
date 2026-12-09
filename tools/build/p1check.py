#!/usr/bin/env python3
"""Fast P1 skeleton checks: kernel profile intent, rootfs boot gate, layout."""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import config_merge  # noqa: E402
import p26_gate  # noqa: E402

REQUIRED = {
    # One kernel profile boots this device (ADR-0041). These are intent, read
    # from the merged text; the resolved-config check (config_resolved.py) is
    # what proves olddefconfig kept them.
    "field": {
        "CONFIG_NF_TABLES": "y",
        "CONFIG_NFT_NAT": "y",
        "CONFIG_NFT_FIB_IPV4": "y",
        "CONFIG_NFT_FIB_IPV6": "y",
        "CONFIG_NFT_FIB_INET": "y",
        "CONFIG_BRIDGE": "y",
        "CONFIG_VLAN_8021Q": "y",
        "CONFIG_VETH": "y",
        "CONFIG_WIREGUARD": "y",
        "CONFIG_PPPOE": "y",
        "CONFIG_USB_GADGET": "y",
        "CONFIG_USB_CONFIGFS": "y",
        "CONFIG_MT76_CORE": "m",
        "CONFIG_MT7996E": "m",
        "CONFIG_MTK_ECCCI_DRIVER": "y",
        "CONFIG_MTK_NET_CCMNI": "y",
        "CONFIG_SQUASHFS": "y",
        "CONFIG_EXT4_FS": "y",
        "CONFIG_F2FS_FS": "y",
        "CONFIG_OVERLAY_FS": "y",
        "CONFIG_HWMON": "y",
        "CONFIG_THERMAL": "y",
        "CONFIG_WATCHDOG": "y",
        "CONFIG_SECCOMP": "y",
        "CONFIG_INITRAMFS_SOURCE": '""',
        "CONFIG_CMDLINE_OVERRIDE": "n",
        "CONFIG_DEBUG_INFO": "y",
        "CONFIG_DEBUG_FS": "y",
        "CONFIG_DEBUG_FS_ALLOW_ALL": "y",
        "CONFIG_PSTORE_RAM": "y",
        "CONFIG_KALLSYMS_ALL": "y",
        "CONFIG_STACKPROTECTOR_STRONG": "y",
        "CONFIG_DETECT_HUNG_TASK": "y",
        "CONFIG_MAGIC_SYSRQ_SERIAL": "y",
        "CONFIG_CPU_FREQ_THERMAL": "y",
        # The carry layer (45-carried-modules.conf): a module the kernel carries
        # but the rootfs may not ship, and the switch that keeps its subtree
        # reachable. Regenerating with tools/build/kmod_carry.py keeps them.
        "CONFIG_USB_SERIAL": "m",
        "CONFIG_NLS_UTF8": "m",
        "CONFIG_HID_SUPPORT": "y",
    },
}


def profile_values(profile: str) -> dict[str, str]:
    base = config_merge.read_base(ROOT / "configs/kernel/base-6.18.44.config")
    overlay = config_merge.read_fragment(ROOT / "configs/kernel/profiles" / f"{profile}.conf")
    return {**base.values, **overlay.values}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()
    errors: list[str] = []
    report: dict[str, object] = {"profiles": {}, "rootfs_gate": {}}

    for profile, required in REQUIRED.items():
        values = profile_values(profile)
        bad = {key: {"want": want, "got": values.get(key)} for key, want in required.items() if values.get(key) != want}
        report["profiles"][profile] = {"checked": len(required), "failed": bad}
        for key, item in bad.items():
            errors.append(f"kernel {profile}: {key} want={item['want']} got={item['got']}")

    files = {
        "rcs": (ROOT / "rootfs/etc/init.d/rcS").read_bytes(),
        "passwd": (ROOT / "rootfs/etc/passwd").read_bytes(),
        "shadow": (ROOT / "rootfs/etc/shadow").read_bytes(),
    }
    rcd = [p.name for p in (ROOT / "rootfs/etc/rc.d").iterdir()]
    gate = p26_gate.evaluate(files, rcd, [])
    report["rootfs_gate"] = gate
    if not gate["pass"]:
        errors.append("rootfs boot gate failed: " + json.dumps(gate["checks"], sort_keys=True))

    if args.json:
        print(json.dumps({"pass": not errors, "errors": errors, **report}, indent=2, sort_keys=True))
    else:
        for error in errors:
            print(f"ERROR {error}")
        print("p1check: " + ("OK" if not errors else f"FAIL ({len(errors)} errors)"))
    return 0 if not errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
