#!/usr/bin/env python3
"""Stage the PMIC modules an image needs for the POWER key (ADR-0044).

    python3 tools/build/pmic_overlay.py --kbuild DIR --out DIR [--kernel-src DIR]

The case's POWER key is the MT6361 PMIC's `PWRKEY`, read through the SPMI
controller. This kernel builds that controller as modules
(`CONFIG_SPMI=m`, `CONFIG_SPMI_MTK_PMIF=m`, configs/kernel/fragments/40-modem.conf),
and `v5keyd` cannot see the key until four of them are loaded:

    spmi.ko  spmi-devres.ko  spmi-mtk-pmif.ko   from the kernel's own build
    mt6361-pwrkey.ko                            built by pmic_module_build.sh

This tool takes the three from the kernel build directory (`--kbuild`, the
`O=` directory that produced the running Image) and builds the fourth against
the same tree, then proves the set before anything is staged:

  * every module was built for *this* kernel: its `vermagic` names the build's
    kernel release, or `insmod` refuses it on the box;
  * the set closes: every symbol a module needs is exported by the kernel or
    by one of the four (tools/build/module_closure.py's check).

What it writes is an overlay root for tools/build/rootfs_release.py:

    <out>/lib/modules/<release>/kernel/drivers/spmi/{spmi,spmi-devres,spmi-mtk-pmif}.ko
    <out>/lib/modules/<release>/kernel/drivers/input/misc/mt6361-pwrkey.ko
    <out>/v5-pmic-modules.json

The paths are the ones rootfs/etc/rc.d/S06v5pmic loads, in that order.

Host-only: no device write, no network. Refuses to start when the build
directory is not configured for the SPMI modules or when a module is missing.
`--pwrkey` takes a module built elsewhere in place of building it (a test's
venue, or a rebuild that must not touch the tree). Runs in WSL/Linux.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

TOOLS_BUILD = Path(__file__).resolve().parent
ROOT = TOOLS_BUILD.parents[1]
sys.path.insert(0, str(TOOLS_BUILD))

import module_closure  # noqa: E402  (the closure check: one owner)
import kernel_identity as ki  # noqa: E402  (where the repository is: one owner)
import kernel_modules  # noqa: E402  (the build directory proves itself: one owner)

CONTROLLER = ("spmi.ko", "spmi-devres.ko", "spmi-mtk-pmif.ko")
SPMI_DIR = "kernel/drivers/spmi"
INPUT_DIR = "kernel/drivers/input/misc"
PWRKEY = "mt6361-pwrkey.ko"
MANIFEST = "v5-pmic-modules.json"


class OverlayError(RuntimeError):
    """A module is missing, foreign or unresolved: nothing is staged."""


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def kernel_release(kbuild: Path) -> str:
    release = kbuild / "include" / "config" / "kernel.release"
    if not release.is_file():
        raise OverlayError(f"{release} is missing: {kbuild} did not build a kernel")
    return release.read_text(encoding="utf-8").strip()


def require_config(kbuild: Path) -> None:
    config = kbuild / ".config"
    if not config.is_file():
        raise OverlayError(f"{config} is missing: --kbuild must be the kernel's O= directory")
    text = config.read_text(encoding="utf-8", errors="replace")
    for symbol in ("CONFIG_SPMI=m", "CONFIG_SPMI_MTK_PMIF=m"):
        if symbol not in text:
            raise OverlayError(f"{config} has no {symbol}: the image could not talk to the PMIC")


def built_for(path: Path, release: str) -> None:
    """The module's vermagic names this kernel, or insmod refuses it."""
    data = path.read_bytes()
    if b"vermagic=" + release.encode() + b" " not in data:
        raise OverlayError(f"{path.name} was not built for kernel {release}")


def build_pwrkey(kernel_src: Path, kbuild: Path, work: Path) -> Path:
    cmd = ["bash", str(TOOLS_BUILD / "pmic_module_build.sh"),
           "--src", str(kernel_src), "--obj", str(kbuild), "--out", str(work)]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        raise OverlayError("pmic_module_build.sh failed:\n" + (result.stderr or "")[-1500:])
    built = work / PWRKEY
    if not built.is_file():
        raise OverlayError(f"pmic_module_build.sh wrote no {PWRKEY}")
    return built


def check_closure(kbuild: Path, staged: Path, nm: str) -> None:
    symvers = kbuild / "Module.symvers"
    if not symvers.is_file():
        raise OverlayError(f"{symvers} is missing: the kernel's modules were never built")
    providers = module_closure.parse_symvers(symvers.read_text(encoding="utf-8", errors="replace"))
    # recursive: the modules sit under lib/modules/<release>/kernel/..., and a
    # top-level glob finds none - which, on this tool's first run, passed an
    # empty set as a closed one (caught by test_pmic_overlay.py)
    modules = sorted(staged.rglob("*.ko"))
    if len(modules) != len(CONTROLLER) + 1:
        raise OverlayError(f"{len(modules)} module(s) under {staged}, expected {len(CONTROLLER) + 1}")
    defined = {p.name: module_closure.nm_names(nm, p, undefined=False) for p in modules}
    undefined = {p.name: module_closure.nm_names(nm, p, undefined=True) for p in modules}
    missing = module_closure.analyse(providers, defined, undefined)
    for name in sorted(missing):
        for symbol in missing[name][:20]:
            print(f"    {name}: {symbol}", file=sys.stderr)
    if missing:
        raise OverlayError(f"{sum(len(v) for v in missing.values())} symbol(s) nothing provides")


def stage(out: Path, kbuild: Path, pwrkey: Path, release: str) -> list[dict[str, object]]:
    """Copy the four modules into the overlay and return their manifest rows."""
    modules = out / "lib" / "modules" / release
    rows: list[dict[str, object]] = []
    sources = [(kbuild / "drivers" / "spmi" / name, f"{SPMI_DIR}/{name}") for name in CONTROLLER]
    sources.append((pwrkey, f"{INPUT_DIR}/{PWRKEY}"))
    for src, rel in sources:
        if not src.is_file():
            raise OverlayError(f"{src} is missing: the kernel build did not produce it")
        built_for(src, release)
        dst = modules / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        os.chmod(dst, 0o644)
        rows.append({"path": f"lib/modules/{release}/{rel}", "bytes": dst.stat().st_size,
                     "sha256": sha256(dst)})
    return rows


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--kbuild", required=True, type=Path,
                    help="the kernel's O= build directory (.config, Module.symvers, the .ko)")
    ap.add_argument("--gen", required=True,
                    help="the generation the build directory built: it must be stamped for it and"
                         " its Image must be the registry's (tools/build/kernel_modules.py)")
    ap.add_argument("--repo", type=Path, default=ki.ROOT, help=argparse.SUPPRESS)
    ap.add_argument("--out", required=True, type=Path, help="the overlay root to write")
    ap.add_argument("--kernel-src", type=Path, help="the kernel source tree, to build the key driver")
    ap.add_argument("--pwrkey", type=Path, help="a built mt6361-pwrkey.ko, in place of building it")
    ap.add_argument("--nm", default=os.environ.get("NM", "aarch64-linux-gnu-nm"))
    args = ap.parse_args(argv)

    kbuild = args.kbuild.resolve()
    try:
        # before anything is read from the directory: it built this
        # generation's Image, and nothing says so but its stamp and the hash
        # (ADR-0046 decision 8). vermagic, checked below, is the box's guard.
        kernel_modules.check_build(args.repo, args.gen, kbuild)
        if not args.pwrkey and not args.kernel_src:
            raise OverlayError("--kernel-src (to build the key driver) or --pwrkey (built elsewhere)")
        require_config(kbuild)
        release = kernel_release(kbuild)
        out = args.out.resolve()
        if out.exists():
            shutil.rmtree(out)
        # The work directory is a fixed neighbour of the overlay, not mktemp:
        # a module records the directory it was built in, and the same tree
        # must give the same bytes twice (measured 2026-11-27).
        work = Path(str(out) + ".work")
        shutil.rmtree(work, ignore_errors=True)
        try:
            pwrkey = args.pwrkey.resolve() if args.pwrkey else build_pwrkey(args.kernel_src.resolve(),
                                                                           kbuild, work)
            rows = stage(work / "set", kbuild, pwrkey, release)
            check_closure(kbuild, work / "set", args.nm)
            staged = stage(out, kbuild, pwrkey, release)
        finally:
            shutil.rmtree(work, ignore_errors=True)
        manifest = {"format": "v5.pmic-modules.v1", "kernel_release": release,
                    "modules": staged}
        (out / MANIFEST).write_text(json.dumps(manifest, indent=1, sort_keys=True) + "\n",
                                    encoding="utf-8")
    except OverlayError as exc:
        print(f"pmic_overlay: FAIL {exc}", file=sys.stderr)
        return 1
    print(f"PMIC_OVERLAY_OK release={release} modules={len(staged)} out={out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
