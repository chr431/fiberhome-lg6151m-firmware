#!/usr/bin/env python3
"""What names a kernel recipe, and the registry that binds a name to it (ADR-0046).

A kernel is decided by five inputs. Each is owned by one tracked file and
reduced here to one SHA-256, so that a tree, a build directory, an output and
a generation can be compared without a path or a label in sight:

    base       the registered base archive            sources.lock
    dt         the board DT composed as the tree carries it   board/lg6151m + patches
    series     every patch in patches/kernel/
    config     config_merge.py's output for the profile
    toolchain  the compiler and the linker about to run

`recipe` hashes the five, one per line. It is what `kernel_generation.py`
writes into a tree's manifest and what `kernel_build.sh` compares at its
entry; this module only defines the digests and reads and writes the tables,
so no tool owns a second copy of them.

Runs in WSL/Linux where the toolchain is; `repo` is a parameter because a
host test builds its own.
"""
from __future__ import annotations

import datetime as dt
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))
from _common import read_tsv_rows  # noqa: E402  (one TSV reader for every table)

PATCH_DIR = "patches/kernel"
BOARD = "board/lg6151m"
TREE_DTS = "arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dts"
BASE_ROW = "kernel-base-6.18.44-mt6990"
BASE_ARCHIVE = f"_local/sources/{BASE_ROW}.tar.zst"
BASE_DERIVATION = "configs/kernel/base-derivation.tsv"
BASE_CONFIG = "configs/kernel/base-6.18.44.config"
PROFILE = "configs/kernel/profiles/field.conf"
REGISTRY = "configs/kernel/generations.tsv"
TREE_MANIFEST = ".v5-tree.json"
KBUILD_STAMP = ".v5-kbuild.json"
GCC = "aarch64-linux-gnu-gcc"
LD = "aarch64-linux-gnu-ld"
PARTS = ("base", "dt", "series", "config", "toolchain")
SOURCES_HEADER = ("name", "url", "ref", "sha256", "license", "notes")
TOOLCHAIN_HEADER = ("name", "version", "source", "sha256", "notes")
REGISTRY_HEADER = ("gen", "status", "clock", *PARTS, "recipe", "image_sha256", "dtb_sha256",
                   "uts_version", "cpio_mtime", "boot_img_sha256", "tree_commit",
                   "first_deployed", "notes")
GEN = re.compile(r"g[0-9]+")
STATUS = ("staged", "current", "retired")
CLOCK = ("commit", "legacy")
UNKNOWN = "-"
# What may never change once a row is written (v5check compares with HEAD)
IMMUTABLE = ("clock", *PARTS, "recipe", "image_sha256", "dtb_sha256", "uts_version", "cpio_mtime",
             "tree_commit")


class IdentityError(RuntimeError):
    """A digest cannot be computed, or a table does not say what it must: nothing is written."""


def sha256_file(path: Path) -> str:
    # file_digest: one call in C that lets go of the GIL, which is what makes
    # the 1.7 GB tree digest seconds rather than a minute a thread
    with Path(path).open("rb") as fh:
        return hashlib.file_digest(fh, "sha256").hexdigest()


def git(repo: Path, *args: str) -> str:
    proc = subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True)
    if proc.returncode != 0:
        raise IdentityError(f"git {' '.join(args)} failed in {repo}: {proc.stderr.strip()[:200]}")
    return proc.stdout.strip()


def commit_time(repo: Path, commit: str = "HEAD") -> str:
    """The commit's time the way the SBOM's `--created` writes it (UTC, seconds)."""
    stamp = int(git(repo, "show", "-s", "--format=%ct", commit))
    return dt.datetime.fromtimestamp(stamp, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def run_patch(tree: Path, patch_file: Path, *flags: str) -> subprocess.CompletedProcess:
    """patch(1) at fuzz 0; the one call every caller makes. Never asks a question.

    A reversal is not run with --batch: asked "Unreversed patch detected!
    Ignoring -R.", batch mode answers yes and applies the patch forward instead
    - and exits 0 (measured 2026-11-29, GNU patch 2.7.6). With no answer at
    all (an empty stdin) it keeps -R, skips the patch and exits 1, which is
    the truth about a tree that lacks the patch.
    """
    reversing = "-R" in flags
    return subprocess.run(["patch", "-p1", "--fuzz=0", "--no-backup-if-mismatch",
                           *(() if reversing else ("--batch",)), *flags,
                           "-d", str(tree), "-i", str(patch_file)],
                          stdin=subprocess.DEVNULL, capture_output=True, text=True)


def run_fork_patch(tree: Path, patch_file: Path) -> subprocess.CompletedProcess:
    """The fork's own series, the way OpenWrt applies it: patch(1)'s default fuzz.

    Strictness belongs to the series this repository owns (`run_patch`). The
    fork's 535 patches are applied as its build system applies them, because
    at least one of them does not apply at fuzz 0 (measured 2026-11-29:
    700-02, sch_cake, hunk 37 of 38) and this repository does not edit them.
    A hunk that still fails is a stop, which the V4 script's recipe was not.
    """
    return subprocess.run(["patch", "-p1", "--batch", "--no-backup-if-mismatch",
                           "-d", str(tree), "-i", str(patch_file)],
                          stdin=subprocess.DEVNULL, capture_output=True, text=True)


def lock_rows(repo: Path, name: str, header: tuple[str, ...]) -> list[list[str]]:
    return read_tsv_rows(Path(repo) / name, header=header)


def base_digest(repo: Path) -> str:
    for row in lock_rows(repo, "sources.lock", SOURCES_HEADER):
        if row[0] == BASE_ROW:
            return row[3]
    raise IdentityError(f"sources.lock has no row {BASE_ROW}: the base is not registered")


def patches(repo: Path) -> list[Path]:
    found = sorted((Path(repo) / PATCH_DIR).glob("*.patch"))
    if not found:
        raise IdentityError(f"{PATCH_DIR} holds no patch")
    return found


def series_digest(repo: Path) -> str:
    h = hashlib.sha256()
    for path in patches(repo):
        h.update(f"{sha256_file(path)}  {path.name}\n".encode())
    return h.hexdigest()


def dt_patches(repo: Path) -> list[Path]:
    """The patches that change the board DT, found by their header - not by a list."""
    marker = f"+++ b/{TREE_DTS}"
    return [path for path in patches(repo) if marker in path.read_text(encoding="utf-8", errors="replace")]


def compose_dt(repo: Path) -> bytes:
    """The board DT exactly as tests/unit/test_board_dts.py composes it."""
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp) / TREE_DTS
        work.parent.mkdir(parents=True)
        shutil.copyfile(Path(repo) / BOARD / Path(TREE_DTS).name, work)
        for path in dt_patches(repo):
            result = run_patch(tmp, path, "-N")
            if result.returncode != 0 or list(Path(tmp).rglob("*.rej")):
                raise IdentityError(f"{path.name} does not apply to the tracked DT at fuzz 0")
        return work.read_bytes()


def config_digest(repo: Path, profile: str = PROFILE) -> str:
    """sha256 of what config_merge.py writes for the profile, relative paths and all.

    A subprocess on purpose: the digest must be of the file the build is
    handed, header lines included, not of a second rendering of the same
    merge.
    """
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "merged.config"
        proc = subprocess.run([sys.executable, "tools/build/config_merge.py", "--base", BASE_CONFIG,
                               "--profile", profile, "--out", str(out)],
                              cwd=repo, capture_output=True, text=True)
        if proc.returncode != 0 or not out.is_file():
            raise IdentityError(f"config_merge.py failed for {profile}: {proc.stdout.strip()[-200:]}")
        return sha256_file(out)


def toolchain_lines() -> dict[str, str]:
    lines: dict[str, str] = {}
    for part, tool in (("gcc", GCC), ("ld", LD)):
        proc = subprocess.run([tool, "--version"], capture_output=True, text=True)
        if proc.returncode != 0 or not proc.stdout:
            raise IdentityError(f"{tool} --version did not answer: the cross toolchain is not on PATH")
        lines[part] = proc.stdout.splitlines()[0]
    return lines


def toolchain_digest(lines: dict[str, str]) -> str:
    return hashlib.sha256(f"{lines['gcc']}\n{lines['ld']}\n".encode()).hexdigest()


def toolchain(repo: Path) -> dict[str, str]:
    """The measured toolchain, refused when it is not the locked one."""
    lines = toolchain_lines()
    rows = {row[0]: row[1] for row in lock_rows(repo, "toolchain.lock", TOOLCHAIN_HEADER)}
    for part, name in (("gcc", "gcc-aarch64-linux-gnu"), ("ld", "binutils-aarch64-linux-gnu")):
        if name not in rows:
            raise IdentityError(f"toolchain.lock has no row {name}")
        if rows[name] != lines[part]:
            raise IdentityError(f"{part} is not the locked one:\n  lock: {rows[name]}\n  here: {lines[part]}")
    return {"gcc": lines["gcc"], "ld": lines["ld"], "digest": toolchain_digest(lines)}


def recipe(parts: dict[str, str]) -> str:
    return hashlib.sha256("".join(f"{name} {parts[name]}\n" for name in PARTS).encode()).hexdigest()


def parts(repo: Path, profile: str = PROFILE, dt: bytes | None = None) -> dict[str, str]:
    """The five digests of the repository as it stands, and their recipe.

    `dt` is the composed DT a caller has already made; it is hashed, not
    recomposed, so a check reads the repository once.
    """
    composed = compose_dt(repo) if dt is None else dt
    found = {"base": base_digest(repo), "dt": hashlib.sha256(composed).hexdigest(),
             "series": series_digest(repo), "config": config_digest(repo, profile),
             "toolchain": toolchain(repo)["digest"]}
    return {**found, "recipe": recipe(found)}


def tree_digest(tree: Path, skip: str = TREE_MANIFEST) -> tuple[str, int]:
    """sha256 over every entry of a tree: type, mode, content, path, in path order.

    The content digest of a whole tree (ADR-0046 4.3). A symlink is hashed by
    its target, a directory by its mode, so a swapped link or a setuid bit is a
    different tree. The files are hashed by sha256sum(1), many at a time: a
    Python read of the kernel tree's 98,000 entries took 34 s (2026-11-29),
    which is too long for the entry check of every build; this takes a second.
    """
    tree = Path(tree)
    lines: list[str] = []
    modes: dict[str, int] = {}
    files: list[bytes] = []
    pending = [tree]
    while pending:
        with os.scandir(pending.pop()) as entries:
            for entry in entries:
                path = Path(entry.path)
                if path == tree / skip:
                    continue
                rel = path.relative_to(tree).as_posix()
                mode = entry.stat(follow_symlinks=False).st_mode & 0o7777
                if entry.is_symlink():
                    target = hashlib.sha256(os.fsencode(os.readlink(path))).hexdigest()
                    lines.append(f"l{mode:04o} {target} {rel}")
                elif entry.is_dir(follow_symlinks=False):
                    lines.append(f"d{mode:04o} - {rel}")
                    pending.append(path)
                else:
                    modes[rel] = mode
                    files.append(b"./" + os.fsencode(path.relative_to(tree)))
    if files:
        hashed = subprocess.run(["xargs", "-0", "-P", str(min(32, os.cpu_count() or 2)), "-n", "256", "sha256sum"],
                                input=b"\0".join(files) + b"\0", capture_output=True, cwd=tree, check=True)
        for line in hashed.stdout.decode("utf-8", "surrogateescape").splitlines():
            digest, name = line.split("  ", 1)
            rel = name[2:] if name.startswith("./") else name
            if line.startswith("\\") or rel not in modes:
                raise IdentityError(f"sha256sum named {line[:80]!r}, which is not an entry of {tree}")
            lines.append(f"f{modes[rel]:04o} {digest} {rel}")
    lines.sort()
    return hashlib.sha256("\n".join(lines).encode() + (b"\n" if lines else b"")).hexdigest(), len(lines)


def registry(repo: Path) -> list[dict[str, str]]:
    path = Path(repo) / REGISTRY
    if not path.is_file():
        return []
    return [dict(zip(REGISTRY_HEADER, row)) for row in read_tsv_rows(path, header=REGISTRY_HEADER)]


def write_registry(repo: Path, rows: list[dict[str, str]], lead: str = "") -> None:
    for row in rows:
        for cell in row.values():
            if "\t" in cell or "\n" in cell:
                raise IdentityError(f"a registry cell carries a tab or a newline: {cell[:60]}")
    text = lead + "\t".join(REGISTRY_HEADER) + "\n" + "".join(
        "\t".join(row.get(name, "") for name in REGISTRY_HEADER) + "\n" for row in rows)
    path = Path(repo) / REGISTRY
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


def row_for(repo: Path, gen: str) -> dict[str, str] | None:
    for row in registry(repo):
        if row["gen"] == gen:
            return row
    return None


def flash_generation(text: str) -> str:
    """The generation the newest boot-g<N> row of flash-state.tsv names."""
    found = re.findall(r"boot-(g[0-9]+)", text)
    if not found:
        raise IdentityError("flash-state.tsv names no boot-g<N> generation")
    return found[-1]


if __name__ == "__main__":
    print(__doc__)
