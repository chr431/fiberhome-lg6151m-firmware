#!/usr/bin/env python3
"""One entry point for a complete V5 image build (audit W15).

Before this tool the recipe was eight to ten manual invocations across two
environments: services, the WiFi overlay, `rootfs_release.py`, and - when the
kernel moved - config merge, the kernel, the five modules from the *same*
tree, the boot image and the update bundle. The order was knowledge held by
the operator, not by the repository.

This tool owns the order. It does not own the steps: every stage calls the
script that already owns its contract (build_services.sh, wifi_overlay.py,
rootfs_release.py, kernel_build.sh, bootimg.py, update_bundle.py), passes an
explicit environment, and records the command and the resulting hash. What it
adds is the sequence, the input check before anything runs, and one machine-
readable record of what the image was built from.

Default stages - the ordinary dev image (services + WiFi ABI set + squashfs):

    python3 tools/build/image_build.py --version 5.0.0-alpha.36.dev.6 \\
        --base-image out/release/rootfs-5.0.0-alpha.36.dev.5.squashfs \\
        --out out/release

Opt-in stages, named with --stages:

    sbom           the SPDX document rootfs_release records by digest
    hostapd        rebuild usr/sbin/hostapd.mlo (tools/build/hostapd_build.py)
    kernel         config merge + Image/DTB (kernel_build.sh)
    wifi-modules   the five .ko from the kernel stage's own tree
    pmic-modules   the SPMI controller and the POWER key's driver, staged as an
                   overlay root for the rootfs stage (pmic_overlay.py); needs
                   --kernel-src and a --kbuild that built the running Image
    boot           pack boot-<gen>-unsigned.img (bootimg.py)
    update-kernel  phase 2 of the chain: the same Image and DTB plus the update
                   initramfs (update_image_build.sh), with an identity record
    bundle         update_bundle.py create from the *signed* images

Signing is deliberately not a stage: the MTK signature comes from the vendor
SDK under the attended window (docs/reference/boot-image-signing.md). The
`boot`, `update-kernel` and `bundle` stages therefore stop at an unsigned
image and say what to do next; `bundle` refuses a boot image that is not the
signed one.

Host-only: no device write, no network. Writes only below --out (plus the
fixed `_local/build` input paths the overlay tools already own) and refuses
to start when a selected stage's input is missing. Runs in WSL/Linux.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import datetime as dt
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

import wifi_overlay  # noqa: E402  (the overlay's input pins: one owner)

STAGE_ORDER = (
    "sbom", "openssl", "busybox", "iproute2", "ca-certificates", "md-data", "usign",
    "dnsmasq", "openwrt-plane", "urngd", "libnl", "hostapd212", "hostapd",
    "nftables", "kernel", "wifi-modules", "services", "wifi-overlay",
    "pmic-modules", "rootfs", "boot", "update-kernel", "bundle",
)
DEFAULT_STAGES = ("sbom", "services", "wifi-overlay", "rootfs")
FROM_ZERO_STAGES = (
    "sbom", "openssl", "busybox", "iproute2", "ca-certificates", "md-data", "usign",
    "dnsmasq", "openwrt-plane", "urngd", "libnl", "hostapd212", "hostapd",
    "nftables", "services", "wifi-overlay", "rootfs",
)
STAGE_DEPS = {
    "md-data": ("ca-certificates",),
    "urngd": ("openwrt-plane",),
    "hostapd212": ("libnl",),
    "hostapd": ("libnl",),
    "services": ("openssl",),
    "wifi-modules": ("kernel",),
    "pmic-modules": ("kernel",),
    "wifi-overlay": ("hostapd212", "hostapd", "nftables", "wifi-modules"),
    "rootfs": (
        "sbom", "busybox", "iproute2", "ca-certificates", "md-data", "usign", "dnsmasq",
        "openwrt-plane", "urngd", "services", "wifi-overlay", "pmic-modules",
    ),
    "boot": ("kernel",),
    "update-kernel": ("kernel",),
    "bundle": ("rootfs", "boot", "update-kernel"),
}
# Stages whose output the rootfs stage consumes directly.
SBOM_TOKEN = "@@sbom_sha256@@"


class PlanError(RuntimeError):
    """A selected stage cannot run: a required input or argument is missing."""


class StageFailure(RuntimeError):
    """A stage command succeeded but its declared output is not there."""


def git(*args: str) -> str:
    return subprocess.check_output(["git", "-C", str(ROOT), *args], text=True).strip()


def tree_dirty() -> bool:
    """The worktree carries modifications, so the image's identity must say so.

    One owner for the question: the build report asked it and the rootfs stage
    never did, so every image built from a modified tree wrote `dirty: false`
    into /etc/v5-release while the report next to it said `dirty: true`
    (ADR-0015; found on alpha.37.dev.7, whose bytes are a branch commit's tree).
    """
    return bool(git("status", "--porcelain"))


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def output_digest(path: Path) -> tuple[str | None, int | None]:
    """A file's hash, or a directory's content hash over its sorted files.

    The directory form is what makes a record comparable between two builds:
    `bin/` and the overlay tree have no single hash of their own, and "same
    sha256" for the squashfs alone would not say which inputs produced it.
    """
    if path.is_file():
        return sha256(path), path.stat().st_size
    if path.is_dir():
        h = hashlib.sha256()
        total = 0
        for item in sorted(p for p in path.rglob("*") if p.is_file()):
            total += item.stat().st_size
            h.update(f"{sha256(item)}  {item.relative_to(path).as_posix()}\n".encode())
        return h.hexdigest(), total
    return None, None


def rel(path: Path) -> str:
    try:
        return path.resolve().relative_to(ROOT).as_posix()
    except ValueError:
        return str(path)


def resolve(value: str | None) -> Path | None:
    return (ROOT / value).resolve() if value else None


def require_gen(args: argparse.Namespace, names: list[str]) -> None:
    """A kernel and its boot image are labelled with the generation they are, never a default.

    `g17` was the default here until 2026-11-25: a build that named no --gen
    labelled a g18 kernel `boot-g17-unsigned.img`, and that label is what
    flash-state, deploy.py's slot-A lookup and every runbook read. A generation
    is a decision (ADR-0041), so the caller makes it out loud - for every
    stage that reads the kernel's tree or build directory, because since
    ADR-0046 each of them compares that label with the tree and the registry.
    """
    if not args.gen and any(name in names for name in KERNEL_STAGES):
        raise PlanError("--gen is required with the kernel, boot, update-kernel and pmic-modules"
                        " stages: name the generation this tree is (g19, g20...)")


# The stages that read the kernel's tree or its build directory: each proves
# both against the label before it runs (ADR-0046).
KERNEL_STAGES = ("kernel", "boot", "update-kernel", "pmic-modules")
KERNEL_RECORD = "kernel-build.json"


def kernel_block(out: Path, tree: dict | None) -> dict | None:
    """The kernel stage's own record, when it is there and is this tree's.

    A run that names no `kernel` stage (the kernel built separately, the way
    g20 was built) still leaves the record beside its image; copying it is
    what makes `image-build-<version>.json` say which Image the rootfs was
    built with. A thin block of gen, recipe and commit is what is left when
    there is no record at all.
    """
    recorded = out / "kernel" / KERNEL_RECORD
    if not recorded.is_file():
        return None
    record = json.loads(recorded.read_text(encoding="utf-8"))
    if tree is not None and (record.get("gen") != tree["gen"] or record.get("recipe") != tree["recipe"]):
        return None
    return record


def prove_tree(args: argparse.Namespace, names: list[str]) -> dict | None:
    """`--kernel-src` proves itself before a plan is printed or a stage runs.

    The near-miss of 2026-11-28 got as far as `image_build.py` with the base
    tree as `--kernel-src` and a label nobody compared. Now the tree is
    verified first (tools/build/kernel_generation.py: manifest, series, DT,
    recipe, digest), and the label must be the tree's and the registry's.
    """
    if not args.kernel_src or not any(name in names for name in KERNEL_STAGES):
        return None
    source = resolve(args.kernel_src)
    proc = subprocess.run([sys.executable, "tools/build/kernel_generation.py", "verify",
                           "--dir", str(source), "--gen", str(args.gen)],
                          cwd=ROOT, capture_output=True, text=True)
    if proc.returncode != 0:
        raise PlanError(f"--kernel-src is refused: {proc.stderr.strip()}")
    manifest = json.loads(proc.stdout)
    import kernel_identity  # the registry: one owner
    row = kernel_identity.row_for(ROOT, args.gen)
    if row and row["recipe"] != manifest["recipe"]:
        raise PlanError(f"--gen {args.gen} names recipe {row['recipe'][:16]} in the registry and"
                        f" the tree is {manifest['recipe'][:16]}: another generation")
    return manifest


def resolve_work_root(args: argparse.Namespace, out: Path) -> tuple[Path | None, bool]:
    """Return (work_root, auto_cleanup) for from-zero builds."""
    if not getattr(args, "from_zero", False):
        return None, False
    if getattr(args, "work_dir", None):
        return Path(args.work_dir).resolve(), False
    if os.name != "nt" and str(ROOT).startswith("/mnt/"):
        return Path(f"/tmp/v5-build-{out.name}"), True
    return out / "work", False


def stage_specs(args: argparse.Namespace) -> dict[str, dict]:
    """Every stage as data: needs, commands, outputs. No side effects."""
    out = Path(args.out).resolve() if Path(args.out).is_absolute() else ROOT / args.out
    version = args.version
    profile = args.profile
    # Two different profiles: `--profile` is the rootfs/userspace one (dev|prod),
    # `--kernel-profile` is the kernel config one (field, ADR-0041). They were
    # the same flag until g18, which forced one name onto both axes.
    kernel_profile = args.kernel_profile
    bin_dir = out / "bin"
    stages_dir = out / "stages"
    overlay = out / "wifi-overlay"
    rootfs = out / f"rootfs-{version}.squashfs"
    sbom = out / "sbom.spdx.json"
    specs: dict[str, dict] = {}
    repro_env: dict[str, str] = {}
    work_root, _ = resolve_work_root(args, out)
    if getattr(args, "from_zero", False):
        commit_ts = str(int(git("show", "-s", "--format=%ct", "HEAD")))
        repro_env = {
            "SOURCE_DATE_EPOCH": commit_ts,
            "TZ": "UTC",
            "LC_ALL": "C",
            "V5_REPRODUCIBLE": "1",
        }

    specs["sbom"] = {
        "needs": [],
        "cmds": [[sys.executable, "tools/build/sbom.py", "--out", rel(sbom),
                  "--created", args.created or git_commit_time()]],
        "outputs": [sbom],
    }

    openssl_sysroot = (work_root / "openssl-sysroot") if work_root else (ROOT / "_local/build/p1/sysroot")
    openssl_env = {**repro_env}
    if work_root:
        openssl_env.update({"WORK": str(work_root / "openssl"), "OUT": str(openssl_sysroot)})
    specs["openssl"] = {
        "needs": [],
        "cmds": [["sh", "tools/build/openssl_build.sh"]],
        "env": openssl_env,
        "outputs": [openssl_sysroot / "lib/libssl.a", openssl_sysroot / "bin/openssl"],
    }

    bb_out = stages_dir / "busybox-p1"
    bb_env = {**repro_env, "OUT": str(bb_out)}
    if work_root:
        bb_env["SRC"] = str(work_root / "bb")
    specs["busybox"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/busybox_build.sh"]],
        "env": bb_env,
        "outputs": [bb_out, Path(str(bb_out) + ".links")],
    }

    iproute_out = stages_dir / "iproute2"
    iproute_env = {**repro_env, "OUT": str(iproute_out)}
    if work_root:
        iproute_env["WORK"] = str(work_root / "iproute2")
    specs["iproute2"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/iproute2_build.sh"]],
        "env": iproute_env,
        "outputs": [iproute_out],
    }

    ca_out = stages_dir / "ca-certificates"
    ca_env = {**repro_env, "OUT": str(ca_out)}
    if work_root:
        ca_env["WORK"] = str(work_root / "ca-certificates")
    specs["ca-certificates"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/ca_certificates_build.sh"]],
        "env": ca_env,
        "outputs": [ca_out],
    }

    md_data_out = stages_dir / "md-data"
    specs["md-data"] = {
        "needs": [],
        "cmds": [[sys.executable, "tools/build/md_data_build.py",
                  "--ca-bundle", str(ca_out / "etc/ssl/certs/ca-certificates.crt"),
                  "--out", str(md_data_out)]],
        "env": {**repro_env},
        "outputs": [md_data_out / "vendor/etc/md/SHA256SUMS"],
    }

    usign_out = stages_dir / "usign"
    usign_env = {**repro_env, "OUT": str(usign_out)}
    if work_root:
        usign_env["WORK"] = str(work_root / "usign")
    specs["usign"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/usign_build.sh"]],
        "env": usign_env,
        "outputs": [usign_out / "usr/bin/usign"],
    }

    dnsmasq_env = {**repro_env, "OUT": str(bin_dir)}
    if work_root:
        dnsmasq_env["WORK"] = str(work_root / "dnsmasq")
    specs["dnsmasq"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/dnsmasq_build.sh"]],
        "env": dnsmasq_env,
        "outputs": [bin_dir / "dnsmasq"],
    }

    plane_out = stages_dir / "openwrt-plane"
    plane_work = (work_root / "plane-build") if work_root else (ROOT / "_local/work/plane-build")
    specs["openwrt-plane"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/openwrt_plane_build.sh"]],
        "env": {**repro_env, "OUT": str(plane_out), "WORK": str(plane_work)},
        "outputs": [plane_out / "usr/sbin/ubusd"],
    }

    urngd_out = stages_dir / "urngd"
    specs["urngd"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/openwrt_app_build.sh"]],
        "env": {**repro_env, "OUT": str(urngd_out), "WORK": str(plane_work),
                "PREFIX": str(plane_work / "prefix")},
        "outputs": [urngd_out / "usr/sbin/urngd"],
    }

    libnl_out = stages_dir / "libnl"
    libnl_env = {**repro_env, "OUT": str(libnl_out)}
    if work_root:
        libnl_env["WORK"] = str(work_root / "libnl")
    specs["libnl"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/libnl_build.sh"]],
        "env": libnl_env,
        "outputs": [libnl_out / "lib/pkgconfig/libnl-3.0.pc"],
    }

    hostapd212_out = stages_dir / "hostapd212"
    h212_env = {**repro_env, "LIBNL": str(libnl_out), "OUT": str(hostapd212_out)}
    if work_root:
        h212_env["WORK"] = str(work_root / "hostapd-2.12")
    specs["hostapd212"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/hostapd212_build.sh"]],
        "env": h212_env,
        "outputs": [hostapd212_out / "hostapd"],
    }

    nft_out = stages_dir / "nftables"
    nft_env = {**repro_env, "OUT": str(nft_out)}
    if work_root:
        nft_env["WORK"] = str(work_root / "nftables")
    specs["nftables"] = {
        "needs": [],
        "cmds": [["bash", "tools/build/nftables_build.sh"]],
        "env": nft_env,
        "outputs": [nft_out / "nft"],
    }

    hostapd_out = stages_dir / "hostapd-mlo" if getattr(args, "from_zero", False) else ROOT / "_local/build/source-built-wifi/hostapd-mlo"
    hostapd_cmd = [sys.executable, "tools/build/hostapd_build.py", "--out", str(hostapd_out)]
    if getattr(args, "from_zero", False):
        hostapd_cmd += ["--libnl", str(libnl_out), "--no-pin-check"]
        if not args.openwrt_tarball and (ROOT / "_local/sources/pins/openwrt-mt6990.tar.gz").is_file():
            hostapd_cmd += ["--openwrt-tarball", str(ROOT / "_local/sources/pins/openwrt-mt6990.tar.gz")]
    for flag, value in (("--hostap-src", args.hostap_src), ("--patches", args.patches),
                        ("--extras", args.extras), ("--openwrt-tarball", args.openwrt_tarball),
                        ("--libnl", args.libnl)):
        if value:
            hostapd_cmd += [flag, str(value)]
    specs["hostapd"] = {
        "needs": [(f"--{name}", Path(value)) for name, value in
                  (("hostap-src", args.hostap_src), ("patches", args.patches),
                   ("extras", args.extras), ("openwrt-tarball", args.openwrt_tarball),
                   ("libnl", args.libnl)) if value],
        "cmds": [hostapd_cmd],
        "env": {**repro_env},
        "outputs": [hostapd_out / "hostapd"],
    }

    kernel_src = resolve(args.kernel_src)
    kbuild = Path(args.kbuild) if args.kbuild else ROOT / "_local/build/kbuild"
    config = out / f"kernel-{kernel_profile}.config"
    kernel_out = out / "kernel"
    if kernel_src:
        specs["kernel"] = {
            "needs": [(str(kernel_src), kernel_src)],
            "cmds": [
                [sys.executable, "tools/build/config_merge.py",
                 "--base", "configs/kernel/base-6.18.44.config",
                 "--profile", f"configs/kernel/profiles/{kernel_profile}.conf",
                 "--out", rel(config), "--verify"],
                ["bash", "tools/build/kernel_build.sh",
                 "--src", str(kernel_src), "--out", rel(kernel_out),
                 "--config", rel(config), "--build", str(kbuild),
                 "--profile", f"configs/kernel/profiles/{kernel_profile}.conf",
                 "--gen", str(args.gen or "")],
            ],
            # kernel_build.sh writes Image, DTB and config flat into --out
            # (its own contract); a stage that declared kernel-v5/ here would
            # have failed its "did it produce it" check on the first run.
            # kernel-build.json is what the tree and the build were, read by
            # the update-kernel and pmic-modules stages and by deploy.py.
            "outputs": [kernel_out / "Image",
                        kernel_out / "mt6990-fiberhome-lg6151m.dtb",
                        kernel_out / KERNEL_RECORD],
        }

    if args.wifi_modules or "wifi-modules" in (args.stages or ""):
        specs["wifi-modules"] = {
            "needs": [("--kernel-src", kernel_src)],
            "cmds": [[sys.executable, "tools/build/wifi_module_build.py",
                      "--src", str(kernel_src), "--build", str(kbuild),
                      "--disposable-source-root", str(kbuild) + "-wifi",
                      "--out", args.wifi_modules_out]],
            "outputs": [ROOT / args.wifi_modules_out],
        }

    if args.pmic_modules or "pmic-modules" in (args.stages or ""):
        # The POWER key needs the SPMI controller, which this kernel builds as
        # modules (ADR-0044). The three come from the build directory that
        # produced the Image - and since ADR-0046 that is proved, not assumed:
        # pmic_overlay.py requires --gen and checks the directory's stamp and
        # its Image against the registry (tools/build/kernel_modules.py). A
        # module built for another kernel is refused on the box as well.
        pmic_overlay = out / "pmic-overlay"
        specs["pmic-modules"] = {
            "needs": [("--kernel-src", kernel_src), (KERNEL_RECORD, kernel_out / KERNEL_RECORD)]
                      + [(f"kbuild {name}", kbuild / name) for name in
                         (".config", "Module.symvers", "include/config/kernel.release",
                          "drivers/spmi/spmi.ko", "drivers/spmi/spmi-devres.ko",
                          "drivers/spmi/spmi-mtk-pmif.ko")],
            "cmds": [[sys.executable, "tools/build/pmic_overlay.py", "--kbuild", str(kbuild),
                      "--gen", str(args.gen or ""), "--kernel-src", str(kernel_src),
                      "--out", rel(pmic_overlay)]],
            "outputs": [pmic_overlay / "v5-pmic-modules.json"],
        }

    svc_env = {**repro_env, "OUT": str(bin_dir)}
    if work_root:
        svc_env.update({
            "OPENSSL": str(openssl_sysroot),
            "LUA_DIR": str(work_root / "lua/aarch64"),
            "BUILD": str(work_root / "lua"),
            "WORK": str(work_root / "dropbear"),
        })
    specs["services"] = {
        "needs": ([] if getattr(args, "from_zero", False) else
                  [("OpenSSL sysroot", ROOT / "_local/build/p1/sysroot"),
                   ("Dropbear source", ROOT / "_local/build/dropbear-2026.91")]),
        "cmds": [
            ["bash", "tools/build/build_services.sh"],
            ["bash", "tools/build/dropbear_build.sh"],
            # the plugin host's interpreter, from the pin in sources.lock:
            # build_net.sh links the box's archive and keeps no copy of the pin
            ["sh", "tools/build/lua_build.sh", "aarch64"],
            ["bash", "tools/build/build_net.sh"],
            ["bash", "tools/build/build_modem.sh"],
        ],
        "env": svc_env,
        "outputs": [bin_dir],
    }

    overlay_cmd = [sys.executable, "tools/build/wifi_overlay.py", "--out", rel(overlay)]
    if getattr(args, "from_zero", False):
        overlay_cmd += [
            "--hostapd", str(hostapd212_out / "hostapd"),
            "--hostapd-mlo", str(hostapd_out / "hostapd"),
            "--nft", str(nft_out / "nft"),
            "--no-pin-check",
        ]
        if args.wifi_modules or "wifi-modules" in (args.stages or ""):
            overlay_cmd += ["--modules-dir", str(ROOT / args.wifi_modules_out)]
        overlay_inputs = [(src, ROOT / src) for src, _size, _digest in wifi_overlay.REGDB.values()]
    else:
        overlay_inputs = [(src, ROOT / src) for src, _size, _digest in wifi_overlay.BINARIES.values()]
        overlay_inputs += [(src, ROOT / src) for src, _size, _digest in wifi_overlay.REGDB.values()]
    specs["wifi-overlay"] = {
        "needs": overlay_inputs,
        "cmds": [overlay_cmd],
        "outputs": [overlay],
    }

    rootfs_cmd = [sys.executable, "tools/build/rootfs_release.py",
                  "--bin-dir", rel(bin_dir), "--overlay-root", rel(overlay),
                  "--version", version, "--git-sha", args.git_sha or git("rev-parse", "--short=7", "HEAD"),
                  "--profile", profile,
                  "--squashfs", rel(rootfs), "--report", rel(out / f"rootfs-{version}.json")]
    if tree_dirty():
        rootfs_cmd.append("--dirty")
    if "pmic-modules" in specs:
        rootfs_cmd += ["--overlay-root", rel(out / "pmic-overlay")]
    if getattr(args, "from_zero", False):
        commit_ts = str(int(git("show", "-s", "--format=%ct", "HEAD")))
        rootfs_cmd += [
            "--from-zero",
            "--busybox", str(bb_out),
            "--applet-list", str(bb_out) + ".links",
            "--epoch", commit_ts,
            "--build-time", commit_ts,
            "--builder", "reproducible",
            "--overlay-root", str(iproute_out),
            "--overlay-root", str(ca_out),
            "--overlay-root", str(md_data_out),
            "--overlay-root", str(usign_out),
            "--overlay-root", str(plane_out),
            "--overlay-root", str(urngd_out),
        ]
    if args.base_image:
        rootfs_cmd += ["--base-image", args.base_image]
    if args.base_root:
        rootfs_cmd += ["--base-root", args.base_root]
    if args.sbom_sha256:
        rootfs_cmd += ["--sbom-sha256", args.sbom_sha256]
    elif "sbom" in (args.stages or ",".join(FROM_ZERO_STAGES if getattr(args, "from_zero", False) else DEFAULT_STAGES)):
        # filled from the sbom stage's output at run time (deterministic: the
        # document's created stamp is the commit time)
        rootfs_cmd += ["--sbom-sha256", SBOM_TOKEN]
    rootfs_needs = (
        [] if getattr(args, "from_zero", False)
        else [("--base-image or --base-root", resolve(args.base_image) or resolve(args.base_root))]
    )
    specs["rootfs"] = {
        "needs": rootfs_needs,
        "cmds": [rootfs_cmd],
        "outputs": [rootfs],
    }

    if kernel_src:
        # a placeholder only: require_gen() refuses a real build that names no
        # generation, so this string never reaches an artifact
        gen = args.gen or "gen"
        kernel_image = kernel_out / "Image"
        kernel_dtb = kernel_out / "mt6990-fiberhome-lg6151m.dtb"
        specs["boot"] = {
            "needs": [("kernel Image", kernel_image), ("DTB", kernel_dtb)],
            "cmds": [[sys.executable, "tools/build/bootimg.py",
                      "--config", "configs/boot/lg6151m-boot-v2.json",
                      "--kernel", rel(kernel_image),
                      "--dtb", rel(kernel_dtb),
                      "--out", rel(out / f"boot-{gen}-unsigned.img"),
                      "--report", rel(out / f"boot-{gen}-unsigned.json")]],
            "outputs": [out / f"boot-{gen}-unsigned.img"],
        }
        # Phase 2 of the update chain is the same Image and the same DTB plus
        # the update initramfs: ADR-0041 decision 1 says one profile, and that
        # the initramfs is a build input rather than a second kernel. Built in
        # the same run as `boot` so the two kernels of one bundle cannot
        # drift; what that closed is a 2026-11-20 update kernel with a g16 DTB
        # riding in every bundle through alpha.38.dev.5
        # (docs/adr/0042-completed-boot-arms-reset.md).
        update_out = out / "update-image"
        specs["update-kernel"] = {
            "needs": [("kernel Image", kernel_image), ("DTB", kernel_dtb),
                      ("--kernel-src", kernel_src),
                      (KERNEL_RECORD, kernel_out / KERNEL_RECORD),
                      ("busybox", ROOT / "_local/build/busybox-p1"),
                      ("usign", ROOT / "_local/build/usign/usr/bin/usign"),
                      ("v5sha256", ROOT / "_local/build/p1/bin/v5sha256"),
                      ("update.pub", ROOT / "rootfs/etc/v5/keys/update.pub")],
            "cmds": [["bash", "tools/build/update_image_build.sh"]],
            "env": {
                "OUT": str(update_out),
                "KERNEL_SRC": str(kernel_src),
                "BASE_CONFIG": str(config),
                "PROFILE": f"configs/kernel/profiles/{kernel_profile}.conf",
                "DTB": str(kernel_dtb),
                "GEN": gen,
                "BUILD": str(kbuild) + "-update",
                # what the kernel stage built: the update kernel proves the
                # same tree, takes the same clock, and records the same recipe
                "KERNEL_BUILD_JSON": str(kernel_out / KERNEL_RECORD),
                # the initramfs carries its own copies of these three: phase 2
                # never depends on the rootfs it is about to overwrite
                "BUSYBOX": str(ROOT / "_local/build/busybox-p1"),
                "USIGN": str(ROOT / "_local/build/usign/usr/bin/usign"),
                "V5SHA": str(ROOT / "_local/build/p1/bin/v5sha256"),
                "PUBKEY": str(ROOT / "rootfs/etc/v5/keys/update.pub"),
            },
            "outputs": [update_out / "boot-update-unsigned.img",
                        update_out / "update-image.json"],
        }

    if args.signed_boot:
        specs["bundle"] = {
            "needs": [("--signed-boot", resolve(args.signed_boot)),
                      ("--signed-boot-update", resolve(args.signed_boot_update)),
                      ("rootfs", rootfs)],
            "cmds": [[sys.executable, "tools/build/update_bundle.py", "create",
                      "--version", version, "--boot", str(resolve(args.signed_boot)),
                      "--boot-update", str(resolve(args.signed_boot_update)),
                      "--rootfs", rel(rootfs),
                      "--out", rel(out / f"update-{version}.v5u")]],
            "outputs": [out / f"update-{version}.v5u"],
        }
    return {name: specs[name] for name in STAGE_ORDER if name in specs}


def git_commit_time() -> str:
    stamp = int(git("show", "-s", "--format=%ct", "HEAD"))
    return dt.datetime.fromtimestamp(stamp, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def selected(args: argparse.Namespace) -> list[str]:
    default = FROM_ZERO_STAGES if getattr(args, "from_zero", False) else DEFAULT_STAGES
    names = [s.strip() for s in (args.stages or ",".join(default)).split(",") if s.strip()]
    unknown = [n for n in names if n not in STAGE_ORDER]
    if unknown:
        raise PlanError(f"unknown stage(s): {', '.join(unknown)}; stages: {', '.join(STAGE_ORDER)}")
    # the two module flags select their stage as --stages would: a flag that
    # only registered a spec left the rootfs stage pointing at an overlay that
    # nothing built (measured 2026-11-28 on the first pmic-modules image)
    for flag, stage in ((args.wifi_modules, "wifi-modules"), (args.pmic_modules, "pmic-modules")):
        if flag and stage not in names:
            names.append(stage)
    return [n for n in STAGE_ORDER if n in names]


def check_plan(specs: dict[str, dict], names: list[str]) -> list[tuple[str, str, bool]]:
    """Every selected stage's needs, as (stage, label, present)."""
    rows = []
    for name in names:
        if not specs[name]["needs"]:
            rows.append((name, "no external input", True))
        for label, path in specs[name]["needs"]:
            rows.append((name, label, path is not None and path.exists()))
    return rows


def print_plan(specs: dict[str, dict], names: list[str], as_json: bool) -> int:
    rows = check_plan(specs, names)
    missing = [f"{stage}: {label}" for stage, label, ok in rows if not ok]
    if as_json:
        print(json.dumps({
            "stages": [{"name": n, "commands": specs[n]["cmds"],
                        "outputs": [rel(p) for p in specs[n]["outputs"]],
                        "needs": [{"label": l, "present": ok} for s, l, ok in rows if s == n]}
                       for n in names],
            "missing": missing,
        }, indent=2))
    else:
        for name in names:
            spec = specs[name]
            print(f"{name}:")
            for label, ok in [(l, ok) for s, l, ok in rows if s == name]:
                print(f"  {'ok  ' if ok else 'MISS'} {label}")
            for cmd in spec["cmds"]:
                print("  $ " + " ".join(cmd))
            for path in spec["outputs"]:
                print(f"  -> {rel(path)}")
        if missing:
            print("image_build: plan incomplete:\n  " + "\n  ".join(missing))
    return 0 if not missing else 2


def run_stage(name: str, spec: dict, context: dict[str, str]) -> dict:
    env = dict(os.environ)
    env.update(spec.get("env", {}))
    for cmd in spec["cmds"]:
        cmd = [context.get(part, part) if part == SBOM_TOKEN else part for part in cmd]
        print(f"image_build: [{name}] $ {' '.join(cmd)}", flush=True)
        subprocess.run(cmd, cwd=str(ROOT), env=env, check=True)
    produced = [p for p in spec["outputs"] if p.exists()]
    if len(produced) != len(spec["outputs"]):
        lost = ", ".join(rel(p) for p in spec["outputs"] if not p.exists())
        raise StageFailure(f"stage {name} finished but did not produce: {lost}")
    return {
        "name": name,
        "commands": [" ".join(c) for c in spec["cmds"]],
        "outputs": [{"path": rel(p), "sha256": output_digest(p)[0],
                     "size": output_digest(p)[1]}
                    for p in spec["outputs"]],
    }


def run_dag(names: list[str], specs: dict[str, dict], record: dict,
            context: dict[str, str], max_workers: int) -> None:
    """Execute selected stages respecting STAGE_DEPS in parallel."""
    selected_set = set(names)
    deps = {
        name: {d for d in STAGE_DEPS.get(name, ()) if d in selected_set}
        for name in names
    }
    done: set[str] = set()
    results: dict[str, dict] = {}
    in_flight: dict[concurrent.futures.Future, str] = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
        while len(done) < len(names):
            ready = [n for n in names if n not in done and n not in in_flight.values() and deps[n] <= done]
            for n in ready:
                fut = pool.submit(run_stage, n, specs[n], dict(context))
                in_flight[fut] = n
            if not in_flight:
                raise RuntimeError("image_build: cyclic or stuck stage DAG")
            completed, _ = concurrent.futures.wait(
                in_flight.keys(), return_when=concurrent.futures.FIRST_COMPLETED
            )
            for fut in completed:
                n = in_flight.pop(fut)
                results[n] = fut.result()
                done.add(n)
                if n == "sbom":
                    context[SBOM_TOKEN] = sha256(specs["sbom"]["outputs"][0])
    record["stages"] = [results[n] for n in names]


def make_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--version", required=True, help="image version, e.g. 5.0.0-alpha.36.dev.6")
    ap.add_argument("--out", default="out/release", help="output directory (gitignored)")
    ap.add_argument("--stages", help=f"comma-separated; default {','.join(DEFAULT_STAGES)}")
    ap.add_argument("--base-image", help="base squashfs the rootfs stage overlays")
    ap.add_argument("--base-root", help="base rootfs tree the rootfs stage overlays")
    ap.add_argument("--from-zero", action="store_true",
                    help="build all userspace/rootfs from pinned sources without --base-image")
    ap.add_argument("--work-dir", help="scratch build directory (default: native /tmp on WSL/9p for --from-zero)")
    ap.add_argument("--keep-work", action="store_true", help="keep temporary --work-dir after build")
    ap.add_argument("--jobs-stages", type=int, default=0,
                    help="parallel stage workers (default: auto when --from-zero, else 1)")
    ap.add_argument("--profile", choices=("dev", "prod"), default="prod",
                    help="rootfs/userspace profile")
    ap.add_argument("--kernel-profile", choices=("field",), default="field",
                    help="kernel config profile (ADR-0041)")
    ap.add_argument("--git-sha", help="recorded git sha (default: HEAD, short)")
    ap.add_argument("--sbom-sha256", help="recorded SBOM digest (default: run the sbom stage)")
    ap.add_argument("--created", help="SBOM created timestamp (default: the commit time)")
    ap.add_argument("--kernel-src", help="patched Linux tree (enables kernel/boot/wifi-modules)")
    ap.add_argument("--kbuild", help="out-of-tree kernel build directory")
    ap.add_argument("--wifi-modules", action="store_true",
                    help="rebuild the five WiFi modules from the kernel stage's tree")
    ap.add_argument("--wifi-modules-out", default="_local/build/source-built-wifi/wifi-modules-g18")
    ap.add_argument("--pmic-modules", action="store_true",
                    help="stage the SPMI controller and the POWER key's driver into the rootfs "
                         "(needs --kernel-src and --kbuild)")
    ap.add_argument("--gen", help="the generation this image introduces (g18, g19...);"
                                  " required by the boot and update-kernel stages")
    ap.add_argument("--hostap-src", help="hostap.git checkout at the sources.lock pin")
    ap.add_argument("--patches", help="OpenWrt hostapd patch series directory")
    ap.add_argument("--extras", help="OpenWrt package src/ extras directory")
    ap.add_argument("--openwrt-tarball", help="pinned openwrt tarball to derive patches/extras")
    ap.add_argument("--libnl", help="static libnl prefix for hostapd")
    ap.add_argument("--signed-boot", help="MTK-signed p25 image for the bundle stage")
    ap.add_argument("--signed-boot-update", help="MTK-signed update kernel for the bundle stage")
    ap.add_argument("--plan", action="store_true", help="print the plan and check inputs; run nothing")
    ap.add_argument("--json", action="store_true")
    return ap


def main(argv: list[str] | None = None) -> int:
    args = make_parser().parse_args(argv)

    try:
        specs = stage_specs(args)
        names = selected(args)
        require_gen(args, names)
        missing_stage = [n for n in names if n not in specs]
        if missing_stage:
            raise PlanError(
                f"stage(s) {', '.join(missing_stage)} need arguments: "
                + "; ".join(f"{n}: {needs_for(n)}" for n in missing_stage))
        # the kernel's tree proves itself before a plan is printed or a stage runs
        tree = prove_tree(args, names)
        if args.plan:
            return print_plan(specs, names, args.json)
        # the run itself checks inputs first: no half-built image
        rows = check_plan(specs, names)
        missing = [f"{stage}: {label}" for stage, label, ok in rows if not ok]
        if missing:
            raise PlanError("missing input(s): " + "; ".join(missing)
                            + "\n  stage pinned inputs: python3 tools/build/stage_inputs.py"
                            + " (see docs/reference/build-inputs.md)")
        if args.sbom_sha256 is None and "sbom" not in names:
            print("image_build: note: no sbom stage and no --sbom-sha256; "
                  "the image records 'unknown'", file=sys.stderr)
        out = Path(args.out).resolve() if Path(args.out).is_absolute() else ROOT / args.out
        record = {"version": args.version, "git_sha": args.git_sha or git("rev-parse", "--short=7", "HEAD"),
                  "dirty": tree_dirty(), "stages": []}
        if tree:
            record["kernel"] = kernel_block(out, tree) or {
                "gen": tree["gen"], "recipe": tree["recipe"], "tree_commit": tree["tree_commit"]}
        context: dict[str, str] = {}
        workers = args.jobs_stages or (min(8, os.cpu_count() or 4) if args.from_zero else 1)
        work_root, auto_cleanup = resolve_work_root(args, out)
        if workers > 1:
            run_dag(names, specs, record, context, workers)
        else:
            for name in names:
                record["stages"].append(run_stage(name, specs[name], context))
                if name == "sbom":
                    context[SBOM_TOKEN] = sha256(specs["sbom"]["outputs"][0])
        if auto_cleanup and work_root and work_root.exists() and not args.keep_work:
            shutil.rmtree(work_root, ignore_errors=True)
        built = out / "kernel" / KERNEL_RECORD
        if "kernel" in names and built.is_file():
            # the kernel block is the build's own record, not a second telling of it
            record["kernel"] = json.loads(built.read_text(encoding="utf-8"))
        (out / f"image-build-{args.version}.json").write_text(
            json.dumps(record, indent=2) + "\n", encoding="utf-8")
    except PlanError as exc:
        print(f"image_build: {exc}", file=sys.stderr)
        return 2
    except StageFailure as exc:
        print(f"image_build: {exc}", file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as exc:
        print(f"image_build: stage command failed ({exc.returncode}): "
              f"{' '.join(map(str, exc.cmd))}", file=sys.stderr)
        return 1
    print(f"image_build: OK {args.version}; {len(names)} stage(s); record "
          f"{rel(out / f'image-build-{args.version}.json')}")
    if "boot" in names and "bundle" not in names:
        print("image_build: next: sign the boot image and the update kernel "
              "(docs/reference/boot-image-signing.md), pad them to 32 MiB, then run the "
              "bundle stage with --signed-boot/--signed-boot-update")
    return 0


def needs_for(stage: str) -> str:
    return {
        "kernel": "--kernel-src --gen",
        "boot": "--kernel-src --gen",
        "update-kernel": "--kernel-src --gen",
        "pmic-modules": "--kernel-src --gen",
        "wifi-modules": "--kernel-src --wifi-modules",
        "hostapd": "--hostap-src --patches/--extras or --openwrt-tarball",
        "rootfs": "--base-image or --base-root",
        "bundle": "--signed-boot --signed-boot-update",
    }.get(stage, "no extra arguments")


if __name__ == "__main__":
    raise SystemExit(main())
