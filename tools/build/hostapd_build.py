#!/usr/bin/env python3
"""Rebuild the AP-MLD hostapd from the pinned hostap and OpenWrt sources.

The image ships two hostapd builds (tools/build/wifi_overlay.py pins both by
size and SHA-256). The MLO one - `usr/sbin/hostapd.mlo`, the binary that serves
`ap-mld0` - had no recipe in the repository until audit W15: sources.lock named
a script under `_local/work/wifi/`, which no other workstation has. This tool
is that recipe, with the pin as its acceptance test.

Inputs, each pinned by sources.lock:

  * hostap.git at 831364bf02710ad09c2f27d3efa92abeeb5634c0 (the OpenWrt master
    pin of 2026-08-07); a git checkout is required so the build starts from
    `git archive HEAD` and never from whatever the tree happens to hold.
  * the openwrt-mt6990 tarball: its `package/network/services/hostapd/patches`
    series and its `src/` extras (ubus/ucode stubs, radius, build_features).
  * a static libnl-3/libnl-genl-3 prefix, because hostapd's nl80211 driver
    needs them and the image carries no shared stack.

The patch series is applied with fuzz 3, sorted by name, minus the documented
drop list, and a patch that leaves a `.rej` is rolled back and dropped - the
same rule the 2026-11-13 build used. When `_applied.txt` sits beside the patch
directory, the computed applied set must equal it: the list is the record of
what the shipped binary was built from, so a newer `patch` that changes the
outcome is a stop, not a new recipe.

The result must equal wifi_overlay.py's pin for `usr/sbin/hostapd.mlo`
(size and SHA-256). That check is the whole point: the tool either reproduces
the artifact the image ships or it fails.

Runs inside WSL/Linux. Host-only: no device, no network, writes only below
`--out` (default `_local/build/source-built-wifi/hostapd-mlo`).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

TOOLS_BUILD = Path(__file__).resolve().parent
ROOT = TOOLS_BUILD.parents[1]
sys.path.insert(0, str(TOOLS_BUILD))

import wifi_overlay  # noqa: E402  (the pin owner: one place holds the hash)

HOSTAP_PIN = "831364bf02710ad09c2f27d3efa92abeeb5634c0"
OPENWRT_LOCK_NAME = "openwrt-mt6990"
SOURCES_LOCK = ROOT / "sources.lock"
DEFAULT_OUT = ROOT / "_local" / "build" / "source-built-wifi" / "hostapd-mlo"
IMAGE_PATH = "usr/sbin/hostapd.mlo"
# The workstation's static libnl prefix (docs/runbooks/image-build.md builds
# against it). A convenience default, not a precondition: the recipe's inputs
# are the pins, so a host without this prefix is not a broken host.
WORKSTATION_LIBNL = "/root/wifi-src/libnl-inst"

# The drop rule of 2026-11-13: these patch families never applied to the
# 2026-08 snapshot. mbedtls backend (we build against internal TLS),
# interworking, and the SCS/MSCS/DSCP QoS neighbourhood whose creators fail
# on this snapshot while the rest cross-references scs.h. Everything else in
# the OpenWrt series applies (pure AP-MLD patches included).
PREDROP = (
    "110-", "120-", "130-", "135-", "140-", "141-", "142-", "143-",
    "144-", "145-", "146-", "147-", "148-", "149-", "166-",
    "850-", "851-", "852-", "853-", "854-", "855-", "856-", "857-",
    "858-", "859-", "860-", "861-", "862-", "868-", "869-", "871-",
    "872-", "873-", "875-", "881-", "884-", "885-",
)

# OpenWrt package src/ extras: the ubus/ucode stubs hostapd's OpenWrt build
# declares, the radius helpers moved by the series, and build_features.h.
EXTRAS = {
    "ap/ubus.c": "src/ap/ubus.c",
    "ap/ubus.h": "src/ap/ubus.h",
    "ap/ucode.c": "src/ap/ucode.c",
    "ap/ucode.h": "src/ap/ucode.h",
    "hostapd/radius.c": "hostapd/radius.c",
    "utils/build_features.h": "src/utils/build_features.h",
    "utils/ucode.c": "src/utils/ucode.c",
    "utils/ucode.h": "src/utils/ucode.h",
}

# WPA2-PSK profile: the 2026-08 snapshot dropped EC/bignum from the internal
# crypto backend, so SAE/DPP/OWE need an openssl-class backend the deployed
# AP is not built against. See wifi_overlay.py and the alpha.35 note.
CONFIG_APPEND = (
    "CONFIG_DRIVER_NL80211=y",
    "CONFIG_LIBNL32=y",
    "CONFIG_IEEE80211N=y",
    "CONFIG_IEEE80211AC=y",
    "CONFIG_IEEE80211AX=y",
    "CONFIG_IEEE80211BE=y",
    "CONFIG_TLS=internal",
    "CONFIG_INTERNAL_LIBTOMMATH=y",
    "CONFIG_CRYPTO=internal",
    "CONFIG_ACS=y",
    "CONFIG_DEBUG_FILE=y",
)
CONFIG_DISABLE = ("CONFIG_SAE", "CONFIG_DPP", "CONFIG_DPP2", "CONFIG_OWE")


class BuildError(RuntimeError):
    """A precondition or a build step failed; the tool fails closed."""


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def pin() -> tuple[int, str]:
    size, digest = wifi_overlay.BINARIES[IMAGE_PATH][1:]
    return size, digest


def dir_exists(path: Path | str) -> bool:
    """Path.is_dir(), except that a path this user may not read is "no".

    A hosted runner has a /root it can stat and not read: the first push's
    check job (2026-12-09) died there with PermissionError, before argparse
    had run. Probing a convenience default is not a precondition, so the
    probe answers "absent" instead of raising.
    """
    try:
        return Path(path).is_dir()
    except OSError:
        return False


def default_libnl() -> str:
    """--libnl's default: the local build prefix, else the workstation's.

    libnl_build.sh writes _local/build/libnl; where that exists it wins, and
    the workstation prefix only stands in where it does not. Absent both, the
    local prefix is the answer - build() then says which prefix it wanted.
    """
    local = str(ROOT / "_local" / "build" / "libnl")
    if dir_exists(local):
        return local
    return WORKSTATION_LIBNL if dir_exists(WORKSTATION_LIBNL) else local


def read_lock_row(name: str) -> dict[str, str]:
    """One sources.lock row, as a dict (the lock is TSV with a header)."""
    lines = SOURCES_LOCK.read_text(encoding="utf-8").splitlines()
    header = lines[0].split("\t")
    for line in lines[1:]:
        cols = line.split("\t")
        if cols and cols[0] == name and len(cols) == len(header):
            return dict(zip(header, cols))
    raise BuildError(f"sources.lock has no row {name!r}")


def select_patches(names: list[str]) -> tuple[list[str], list[str]]:
    """Split a sorted patch list into (apply, drop) by the PREDROP prefixes."""
    apply, drop = [], []
    for name in sorted(names):
        if any(name.startswith(prefix) for prefix in PREDROP):
            drop.append(name)
        else:
            apply.append(name)
    return apply, drop


def config_text(defconfig: str) -> str:
    """The hostapd .config: defconfig, the four features off, pins appended."""
    out = []
    for line in defconfig.splitlines():
        if any(line.startswith(flag + "=") for flag in CONFIG_DISABLE):
            out.append("##no " + line.split("=", 1)[0])
        else:
            out.append(line)
    out.extend(CONFIG_APPEND)
    return "\n".join(out) + "\n"


def require_file(path: Path, what: str) -> None:
    if not path.is_file():
        raise BuildError(f"missing {what}: {path}")


def run(cmd: list[str], cwd: Path, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, cwd=str(cwd), env=env, capture_output=True, text=True)
    if proc.returncode != 0:
        tail = (proc.stderr or proc.stdout).strip().splitlines()[-12:]
        raise BuildError(f"{' '.join(cmd)} failed ({proc.returncode}):\n" + "\n".join(tail))
    return proc


def export_source(src: Path, dest: Path, allow_unpinned: bool) -> str:
    if not (src / ".git").exists():
        raise BuildError(f"--hostap-src must be a git checkout (no .git in {src})")
    head = run(["git", "-C", str(src), "rev-parse", "HEAD"], ROOT).stdout.strip()
    if head != HOSTAP_PIN and not allow_unpinned:
        raise BuildError(
            f"hostap source is {head}, sources.lock pins {HOSTAP_PIN}; "
            "check out the pin or pass --allow-unpinned-source")
    dest.mkdir(parents=True)
    # git archive HEAD, so a dirty working tree (a previous recipe run) cannot
    # leak into the build - the tree at /root/wifi-src was 141 files dirty.
    archive = subprocess.Popen(["git", "-C", str(src), "archive", "HEAD"],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    untar = subprocess.run(["tar", "-x", "-C", str(dest)], stdin=archive.stdout,
                           capture_output=True, text=True)
    archive.stdout.close()
    stderr = archive.stderr.read().decode(errors="replace")
    if archive.wait() != 0 or untar.returncode != 0:
        raise BuildError("git archive | tar -x failed: " + (stderr + untar.stderr).strip())
    return head


def extract_openwrt(tarball: Path, dest: Path) -> Path:
    """Verify a pinned openwrt-mt6990 tarball and extract the hostapd inputs."""
    row = read_lock_row(OPENWRT_LOCK_NAME)
    got = sha256(tarball)
    if got != row["sha256"]:
        raise BuildError(f"{tarball} is {got}, sources.lock pins {row['sha256']}")
    prefix = "package/network/services/hostapd/"
    wanted = (prefix + "patches/", prefix + "src/")
    dest.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tarball) as tf:
        members = []
        for m in tf.getmembers():
            if not (m.isfile() or m.isdir()):
                continue
            norm = m.name.lstrip("./")
            idx = norm.find(prefix)
            if idx == -1:
                continue
            sub = norm[idx:]
            if sub.startswith(wanted):
                members.append((m, Path(sub[len(prefix):])))
        if not members:
            raise BuildError(f"{tarball} carries no {prefix} data")
        for member, rel in members:
            target = dest / rel
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            with tf.extractfile(member) as fh, target.open("wb") as out:
                shutil.copyfileobj(fh, out)
            target.chmod(0o644)
    return dest


def applied_list(patches: Path) -> list[str]:
    path = patches / "_applied.txt"
    if not path.is_file():
        return []
    return [line.strip() for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]


def check_applied(applied: list[str], expected: list[str]) -> None:
    """The computed set must equal the record the shipped binary was built from."""
    if applied != sorted(expected):
        missing = sorted(set(expected) - set(applied))
        extra = sorted(set(applied) - set(expected))
        raise BuildError(
            "applied patch set differs from _applied.txt "
            f"(missing {missing[:5]}, unexpected {extra[:5]})")


def apply_series(tree: Path, patches: Path) -> tuple[list[str], list[str]]:
    apply, predropped = select_patches([p.name for p in patches.glob("*.patch")])
    applied, dropped = [], list(predropped)
    for name in apply:
        patch_file = patches / name
        proc = subprocess.run(
            ["patch", "-p1", "--fuzz=3", "--no-backup-if-mismatch", "-s"],
            cwd=str(tree), stdin=patch_file.open("rb"), capture_output=True)
        rejects = list(tree.rglob("*.rej"))
        if proc.returncode != 0 or rejects:
            # Partial application: roll the whole patch back and drop it.
            subprocess.run(["patch", "-R", "-p1", "--fuzz=3",
                            "--no-backup-if-mismatch", "-s"],
                           cwd=str(tree), stdin=patch_file.open("rb"),
                           capture_output=True)
            for rej in rejects:
                rej.unlink()
            dropped.append(name)
        else:
            applied.append(name)
    return applied, dropped


def copy_extras(extras_src: Path, tree: Path) -> None:
    for src_rel, dest_rel in EXTRAS.items():
        src = extras_src / src_rel
        if not src.is_file() and (extras_src / "src" / src_rel).is_file():
            src = extras_src / "src" / src_rel
        require_file(src, f"OpenWrt extra {src_rel}")
        dest = tree / dest_rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dest)


def main() -> int:
    size, digest = pin()
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--hostap-src", type=Path, help="git checkout of hostap.git at the pin")
    ap.add_argument("--patches", type=Path, help="OpenWrt hostapd patch series directory")
    ap.add_argument("--extras", type=Path, help="OpenWrt package src/ extras directory")
    ap.add_argument("--openwrt-tarball", type=Path,
                    help=f"pinned {OPENWRT_LOCK_NAME} tarball; extracts patches/extras")
    ap.add_argument("--libnl", default=default_libnl(),
                    help="static libnl-3/libnl-genl-3 prefix")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--cc", default="aarch64-linux-musl-gcc")
    ap.add_argument("--strip", default="aarch64-linux-musl-strip")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 8)
    ap.add_argument("--allow-unpinned-source", action="store_true",
                    help="build a source tree other than the sources.lock commit")
    ap.add_argument("--no-applied-list", action="store_true",
                    help="do not require the computed applied set to match _applied.txt")
    ap.add_argument("--no-pin-check", action="store_true",
                    help="do not fail when deterministic/reproducible flags change the historical sha256 pin")
    ap.add_argument("--plan", action="store_true", help="check inputs and print the plan")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()

    try:
        return build(args, size, digest)
    except BuildError as exc:
        print(f"hostapd_build: {exc}", file=sys.stderr)
        return 2


def build(args: argparse.Namespace, size: int, digest: str) -> int:
    plan: dict[str, object] = {
        "tool": "hostapd_build",
        "image_path": IMAGE_PATH,
        "expected_size": size,
        "expected_sha256": digest,
        "hostap_pin": HOSTAP_PIN,
        "predrop": list(PREDROP),
        "steps": [],
    }

    patches, extras = args.patches, args.extras
    if args.openwrt_tarball:
        require_file(args.openwrt_tarball, "openwrt tarball")
        derived = ROOT / "_local" / "build" / "openwrt-hostapd-input"
        extract_openwrt(args.openwrt_tarball, derived)
        patches = patches or derived / "patches"
        extras = extras or derived / "src"
    if not patches or not extras:
        raise BuildError("give --patches/--extras, or --openwrt-tarball to derive them")
    if not patches.is_dir():
        raise BuildError(f"patch series not found: {patches}")
    if not extras.is_dir():
        raise BuildError(f"OpenWrt extras not found: {extras}")

    names = sorted(p.name for p in patches.glob("*.patch"))
    if not names:
        raise BuildError(f"no *.patch in {patches}")
    apply, predropped = select_patches(names)
    plan["series"] = {"total": len(names), "apply": len(apply), "predrop": len(predropped)}
    plan["steps"].append(f"export hostap.git {HOSTAP_PIN} -> scratch tree")
    plan["steps"].append(f"apply {len(apply)} patches (fuzz 3), drop on reject")
    plan["steps"].append(f"copy {len(EXTRAS)} OpenWrt extras")
    plan["steps"].append("write .config (WPA2-PSK, internal TLS)")
    plan["steps"].append(f"make -j{args.jobs} CC={args.cc} against {args.libnl}")
    plan["steps"].append(f"strip; require {size} B / {digest}")

    libnl_pc = Path(args.libnl) / "lib" / "pkgconfig"
    if not (libnl_pc / "libnl-3.0.pc").is_file():
        raise BuildError(f"static libnl not found under {args.libnl} "
                         "(set --libnl to a prefix with lib/pkgconfig/libnl-3.0.pc)")
    if "/" in args.cc:
        require_file(Path(args.cc), "cross compiler")
    if args.plan:
        print(json.dumps(plan, indent=2) if args.json else
              "\n".join([f"hostapd_build: {IMAGE_PATH}"] +
                        [f"  {i}. {s}" for i, s in enumerate(plan["steps"], 1)]))
        return 0
    if not args.hostap_src:
        raise BuildError("--hostap-src is required to build")
    if not (args.hostap_src / ".git").exists():
        raise BuildError(f"--hostap-src is not a git checkout: {args.hostap_src}")

    out: Path = args.out
    out.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix="hostapd-mlo-"))
    try:
        tree = scratch / "hostap"
        head = export_source(args.hostap_src, tree, args.allow_unpinned_source)
        applied, dropped = apply_series(tree, patches)
        expected = applied_list(patches)
        if expected and not args.no_applied_list:
            check_applied(applied, expected)
        copy_extras(extras, tree)

        hostapd_dir = tree / "hostapd"
        require_file(hostapd_dir / "defconfig", "hostapd defconfig")
        (hostapd_dir / ".config").write_text(
            config_text((hostapd_dir / "defconfig").read_text(encoding="utf-8")),
            encoding="utf-8")

        env = dict(os.environ)
        env.update({"PKG_CONFIG_PATH": "", "PKG_CONFIG_LIBDIR": str(libnl_pc),
                    "PKG_CONFIG_SYSROOT_DIR": "/", "TZ": "UTC", "LC_ALL": "C"})
        extra_cflags = f"-Os -I{args.libnl}/include -I{args.libnl}/include/libnl3 -DCONFIG_LIBNL20"
        ldflags = f"-static -L{args.libnl}/lib"
        if args.no_pin_check or os.environ.get("V5_REPRODUCIBLE") == "1":
            extra_cflags += f" -ffile-prefix-map={tree}=/src/hostap -fdebug-prefix-map={tree}=/src/hostap -frandom-seed=v5"
            ldflags += " -Wl,--build-id=none"
        run(["make", f"-j{args.jobs}", f"CC={args.cc}",
             f"EXTRA_CFLAGS={extra_cflags}",
             f"LDFLAGS={ldflags}",
             "LIBS=-lnl-3 -lnl-genl-3 -lpthread"],
            cwd=hostapd_dir, env=env)
        built = hostapd_dir / "hostapd"
        require_file(built, "built hostapd")
        run([args.strip, str(built)], cwd=hostapd_dir)

        got_size, got_sha = built.stat().st_size, sha256(built)
        if not args.no_pin_check and (got_size, got_sha) != (size, digest):
            raise BuildError(
                f"rebuilt hostapd is {got_size} B / {got_sha}; "
                f"wifi_overlay.py pins {size} B / {digest}. "
                "The recipe did not reproduce the shipped artifact - do not "
                "re-pin without a device proof (alpha.35 section 2).")
        target = out / "hostapd"
        shutil.copyfile(built, target)
        target.chmod(0o755)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)

    print(f"hostapd_build: OK {target} {got_size} B {got_sha}")
    print(f"  source {head}; applied {len(applied)} patches, dropped {len(dropped)}")
    if args.json:
        print(json.dumps({"sha256": got_sha, "size": got_size,
                          "applied": len(applied), "dropped": dropped}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
