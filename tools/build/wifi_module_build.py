#!/usr/bin/env python3
"""Reproducibly build the patched Linux 6.18.44 mt76/mt7996e module stack.

This is a host-side build driver, not a device tool. Supply a disposable Linux
6.18.44 source directory and a prepared kernel build directory (or an
out-of-tree build tree). It verifies the tracked two-line E13 patch, copies
both trees to fresh names before changing them, applies the patch to the source
copy, and runs the kernel's own in-tree module build on the mt76 stack. All outputs
default to the ignored _local/ directory. No vendor binary, firmware, EEPROM,
credential, tarball, raw build log, or device write is performed by this tool.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PATCH = ROOT / "patches" / "kernel" / "0001-mt76-mt7996-drop-global-beacon-gcd.patch"
SOURCES_LOCK = ROOT / "sources.lock"
INIT_REL = Path("drivers/net/wireless/mediatek/mt76/mt7996/init.c")
MT76_REL = Path("drivers/net/wireless/mediatek/mt76")
DEFAULT_OUT = ROOT / "_local" / "build" / "source-built-wifi" / "mt7996e"
KERNEL_PIN = "0f72d938f06828e82c90405174fe572287db7bfe089e2fc46572a99a7f240d43"
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
GCD_LINE = "\t.beacon_int_min_gcd = 100,\n"
MODULE_NAMES = ("mt76.ko", "mt76-connac-lib.ko", "mt7996e.ko", "mac80211.ko", "cfg80211.ko")
# The second edit the module stack carries (2026-12-03, checklist row 36): the
# EEPROM log lines, tracked as a patch and applied with git to the disposable
# copy only. It is not a patches/kernel/ file because that series is the
# kernel Image's identity, and this change lives in the mt7996e.ko the overlay
# ships. The tokens prove the copy carries it before make runs.
EEPROM_PATCH = ROOT / "patches" / "wifi" / "0001-mt76-mt7996-eeprom-source-log.patch"
EEPROM_PATCH_FILES = {
    Path("drivers/net/wireless/mediatek/mt76/mt7996/eeprom.c"):
        "eeprom: %s, %s (var.type %d, var.fem %s",
    Path("drivers/net/wireless/mediatek/mt76/mt7996/init.c"):
        "variant: type %d (strap 0x%08x)",
}
GIT_APPLY = ["git", "apply", "--whitespace=nowarn"]
SENSITIVE_SUFFIXES = {".ko", ".o", ".bin", ".xz", ".gz", ".log"}


class BuildError(RuntimeError):
    """Fail-closed build precondition or command failure."""


def read_text(path: Path) -> str:
    """Read UTF-8 text and normalize CRLF for reproducible LF patching.

    Path.read_text(newline=...) only exists since Python 3.13 and the CI runner
    pins 3.12, so open the file instead of calling the path helper.
    """
    with path.open(encoding="utf-8", newline="") as handle:
        return handle.read().replace("\r\n", "\n")


def repo_text(rel: str) -> str:
    return read_text(ROOT / rel)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def source_pin(name: str = "linux-6.18.44") -> dict[str, str]:
    with SOURCES_LOCK.open(encoding="utf-8", newline="") as handle:
        rows = list(csv.DictReader(handle, delimiter="\t"))
    matches = [row for row in rows if row["name"] == name]
    if len(matches) != 1:
        raise BuildError(f"sources.lock: expected one {name} row, got {len(matches)}")
    row = matches[0]
    if row["ref"] != "6.18.44":
        raise BuildError(f"sources.lock: {name} ref is {row['ref']!r}, expected 6.18.44")
    if row["sha256"] != KERNEL_PIN:
        raise BuildError(f"sources.lock: {name} sha256 does not match the 6.18.44 pin")
    return row


def verify_archive(archive: Path, expected: str | None = None) -> str:
    if not archive.is_file():
        raise BuildError(f"kernel archive is not a regular file: {archive}")
    value = expected or source_pin()["sha256"]
    observed = sha256_file(archive)
    if observed != value:
        raise BuildError(f"kernel archive sha256 mismatch: expected {value}, got {observed}")
    return observed


def parse_patch(patch_text: str) -> tuple[list[str], list[str]]:
    """Validate the unified-diff hunks, ignoring descriptive patch headers."""
    _, _, diff = patch_text.partition("--- a/")
    if not diff:
        raise BuildError("tracked patch is missing its unified diff")
    lines = ("--- a/" + diff).splitlines(keepends=True)
    in_hunk = False
    removed: list[str] = []
    added: list[str] = []
    for line in lines:
        if line.startswith("@@"):
            in_hunk = True
            continue
        if not in_hunk:
            continue
        if line.startswith("--- ") or line.startswith("+++ "):
            continue
        if line.startswith("-"):
            removed.append(line[1:])
        elif line.startswith("+"):
            added.append(line[1:])
    if len(removed) != 2 or any(line != GCD_LINE for line in removed) or added:
        raise BuildError("tracked patch must remove exactly two global GCD lines and add nothing")
    return removed, added


def apply_text_patch(text: str, patch_text: str) -> str:
    parse_patch(patch_text)
    if "BIT(NL80211_IFTYPE_ADHOC)" not in text:
        raise BuildError("ADHOC limits are missing; refusing a different patch")
    lines = text.splitlines(keepends=True)
    starts = [
        i for i, line in enumerate(lines)
        if line.startswith("static const struct ieee80211_iface_combination ")
        and "_global" in line
    ]
    expected = ("if_comb_global = {", "if_comb_global_7992 = {")
    if len(starts) != 2 or not all(token in lines[i] for i, token in zip(starts, expected)):
        raise BuildError("init.c does not contain the two expected global iface combinations")
    for start in starts:
        end = next((i for i in range(start + 1, len(lines)) if lines[i] == "};\n"), None)
        if end is None:
            raise BuildError("unterminated global iface combination in init.c")
        gcd = [i for i in range(start, end) if lines[i] == GCD_LINE]
        if len(gcd) != 1:
            raise BuildError("expected exactly one global GCD assignment before patching")
    if text.count(GCD_LINE) != 3:
        raise BuildError("init.c must have two global GCD lines plus the per-radio if_comb line")
    # Delete only the two lines inside the two global structures, preserving all
    # other bytes and the AP/MESH/STA-only if_comb assignment.
    drop: set[int] = set()
    for start in starts:
        end = next(i for i in range(start + 1, len(lines)) if lines[i] == "};\n")
        drop.update(i for i in range(start, end) if lines[i] == GCD_LINE)
    patched = "".join(line for i, line in enumerate(lines) if i not in drop)
    return patched


def patch_is_already_applied(text: str) -> bool:
    return text.count(GCD_LINE) == 1 and "if_comb = {" in text


def _git_env(tree: Path) -> dict[str, str]:
    # A tree that sits under some repository is still a plain directory here:
    # discovery stops above it, so the patch's paths are read from the tree.
    return {**os.environ, "GIT_CEILING_DIRECTORIES": str(tree.resolve().parent)}


def git_patch_state(tree: Path, patch: Path) -> str:
    """"applies" when the patch fits the tree as it stands, "already-applied"
    when its reverse does, and a BuildError when neither does: a source the
    patch was not written against fails here, before anything is built."""
    for flags, state in (([], "applies"), (["-R"], "already-applied")):
        result = subprocess.run(GIT_APPLY + ["--check", *flags, str(patch)],
                                cwd=tree, env=_git_env(tree), capture_output=True, text=True)
        if result.returncode == 0:
            return state
    detail = result.stderr.strip().splitlines()
    raise BuildError(f"{patch.name} fits neither way: {detail[-1] if detail else 'git apply failed'}")


def apply_git_patch(tree: Path, patch: Path,
                    expect: dict[Path, str] = EEPROM_PATCH_FILES) -> str:
    """Apply a tracked unified diff to a plain tree: exact context, no fuzz,
    and nothing written when it is already there. Every file in expect must
    carry its token afterwards."""
    state = git_patch_state(tree, patch)
    if state == "applies":
        result = subprocess.run(GIT_APPLY + [str(patch)], cwd=tree, env=_git_env(tree),
                                capture_output=True, text=True)
        if result.returncode != 0:
            raise BuildError(f"git apply failed: {result.stderr.strip()[:300]}")
        state = "applied"
    for rel, token in expect.items():
        if token not in read_text(tree / rel):
            raise BuildError(f"{rel.name} does not carry the EEPROM log line after the patch")
    return state


def patch_preimage(patch_text: str) -> dict[Path, str]:
    """The files a unified diff expects, rebuilt from its own context and
    removed lines: enough for git to apply the diff against, at an offset,
    which is how the tracked patch is proved without the kernel source."""
    files: dict[Path, str] = {}
    rel: Path | None = None
    for line in patch_text.splitlines(keepends=True):
        if line.startswith("--- a/"):
            rel = Path(line[6:].strip())
            files.setdefault(rel, [])
        elif rel is None or line.startswith(("+++ ", "@@", "#", "\\")):
            continue
        elif line[:1] in (" ", "-"):
            files[rel].append(line[1:])
    return {name: "".join(lines) for name, lines in files.items()}


def selftest_git_patch(patch: Path, files: dict[Path, str], expect: dict[Path, str]) -> None:
    """The mechanism on a synthetic tree: applies, is idempotent, refuses a
    tree the patch was not written against, and spots a missing log line."""
    with tempfile.TemporaryDirectory() as td:
        tree = Path(td) / "tree"
        for rel, text in files.items():
            (tree / rel).parent.mkdir(parents=True, exist_ok=True)
            (tree / rel).write_text(text, encoding="utf-8", newline="")
        assert apply_git_patch(tree, patch, expect) == "applied"
        assert apply_git_patch(tree, patch, expect) == "already-applied"
        (tree / next(iter(files))).write_text("something else\n", encoding="utf-8")
        try:
            git_patch_state(tree, patch)
        except BuildError:
            pass
        else:
            raise AssertionError("a tree the patch does not fit did not fail closed")


def find_ko(root: Path, name: str) -> Path | None:
    matches = sorted(root.rglob(name))
    return matches[0] if matches else None


def run_command(command: list[str], *, dry_run: bool = False) -> None:
    printable = " ".join(command)
    if dry_run:
        print(f"DRY-RUN: {printable}")
        return
    print(f"RUN: {printable}")
    result = subprocess.run(command, cwd=ROOT, check=False)
    if result.returncode != 0:
        raise BuildError(f"command failed with exit {result.returncode}: {printable}")


def resolve_inputs(args: argparse.Namespace) -> dict[str, object]:
    src = Path(args.src).resolve()
    build = Path(args.build).resolve()
    out = (ROOT / args.out).resolve() if not Path(args.out).is_absolute() else Path(args.out).resolve()
    if not src.is_dir() or not (src / "Makefile").is_file():
        raise BuildError(f"--src is not a Linux source directory: {src}")
    if not build.is_dir() or not (build / "Makefile").is_file():
        raise BuildError(f"--build is not a prepared kernel build directory: {build}")
    if not (build / ".config").is_file():
        raise BuildError(f"prepared build directory has no .config: {build}")
    if src == ROOT or src == ROOT.parent or build == ROOT or build == ROOT.parent:
        raise BuildError("refusing to use the repository or its parent as a disposable tree")
    if src in build.parents or build in src.parents:
        raise BuildError("source and build directory must not contain one another")
    init = src / INIT_REL
    if not init.is_file():
        raise BuildError(f"missing Linux 6.18.44 mt7996 source: {init}")
    init_text = read_text(init)
    if "if_comb_global_7992" not in init_text or "if_comb = {" not in init_text:
        raise BuildError("source init.c does not look like Linux 6.18.44 MT7996/MT7992")
    if "BIT(NL80211_IFTYPE_ADHOC)" not in init_text or "if_limits_global" not in init_text:
        raise BuildError("ADHOC/global limits are missing; refusing a different patch")
    if args.disposable_source_root is None:
        raise BuildError("a fresh --disposable-source-root is required; the source is copied before patching")
    disposable_root = Path(args.disposable_source_root).resolve()
    if disposable_root == ROOT or ROOT in disposable_root.parents:
        raise BuildError("disposable source root must be outside the repository tree")
    if disposable_root.exists() and any(disposable_root.iterdir()):
        raise BuildError(f"disposable source root is not empty: {disposable_root}")
    # Both sides resolved: `out` is, and a `_local/` that is a symlink (a
    # test venue's mirror carries one) must not read as outside itself.
    local_out = (ROOT / "_local").resolve()
    if out != local_out and local_out not in out.parents:
        raise BuildError(f"output must be under ignored repository _local/: {out}")
    if any(out.suffix.lower() in SENSITIVE_SUFFIXES for _ in [0]):
        raise BuildError("output path must be a directory")
    return {
        "src": src,
        "build": build,
        "out": out,
        "init_text": init_text,
        "disposable_root": disposable_root,
    }


# The kernel's own `make modules`, not M=: an external (M=) build compiles the
# same sources as another kind of module - no intree=Y, so loading it taints
# the kernel "O", and its .text differs by a few hundred bytes from the
# kernel's own build of the same files (measured 2026-12-03). The shipped set
# was the kernel's own in-tree build. It has to be the whole module set, not
# the three files as single targets: an in-tree modpost of three modules
# alone cannot see what mac80211 exports and fails on every ieee80211_*
# symbol. Expect a whole module build, not three files: on a copy of the
# prepared build directory make regenerates the config headers first, and
# every module object compiles again (measured 2026-12-03).
MODULE_TARGET = "modules"


def build_command(src_copy: Path, build_copy: Path, args: argparse.Namespace) -> list[str]:
    return [
        "make", "-C", str(src_copy), "O=" + str(build_copy),
        "ARCH=" + args.arch, "CROSS_COMPILE=" + args.cross_compile,
        "-j" + str(args.jobs), MODULE_TARGET,
    ]


def strip_command(target: Path, args: argparse.Namespace) -> list[str]:
    # the form the overlay pins: the kernel's own module, debug sections removed
    return [args.cross_compile + "strip", "--strip-debug", str(target)]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Build the patched Linux 6.18.44 mt76/mt7996e module stack from disposable source copies.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--src", required=True, help="Linux 6.18.44 source directory")
    parser.add_argument("--build", required=True, help="prepared kernel build directory with .config")
    parser.add_argument("--disposable-source-root", help="empty parent for fresh source/build copies (required outside dry-run)")
    parser.add_argument("--out", default=DEFAULT_OUT.relative_to(ROOT).as_posix(), help="ignored output directory")
    parser.add_argument("--arch", default=os.environ.get("ARCH", "arm64"), help="kernel ARCH")
    parser.add_argument("--cross-compile", default=os.environ.get("CROSS_COMPILE", "aarch64-linux-gnu-"), help="kernel CROSS_COMPILE")
    # the default is hostapd_build.py's; the whole module build wants it
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("JOBS", str(os.cpu_count() or 8))), help="parallel make jobs")
    parser.add_argument("--patch", default=str(PATCH), help="tracked E13 patch")
    parser.add_argument("--eeprom-patch", default=str(EEPROM_PATCH),
                        help="tracked EEPROM log patch, applied to the module copy only")
    parser.add_argument("--kernel-archive", help="optional linux-6.18.44 tarball to verify against sources.lock")
    parser.add_argument("--expected-kernel-sha256", help="override the archive hash for an offline helper test")
    parser.add_argument("--dry-run", action="store_true", help="validate all host-side inputs and print build command")
    parser.add_argument("--check", action="store_true", help="validate pins, patch, inputs, and exit without building")
    parser.add_argument("--selftest", action="store_true", help="run built-in host assertions and exit")
    args = parser.parse_args(argv)
    try:
        if args.selftest:
            selftest()
            print("wifi_module_build: selftest OK")
            return 0
        pin = source_pin()
        patch_text = read_text(Path(args.patch).resolve())
        parse_patch(patch_text)
        if args.kernel_archive:
            verified = verify_archive(Path(args.kernel_archive).resolve(), args.expected_kernel_sha256)
            print(f"kernel archive sha256 OK: {verified}")
        inputs = resolve_inputs(args)
        src: Path = inputs["src"]  # type: ignore[assignment]
        build: Path = inputs["build"]  # type: ignore[assignment]
        out: Path = inputs["out"]  # type: ignore[assignment]
        disposable_root: Path = inputs["disposable_root"]  # type: ignore[assignment]
        init_text: str = inputs["init_text"]  # type: ignore[assignment]
        if patch_is_already_applied(init_text):
            patched_text = init_text
            patch_state = "already-applied"
        else:
            patched_text = apply_text_patch(init_text, patch_text)
            patch_state = "would-apply"
        if patched_text.count(GCD_LINE) != 1:
            raise BuildError("patched init.c must retain exactly one per-radio if_comb GCD assignment")
        if "BIT(NL80211_IFTYPE_ADHOC)" not in patched_text:
            raise BuildError("patched init.c must retain ADHOC limits")
        if "if_comb = {" not in patched_text:
            raise BuildError("patched init.c must retain per-radio AP/MESH/STA if_comb")
        eeprom_patch = Path(args.eeprom_patch).resolve()
        if not eeprom_patch.is_file():
            raise BuildError(f"tracked EEPROM log patch is missing: {eeprom_patch}")
        eeprom_patch_state = git_patch_state(src, eeprom_patch)
        src_copy = disposable_root / "source"
        build_copy = disposable_root / "build"
        command = build_command(src_copy, build_copy, args)
        plan = {
            "kernel_pin": pin["sha256"],
            "patch": str(Path(args.patch).resolve()),
            "patch_state": patch_state,
            "eeprom_patch": str(eeprom_patch),
            "eeprom_patch_state": eeprom_patch_state,
            "source_copy": str(src_copy),
            "build_copy": str(build_copy),
            "output": str(out),
            "make": command,
            "modules": list(MODULE_NAMES),
            "device_write": False,
        }
        if args.dry_run or args.check:
            for key, value in plan.items():
                print(f"{key}={value}")
            print("wifi_module_build: " + ("check OK" if args.check else "dry-run OK"))
            return 0
        disposable_root.mkdir(parents=True, exist_ok=False)
        shutil.copytree(src, src_copy)
        shutil.copytree(build, build_copy)
        (src_copy / INIT_REL).write_text(patched_text, encoding="utf-8", newline="")
        eeprom_patch_state = apply_git_patch(src_copy, eeprom_patch)
        # The output kernel build Makefile and generated command files may carry
        # the original srctree. Point all textual references to the fresh copy
        # before the module build, preserving binary build artifacts.
        old_src = str(src).encode("utf-8")
        new_src = str(src_copy).encode("utf-8")
        for path in sorted(build_copy.rglob("*")):
            if not path.is_file() or path.is_symlink():
                continue
            try:
                data = path.read_bytes()
            except OSError:
                continue
            if old_src in data and len(old_src) == len(new_src):
                path.write_bytes(data.replace(old_src, new_src))
        out.mkdir(parents=True, exist_ok=True)
        run_command(command, dry_run=False)
        copied: list[str] = []
        for name in MODULE_NAMES:
            found = find_ko(src_copy, name) or find_ko(build_copy, name)
            if not found:
                raise BuildError(f"expected module was not built: {name}")
            target = out / name
            shutil.copy2(found, target)
            run_command(strip_command(target, args))
            # the proof that it was an in-tree build survives the strip
            if b"intree=Y" not in target.read_bytes():
                raise BuildError(f"{name} is not an in-tree module (no intree=Y): refusing it")
            copied.append(target.name)
        print("wifi_module_build: OK outputs=" + ",".join(copied))
        return 0
    except (BuildError, OSError, ValueError, csv.Error) as exc:
        print(f"wifi_module_build: FAIL {exc}", file=sys.stderr)
        return 2


def selftest() -> None:
    patch_text = read_text(PATCH)
    parse_patch(patch_text)
    pin = source_pin()
    assert pin["sha256"] == KERNEL_PIN
    assert SHA256_RE.match(pin["sha256"])
    original = (
        "static const struct ieee80211_iface_combination if_comb_global = {\n"
        "\t.limits = &if_limits_global,\n"
        + GCD_LINE + "};\n\n"
        "static const struct ieee80211_iface_combination if_comb_global_7992 = {\n"
        "\t.limits = &if_limits_global,\n"
        + GCD_LINE + "};\n\n"
        "static const struct ieee80211_iface_combination if_comb = {\n"
        "\t.beacon_int_infra_match = true,\n"
        + GCD_LINE + "};\n"
        "BIT(NL80211_IFTYPE_ADHOC)\n"
    )
    patched = apply_text_patch(original, patch_text)
    assert patched.count(GCD_LINE) == 1
    assert patch_is_already_applied(patched)
    assert "BIT(NL80211_IFTYPE_ADHOC)" in patched
    with tempfile.TemporaryDirectory() as td:
        archive = Path(td) / "linux-6.18.44.tar.xz"
        archive.write_bytes(b"test bytes")
        expected = sha256_file(archive)
        assert verify_archive(archive, expected) == expected
        try:
            verify_archive(archive, "0" * 64)
        except BuildError:
            pass
        else:
            raise AssertionError("archive hash mismatch did not fail closed")
    # the second edit, on a synthetic tree: git applies it, sees it already
    # there, refuses a tree it was not written against, and checks its token
    with tempfile.TemporaryDirectory() as td:
        nl, tab = chr(10), chr(9)
        patch = Path(td) / "synthetic.patch"
        patch.write_text(nl.join([
            "--- a/d/a.c", "+++ b/d/a.c", "@@ -1,4 +1,4 @@",
            " int a(void)", " {", "-" + tab + "return 0;",
            "+" + tab + "return 1;", " }", "",
        ]), encoding="utf-8", newline="")
        selftest_git_patch(
            patch, {Path("d/a.c"): nl.join(["int a(void)", "{", tab + "return 0;", "}", ""])},
            {Path("d/a.c"): "return 1;"})
    # the tracked patch itself, against the tree its own hunks describe: it
    # applies, it leaves both log lines, and applying it again is a no-op
    with tempfile.TemporaryDirectory() as td:
        tree = Path(td) / "preimage"
        for rel, text in patch_preimage(read_text(EEPROM_PATCH)).items():
            (tree / rel).parent.mkdir(parents=True, exist_ok=True)
            (tree / rel).write_text(text, encoding="utf-8", newline="")
        assert apply_git_patch(tree, EEPROM_PATCH) == "applied"
        assert apply_git_patch(tree, EEPROM_PATCH) == "already-applied"


if __name__ == "__main__":
    raise SystemExit(main())
