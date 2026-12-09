#!/usr/bin/env python3
"""kernel_generation.py - prepare, prove and register a kernel generation (ADR-0046 T2).

A generation tree is the registered base, the tracked board DT and every
patch in `patches/kernel/`, assembled here and read-only. Until this tool
existed a tree was known by its directory name: `/root/v5-kernel` (the base)
and `/root/v5-kernel-g19` (a generation) differed by nothing a build checked,
and a kernel built from the base came within one signing window of slot A.

    python3 tools/build/kernel_generation.py prepare  --gen g<N> [--root DIR] [--replace]
    python3 tools/build/kernel_generation.py verify   --dir <tree> [--gen g<N>]   # every build's entry check
    python3 tools/build/kernel_generation.py check    --gen g<N> --recipe <K>    # the registry's word on a tree
    python3 tools/build/kernel_generation.py toolchain                             # the lock's, measured
    python3 tools/build/kernel_generation.py stamp    --kbuild <dir> --tree <tree>  # claims a build directory
    python3 tools/build/kernel_generation.py record   --kbuild <dir> --out <dir> --requested <config> --clock <clock>
    python3 tools/build/kernel_generation.py declare  --gen g<N> ...              # a generation built before this ADR
    python3 tools/build/kernel_generation.py register --gen g<N> --build <kernel-build.json>
    python3 tools/build/kernel_generation.py signed   --gen g<N> --boot-img <file>
    python3 tools/build/kernel_generation.py deployed --gen g<N> [--on YYYY-MM-DD]
    python3 tools/build/kernel_generation.py prune   [--root DIR] [--apply] [--budget-gb N]
    python3 tools/build/kernel_generation.py list

What the kernel root may hold (docs/reference/kernel-build-governance.md
section 4.6): the family of the current generation - its tree and every build
directory named after it - and one generation in progress; every other
stamped family is stale. `prepare` removes what is stale before it cuts, and
refuses when the current family and one generation at full size do not fit
the budget (`V5_KERNEL_BUDGET_GB`, 60 GiB). `prune` lists the same verdicts
and removes only with `--apply`. A directory that is nobody's by its stamp
is foreign: it is never removed, and it is named. A stale family whose build
directory was written in the last half hour is in use, and stays for now.

What `verify` refuses, before any compiler runs:

  * a tree without a manifest - the base, a scratch tree, a hand-made copy;
  * a `.rej` anywhere under it;
  * a series that does not reverse at fuzz 0, in reverse order on a scratch
    copy of the files it touches. Two patches of this series overlap in
    their context (0004 and 0006, both in ccci_hif_dpmaif.c), so one patch
    reversed alone proves nothing - 0004 does not reverse alone on a correct
    tree. Reversed in reverse order and whole, the tree carries exactly the
    tracked change;
  * a board DT that is not the tracked one composed with its patches;
  * a recipe that moved under the tree: the repository's five digests no
    longer equal the manifest's. The tree is prepared again, never repaired;
  * content that differs from the manifest's digest of the whole tree.

`prepare` needs a clean repository at HEAD and the registered base's
archive; any failure removes the directory it was making. `register` turns
a `kernel-build.json` into a row of `configs/kernel/generations.tsv`;
`declare` writes the row of a generation built before this ADR, from the
evidence named on its command line, once.

Host-only: no device write, no network. Runs in WSL/Linux. `--repo` and
`--root` are parameters because a host test builds its own.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kernel_identity as ki  # noqa: E402  (the digests and the tables: one owner)
import kernel_repro  # noqa: E402  (where the stamps of an Image are)

DEFAULT_ROOT = os.environ.get("V5_KERNEL_ROOT", "/root/v5")
IMAGE = "arch/arm64/boot/Image"
DTB = "arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dtb"
UTS_HEADER = "include/generated/utsversion.h"
SCHEMA = "v5.tree.v1"
REGISTRY_LEAD = (
    "# configs/kernel/generations.tsv - one row per kernel generation (ADR-0046).\n"
    "# Owner: docs/reference/kernel-build-governance.md section 4.4. Written by\n"
    "# tools/build/kernel_generation.py (declare, register, signed, deployed) and\n"
    "# checked by tools/check/v5check.py; edit it through the tool. A row's clock,\n"
    "# its digests and its hashes are immutable once written: the same label is the\n"
    "# same recipe and the same Image. clock: commit (built at its tree's commit\n"
    "# time) or legacy (built before the ADR, at the wall clock). cpio_mtime is the\n"
    "# mtime of the built-in initramfs of a legacy row, the second pin of its clock.\n")
UNKNOWN = ki.UNKNOWN
# Room on the build host (docs/reference/kernel-build-governance.md section 4.6).
# A generation at full size is its tree (1.7 GB), its build (8.4 GB with debug
# information), the update kernel's build and the WiFi modules' source root
# (section 9.4; 24 GiB covers the four). The budget is the host's to raise.
FAMILY_RESERVE_GB = 24
DEFAULT_BUDGET_GB = int(os.environ.get("V5_KERNEL_BUDGET_GB", "60"))
IN_USE_SECONDS = 30 * 60
GIB = 1 << 30


class GenerationError(RuntimeError):
    """A refusal: the reason names the patch, file or digest at fault."""


def say(message: str) -> None:
    print(f"kernel_generation: {message}", file=sys.stderr, flush=True)


def load_manifest(tree: Path) -> dict:
    path = tree / ki.TREE_MANIFEST
    if not path.is_file():
        raise GenerationError(f"{tree} has no {ki.TREE_MANIFEST}: not a generation tree"
                              " (the base, a scratch tree, a hand-made copy)")
    return json.loads(path.read_text(encoding="utf-8"))


def touched(repo: Path) -> dict[str, list[Path]]:
    """Every file the series changes, by the `+++ b/` headers of its patches."""
    files: dict[str, list[Path]] = {}
    for patch_file in ki.patches(repo):
        for line in patch_file.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("+++ b/"):
                files.setdefault(line[6:].split("\t")[0], []).append(patch_file)
    return files


def last_lines(result: subprocess.CompletedProcess) -> str:
    lines = (result.stdout + result.stderr).strip().splitlines()
    return " | ".join(line.strip() for line in lines[-2:])


def series_reverses(repo: Path, tree: Path) -> None:
    """The tree carries exactly the tracked series, or the first patch it does not carry."""
    scratch = Path(tempfile.mkdtemp(prefix="v5-series-"))
    try:
        for rel in touched(repo):
            if (tree / rel).is_file():
                (scratch / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(tree / rel, scratch / rel)
        for patch_file in reversed(ki.patches(repo)):
            result = ki.run_patch(scratch, patch_file, "-R")
            if result.returncode != 0:
                raise GenerationError(f"{patch_file.name} does not reverse at fuzz 0 on {tree}:"
                                      " the tree does not carry exactly the tracked series ("
                                      + last_lines(result) + ")")
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


def inspect(repo: Path, tree: Path, composed: bytes) -> None:
    """What the tree itself must satisfy, manifest or not."""
    for dirpath, _dirnames, filenames in os.walk(tree):
        for name in filenames:
            if name.endswith(".rej"):
                raise GenerationError(f"{Path(dirpath) / name} is in the tree: a patch was applied"
                                      " by hand, or against a different base")
    series_reverses(repo, tree)
    dts = tree / ki.TREE_DTS
    if not dts.is_file() or dts.read_bytes() != composed:
        raise GenerationError(f"{ki.TREE_DTS} in {tree} is not the tracked DT composed with its"
                              f" patches (sha256 {hashlib.sha256(composed).hexdigest()[:16]}...)")


def verify(repo: Path, tree: Path, gen: str | None = None) -> dict:
    """The entry check of every build: one refusal, naming its cause."""
    manifest = load_manifest(tree)
    if manifest.get("role") != "generation":
        raise GenerationError(f"{tree} is a {manifest.get('role')} tree, not a generation tree")
    if gen and manifest.get("gen") != gen:
        raise GenerationError(f"{tree} is {manifest.get('gen')}, not {gen}:"
                              " a generation is one tree and one label")
    composed = ki.compose_dt(repo)
    inspect(repo, tree, composed)
    now = ki.parts(repo, dt=composed)
    moved = [name for name in ki.PARTS if manifest.get(name) != now[name]]
    if moved:
        raise GenerationError(f"the recipe moved under {tree} ({', '.join(moved)}): prepare again,"
                              " never repair a tree")
    digest, entries = ki.tree_digest(tree)
    if digest != manifest.get("tree_digest"):
        raise GenerationError(f"{tree} differs from its manifest ({entries} entries now,"
                              f" {manifest.get('entries')} registered): it was edited, or is"
                              " incomplete; prepare again")
    return manifest


def make_writable(tree: Path) -> None:
    if not tree.is_symlink():
        os.chmod(tree, tree.lstat().st_mode | 0o700)
    for dirpath, dirnames, filenames in os.walk(tree):
        for name in dirnames + filenames:
            path = Path(dirpath) / name
            if not path.is_symlink():
                os.chmod(path, path.lstat().st_mode | 0o700)


def discard(tree: Path) -> None:
    if tree.exists():
        make_writable(tree)
        shutil.rmtree(tree)


def unpack(archive: Path, to: Path) -> None:
    zstd = subprocess.Popen(["zstd", "-dc", str(archive)], stdout=subprocess.PIPE)
    try:
        subprocess.run(["tar", "-x", "--strip-components=1", "-C", str(to)], stdin=zstd.stdout, check=True)
    finally:
        zstd.stdout.close()
    if zstd.wait() != 0:
        raise GenerationError(f"zstd failed while reading {archive}")


def scan(path: Path) -> tuple[int, float]:
    """What a directory holds - bytes on disk, a file with several names counted once -
    and the newest mtime in it."""
    total, seen, newest = 0, set(), 0.0
    for dirpath, dirnames, filenames in os.walk(path):
        for name in dirnames + filenames:
            info = os.lstat(Path(dirpath) / name)
            key = (info.st_dev, info.st_ino)
            if key not in seen:
                seen.add(key)
                total += getattr(info, "st_blocks", 0) * 512
            newest = max(newest, info.st_mtime)
    return total, newest


def read_stamp(path: Path) -> dict | None:
    try:
        held = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    return held if isinstance(held, dict) else None


def member(entry: Path, role: str) -> tuple[str | None, str, str]:
    """What a directory under <root>/kernel or <root>/kbuild is, by its stamp: the
    generation it belongs to (None when it is nobody's), its kind - tree, base,
    build, twin - and, for a foreign directory, why it is one. A twin is a build
    directory's named satellite (`g<N>-update`, `g<N>-wifi`): it carries no stamp
    and goes with the stamped directory it is named after."""
    if role == "kernel":
        held = read_stamp(entry / ki.TREE_MANIFEST)
        if held is None:
            return None, "", f"no {ki.TREE_MANIFEST}"
        if held.get("role") == "base":
            return None, "base", ""
        gen = held.get("gen")
        if held.get("role") != "generation" or not ki.GEN.fullmatch(str(gen)) or entry.name != gen:
            return None, "", (f"{ki.TREE_MANIFEST} names {held.get('role')} {gen},"
                              " not this directory's generation")
        return gen, "tree", ""
    held = read_stamp(entry / ki.KBUILD_STAMP)
    if held is not None:
        gen = held.get("gen")
        if not ki.GEN.fullmatch(str(gen)):
            return None, "", f"{ki.KBUILD_STAMP} names no generation"
        if not (entry.name == gen or entry.name.startswith(gen + "-")):
            return None, "", f"stamped for {gen}, named {entry.name}"
        return gen, "build", ""
    head = entry.name.split("-", 1)[0]
    if "-" in entry.name and ki.GEN.fullmatch(head) \
            and member(entry.parent / head, role)[0] == head:
        return head, "twin", ""
    return None, "", f"no {ki.KBUILD_STAMP}"


def gib(n: int | float) -> str:
    return f"{n / GIB:.1f}"


def number(gen: str) -> int:
    return int(gen[1:])


def families(root: Path) -> dict:
    """The kernel root by generation family - a generation's tree and every build
    directory named after it - with what each directory holds."""
    answer: dict = {"families": {}, "base": [], "foreign": []}
    for role in ("kernel", "kbuild"):
        parent = root / role
        if parent.is_symlink():
            answer["foreign"].append({"gen": None, "path": str(parent), "name": role, "role": role,
                                      "kind": "", "bytes": 0, "newest": 0.0, "why": "a symlink"})
            continue
        if not parent.is_dir():
            continue
        for entry in sorted(parent.iterdir()):
            if entry.is_symlink() or not entry.is_dir():
                answer["foreign"].append({"gen": None, "path": str(entry), "name": entry.name,
                                          "role": role, "kind": "", "bytes": 0, "newest": 0.0,
                                          "why": "a symlink" if entry.is_symlink() else "not a directory"})
                continue
            gen, kind, why = member(entry, role)
            size, newest = scan(entry)
            item = {"gen": gen, "path": str(entry), "name": entry.name, "role": role, "kind": kind,
                    "bytes": size, "newest": newest}
            if kind == "base":
                answer["base"].append(item)
            elif gen is None:
                answer["foreign"].append({**item, "why": why})
            else:
                answer["families"].setdefault(gen, {"gen": gen, "members": []})["members"].append(item)
    for family in answer["families"].values():
        family["bytes"] = sum(item["bytes"] for item in family["members"])
    return answer


def room(repo: Path, root: Path, working: str | None = None, now: float | None = None) -> dict:
    """What the kernel root holds and what may go (section 4.6). The family of the
    current generation stays, and so does one in progress: the generation being
    prepared, or else the highest one above the current. Every other stamped family
    is stale, unless a directory of its own was written in the last half hour: then
    it is in use, and stays for now. Without exactly one current row nothing is
    judged."""
    now = time.time() if now is None else now
    state = families(root)
    current = [row["gen"] for row in ki.registry(repo) if row["status"] == "current"]
    state["current"] = current[0] if len(current) == 1 else None
    if state["current"] is None:
        state["working"] = None
    elif working is not None:
        state["working"] = working
    else:
        above = [gen for gen in state["families"] if number(gen) > number(state["current"])]
        state["working"] = max(above, key=number) if above else None
    state["verdict"] = {}
    for gen, family in state["families"].items():
        if gen == state["current"]:
            state["verdict"][gen] = "current"
        elif gen == state["working"]:
            state["verdict"][gen] = "in progress"
        elif state["current"] is None:
            state["verdict"][gen] = "unjudged"
        else:
            # any directory of the family written a moment ago: a build running, a tree being cut
            latest = max((item["newest"] for item in family["members"]), default=0.0)
            state["verdict"][gen] = "in use" if now - latest < IN_USE_SECONDS else "stale"
    for name, verdicts in (("kept_bytes", ("current", "in progress", "unjudged")),
                           ("in_use_bytes", ("in use",)),
                           ("stale_bytes", ("stale",))):
        state[name] = sum(family["bytes"] for gen, family in state["families"].items()
                          if state["verdict"][gen] in verdicts)
    state["foreign_bytes"] = sum(item["bytes"] for item in state["base"] + state["foreign"])
    return state


def prune(repo: Path, root: Path, apply: bool = False, working: str | None = None,
          budget_gb: int = DEFAULT_BUDGET_GB, now: float | None = None,
          listed: dict | None = None) -> dict:
    """`room`, and with apply what is stale is removed - each directory by its stamp
    again, right before it goes, a family's satellites before the directory they are
    named after; one that is not what it was when listed stays. Nothing else is
    touched. Without exactly one current row an apply is refused: nothing on disk
    is judged. `listed` is an earlier `room` of the same root, for a caller that
    showed it first."""
    state = listed or room(repo, root, working, now)
    state["root"] = str(root)
    state["budget_bytes"] = budget_gb * GIB
    state["reserve_bytes"] = FAMILY_RESERVE_GB * GIB
    state["removed"], state["kept_back"], state["freed"] = [], [], 0
    if not apply:
        return state
    if state["current"] is None:
        raise GenerationError("the registry names no current generation: nothing on disk is"
                              " judged stale, so nothing is removed")
    for gen in sorted(state["families"], key=number):
        if state["verdict"][gen] != "stale":
            continue
        members = sorted(state["families"][gen]["members"], key=lambda item: -len(item["name"]))
        for item in members:
            path = Path(item["path"])
            again = member(path, item["role"])
            head = path.name.split("-", 1)[0]
            # a satellite whose stamped directory went before it is nobody's now, by name still this family's
            same = again[0] == gen or (item["kind"] == "twin"
                                       and again[2] == f"no {ki.KBUILD_STAMP}" and head == gen)
            if path.is_symlink() or not same:
                state["kept_back"].append({**item, "why": "not what it was when it was listed"})
                continue
            size, _ = scan(path)
            discard(path)
            state["removed"].append({**item, "bytes": size})
            state["freed"] += size
    return state


def make_room(repo: Path, root: Path, gen: str, budget_gb: int = DEFAULT_BUDGET_GB,
              now: float | None = None) -> dict:
    """What `prepare` does about the room before it cuts: what is stale goes, each
    directory named; then what stays - the current family, what is in use, what is
    nobody's - and one generation at full size must fit the budget, or the cut is
    refused."""
    state = prune(repo, root, working=gen, budget_gb=budget_gb, now=now)
    if state["current"] is None:
        if state["families"]:
            say("room: the registry names no current generation; nothing on disk is judged stale")
    else:
        # the same listing, read once: every directory is checked again before it goes
        state = prune(repo, root, apply=True, working=gen, budget_gb=budget_gb, now=now, listed=state)
    for item in state["removed"]:
        say(f"room: removed {item['gen']} {item['role']}/{item['name']} ({item['kind']}),"
            f" {gib(item['bytes'])} GiB: neither the current generation ({state['current']})"
            f" nor the one in progress ({state['working']})")
    stays = (state["kept_bytes"] + state["in_use_bytes"] + state["foreign_bytes"]
             + sum(item["bytes"] for item in state["kept_back"]))
    state["stays_bytes"] = stays
    if stays + state["reserve_bytes"] > state["budget_bytes"]:
        raise GenerationError(
            f"the kernel root cannot hold a generation next to what stays: {gib(stays)} GiB stay"
            f" (the current family {state['current']}, what is in use, what is nobody's), a"
            f" generation at full size takes {FAMILY_RESERVE_GB} GiB, and the budget is"
            f" {budget_gb} GiB (V5_KERNEL_BUDGET_GB): raise it on a bigger disk, or settle"
            " what is in use and what is nobody's")
    return state


def prepare(repo: Path, gen: str, root: Path, replace: bool, budget_gb: int = DEFAULT_BUDGET_GB,
            now: float | None = None) -> dict:
    if not ki.GEN.fullmatch(gen):
        raise GenerationError(f"{gen!r} is not a generation label (g<N>)")
    head = ki.git(repo, "rev-parse", "HEAD")
    dirty = ki.git(repo, "status", "--porcelain")
    if dirty:
        raise GenerationError("the repository is not clean, and a tree is cut from a commit:\n  "
                              + "\n  ".join(dirty.splitlines()[:5]))
    archive = repo / ki.BASE_ARCHIVE
    if not archive.is_file():
        raise GenerationError(f"no {archive}: the registered base is not here")
    want = ki.base_digest(repo)
    got = ki.sha256_file(archive)
    if got != want:
        raise GenerationError(f"{archive.name} is {got[:16]}, sources.lock pins {want[:16]}")
    tree = root / "kernel" / gen
    if tree.exists() and not replace:
        raise GenerationError(f"{tree} exists: --replace discards it and prepares again")
    # every refusal above has had its say; from here the cut has side effects
    make_room(repo, root, gen, budget_gb, now)
    if tree.exists():
        discard(tree)
    tree.parent.mkdir(parents=True, exist_ok=True)
    tree.mkdir()
    try:
        unpack(archive, tree)
        dts = tree / ki.TREE_DTS
        dts.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(repo / ki.BOARD / Path(ki.TREE_DTS).name, dts)
        os.chmod(dts, 0o644)
        for patch_file in ki.patches(repo):
            result = ki.run_patch(tree, patch_file)
            if result.returncode != 0:
                raise GenerationError(f"{patch_file.name} does not apply at fuzz 0 to base + DT: "
                                      + last_lines(result))
        composed = ki.compose_dt(repo)
        inspect(repo, tree, composed)
        now = ki.parts(repo, dt=composed)
    except (GenerationError, ki.IdentityError, OSError, subprocess.CalledProcessError) as exc:
        discard(tree)
        raise GenerationError(str(exc)) from exc
    # read-only first: the digest covers modes, and this is the state a build reads
    for dirpath, dirnames, filenames in os.walk(tree):
        for name in dirnames + filenames:
            path = Path(dirpath) / name
            if not path.is_symlink():
                os.chmod(path, path.lstat().st_mode & ~0o222)
    digest, entries = ki.tree_digest(tree)
    manifest = {"schema": SCHEMA, "role": "generation", "gen": gen, **now, "tree_commit": head,
                "commit_time": ki.commit_time(repo, head), "tree": str(tree),
                "tree_digest": digest, "entries": entries,
                "prepared": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")}
    manifest_path = tree / ki.TREE_MANIFEST
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.chmod(manifest_path, 0o444)
    os.chmod(tree, tree.stat().st_mode & ~0o222)
    return manifest


def check(repo: Path, gen: str, recipe: str) -> dict:
    """What the registry says about building `gen` from a tree of this recipe."""
    row = ki.row_for(repo, gen)
    if row is None:
        return {"gen": gen, "status": "unregistered", "clock": "commit"}
    if row["recipe"] != recipe:
        raise GenerationError(f"{gen} names recipe {row['recipe'][:16]} in the registry and this tree"
                              f" is {recipe[:16]}: the same label is the same recipe, so this tree is"
                              " a new generation")
    answer = {name: row[name] for name in ("gen", "status", "clock", "uts_version", "cpio_mtime", "tree_commit")}
    # the legacy clock's first pin: the string the Makefile's `date` must answer
    # (uname -v is `#<n> <SMP and PREEMPT flags> <date>`)
    answer["date"] = re.sub(r"^#[0-9]+ (?:(?:SMP|PREEMPT(?:_DYNAMIC|_RT)?) )*", "",
                            row["uts_version"]) if row["clock"] == "legacy" else ""
    return answer


def stamp(kbuild: Path, tree: Path) -> dict:
    """Claim a build directory for a generation tree, or recognise the claim."""
    manifest = load_manifest(tree)
    record = {"schema": "v5.kbuild.v1", **{name: manifest[name] for name in
               ("gen", *ki.PARTS, "recipe", "tree", "tree_commit", "commit_time")}}
    path = kbuild / ki.KBUILD_STAMP
    if path.is_file():
        held = json.loads(path.read_text(encoding="utf-8"))
        if any(held.get(name) != record[name] for name in ("gen", "recipe", "tree")):
            raise GenerationError(f"{kbuild} is stamped for {held.get('gen')} recipe"
                                  f" {str(held.get('recipe', ''))[:16]} tree {held.get('tree')}; this is"
                                  f" {record['gen']} {record['recipe'][:16]} {record['tree']}."
                                  " Another directory, or --fresh to replace it")
        return held
    path.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return record


def record_build(kbuild: Path, out: Path, requested: Path, clock: str, cpio_mtime: str) -> dict:
    """kernel-build.json: the identity of what a build directory produced."""
    path = kbuild / ki.KBUILD_STAMP
    if not path.is_file():
        raise GenerationError(f"{kbuild} is not stamped with {ki.KBUILD_STAMP}: kernel_build.sh claims"
                              " its directory before the first make")
    held = json.loads(path.read_text(encoding="utf-8"))

    def entry(path: Path) -> dict:
        return {"path": str(path), "bytes": path.stat().st_size, "sha256": ki.sha256_file(path)}

    for rel in (IMAGE, DTB):
        if ki.sha256_file(out / Path(rel).name) != ki.sha256_file(kbuild / rel):
            raise GenerationError(f"{out / Path(rel).name} is not the {Path(rel).name} this directory built")
    uts = re.search(r'UTS_VERSION "(.*)"', (kbuild / UTS_HEADER).read_text(encoding="utf-8"))
    banner = re.search(rb"Linux version [^\x00\n]*\(([a-z0-9_\-]+)@([A-Za-z0-9_\-\.]+)\)", (kbuild / "init/version-timestamp.o").read_bytes())
    record = {"schema": "v5.kernel-build.v1", "gen": held["gen"], "clock": clock,
              **{name: held[name] for name in (*ki.PARTS, "recipe")},
              "tree_commit": held["tree_commit"], "tree": held["tree"],
              "build_timestamp": held["commit_time"] if clock == "commit" else None,
              "uts_version": uts.group(1) if uts else None,
              "cpio_mtime": cpio_mtime or None,
              "build_user": banner.group(1).decode() if banner else None,
              "build_host": banner.group(2).decode() if banner else None,
              "image": entry(kbuild / IMAGE), "dtb": entry(kbuild / DTB),
              # the five parts are the recipe's; these are the two config files
              "config_files": {"requested": ki.sha256_file(requested),
                               "resolved": ki.sha256_file(kbuild / ".config")}}
    (out / "kernel-build.json").write_text(json.dumps(record, indent=2, sort_keys=True) + "\n",
                                           encoding="utf-8")
    return record


def save(repo: Path, rows: list[dict[str, str]]) -> None:
    ki.write_registry(repo, rows, REGISTRY_LEAD)


def image_facts(path: Path) -> dict:
    """What an Image says about itself: its version string and its initramfs mtime."""
    data = path.read_bytes()
    found = kernel_repro.stamps(data)
    versions = sorted({data[s:e].decode("ascii", "replace").strip() for s, e in found["uts"]})
    chains = kernel_repro.cpio_chains(data)
    mtimes = [entry["mtime"] for chain in chains for entry in chain if entry["mtime"]]
    return {"uts": versions, "mtime": mtimes[0] if mtimes else None, "sha256": ki.sha256_file(path)}


def declare(repo: Path, args: argparse.Namespace) -> dict:
    """The row of a generation built before this ADR, from the evidence on the command line."""
    gen = args.gen
    if ki.row_for(repo, gen) is not None:
        raise GenerationError(f"{gen} is already in the registry: a row is written once")
    if not ki.GEN.fullmatch(gen):
        raise GenerationError(f"{gen!r} is not a generation label (g<N>)")
    row = {"gen": gen, "status": "current" if args.current else "retired", "clock": args.clock}
    if args.unpinned:
        if not args.retired:
            raise GenerationError("--unpinned is for a retired generation whose recipe is not on record")
        row.update({name: UNKNOWN for name in (*ki.PARTS, "recipe")})
    else:
        row.update(ki.parts(repo))
    uts, mtime = args.uts_version, args.cpio_mtime
    if args.image:
        facts = image_facts(args.image)
        final = [text for text in facts["uts"] if re.match(r"#[0-9]+ ", text)]
        uts = uts or (final[-1] if final else "")
        mtime = mtime or (str(facts["mtime"]) if facts["mtime"] else "")
        row["image_sha256"] = facts["sha256"]
    if args.dtb:
        row["dtb_sha256"] = ki.sha256_file(args.dtb)
    row.update({"image_sha256": row.get("image_sha256", ""), "dtb_sha256": row.get("dtb_sha256", ""),
                "uts_version": uts or "", "cpio_mtime": mtime or "",
                "boot_img_sha256": ki.sha256_file(args.boot_img) if args.boot_img else "",
                # a generation whose recipe is not on record has no tree commit either
                "tree_commit": "" if args.unpinned else (args.tree_commit or ki.git(repo, "rev-parse", "HEAD")),
                "first_deployed": args.first_deployed or "", "notes": args.notes})
    rows = ki.registry(repo)
    if args.current:
        for item in rows:
            if item["status"] == "current":
                item["status"] = "retired"
    rows.append(row)
    rows.sort(key=lambda item: int(item["gen"][1:]))
    save(repo, rows)
    return row


def register(repo: Path, gen: str, build: Path) -> dict:
    record = json.loads(Path(build).read_text(encoding="utf-8"))
    if record.get("schema") != "v5.kernel-build.v1" or record.get("gen") != gen:
        raise GenerationError(f"{build} is not a kernel-build.json for {gen}")
    fresh = {"clock": record["clock"], **{name: record[name] for name in ki.PARTS},
             "image_sha256": record["image"]["sha256"], "dtb_sha256": record["dtb"]["sha256"],
             "uts_version": record["uts_version"] or "", "cpio_mtime": str(record.get("cpio_mtime") or ""),
             "tree_commit": record["tree_commit"]}
    old = ki.row_for(repo, gen)
    if old is None:
        row = {"gen": gen, "status": "staged", **fresh, "recipe": record["recipe"],
               "boot_img_sha256": "", "first_deployed": "", "notes": ""}
        rows = ki.registry(repo)
        rows.append(row)
        rows.sort(key=lambda item: int(item["gen"][1:]))
        save(repo, rows)
        return row
    if old["recipe"] != record["recipe"]:
        raise GenerationError(f"{gen} already names recipe {old['recipe'][:16]};"
                              f" {record['recipe'][:16]} is another generation")
    changed = [name for name in ki.IMMUTABLE if old[name] not in ("", UNKNOWN) and old[name] != fresh[name]]
    if changed:
        raise GenerationError(f"{gen}: {changed[0]} is written as {old[changed[0]][:16]}; a row is immutable")
    rows = ki.registry(repo)
    for item in rows:
        if item["gen"] == gen:
            item.update({name: value for name, value in fresh.items() if item.get(name) in ("", UNKNOWN)})
    save(repo, rows)
    return ki.row_for(repo, gen)


def signed(repo: Path, gen: str, boot_img: Path) -> dict:
    row = ki.row_for(repo, gen)
    if row is None:
        raise GenerationError(f"{gen} is not in the registry: register its build first")
    digest = ki.sha256_file(boot_img)
    if row["boot_img_sha256"] and row["boot_img_sha256"] != digest:
        raise GenerationError(f"{gen}'s signed boot image is on record as {row['boot_img_sha256'][:16]};"
                              f" {digest[:16]} is another signing of it")
    rows = ki.registry(repo)
    for item in rows:
        if item["gen"] == gen:
            item["boot_img_sha256"] = digest
    save(repo, rows)
    return ki.row_for(repo, gen)


def deployed(repo: Path, gen: str, on: str) -> dict:
    row = ki.row_for(repo, gen)
    if row is None:
        raise GenerationError(f"{gen} is not in the registry")
    if not row["boot_img_sha256"]:
        raise GenerationError(f"{gen} has no signed boot image on record:"
                              f" `signed --gen {gen} --boot-img` comes first")
    rows = ki.registry(repo)
    for item in rows:
        if item["status"] == "current":
            item["status"] = "retired"
        if item["gen"] == gen:
            item["status"] = "current"
            item["first_deployed"] = item["first_deployed"] or on
    save(repo, rows)
    return ki.row_for(repo, gen)


def listing(repo: Path, root: Path) -> None:
    state = room(repo, root)
    for gen, family in sorted(state["families"].items(), key=lambda item: number(item[0])):
        for item in family["members"]:
            stamp = read_stamp(Path(item["path"]) / (ki.TREE_MANIFEST if item["role"] == "kernel"
                                                     else ki.KBUILD_STAMP)) or {}
            print(f"{item['role']:6} {item['name']:12} {item['kind']:11} {str(stamp.get('recipe', ''))[:16]:16}"
                  f" {str(stamp.get('tree_commit', ''))[:7]:7} {gib(item['bytes']):>8} GiB"
                  f"  {state['verdict'][gen]}")
    for item in state["base"]:
        print(f"{item['role']:6} {item['name']:12} {'base':11} {'':16} {'':7} {gib(item['bytes']):>8} GiB  kept")
    for item in state["foreign"]:
        print(f"{item['role']:6} {item['name']:12} {'-':11} {'':16} {'':7} {gib(item['bytes']):>8} GiB"
              f"  foreign: {item['why']}")
    for row in ki.registry(repo):
        print(f"row    {row['gen']:6} {row['status']:10} {row['clock']:7} {row['recipe'][:16]}"
              f" {row['image_sha256'][:12]} {row['tree_commit'][:7]} {row['first_deployed']}")
    used = sum(family["bytes"] for family in state["families"].values()) + state["foreign_bytes"]
    print(f"room   {gib(used)} GiB in the kernel root: kept {gib(state['kept_bytes'])} GiB,"
          f" in use {gib(state['in_use_bytes'])} GiB, stale {gib(state['stale_bytes'])} GiB,"
          f" nobody's {gib(state['foreign_bytes'])} GiB; a generation at full size"
          f" {FAMILY_RESERVE_GB} GiB; budget {DEFAULT_BUDGET_GB} GiB (V5_KERNEL_BUDGET_GB);"
          f" current {state['current']}, in progress {state['working']}")


def make_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--repo", type=Path, default=ki.ROOT, help="the repository (default: the one this tool is in)")
    sub = ap.add_subparsers(dest="command", required=True)
    p = sub.add_parser("prepare", help="cut a generation tree from the repository")
    p.add_argument("--gen", required=True)
    p.add_argument("--root", type=Path, default=Path(DEFAULT_ROOT), help="where trees live")
    p.add_argument("--replace", action="store_true")
    p = sub.add_parser("verify", help="the entry check of every build")
    p.add_argument("--dir", type=Path, required=True)
    p.add_argument("--gen")
    p = sub.add_parser("check", help="the registry's word on (gen, recipe)")
    p.add_argument("--gen", required=True)
    p.add_argument("--recipe", required=True)
    sub.add_parser("toolchain", help="the compiler and the linker, against the lock")
    p = sub.add_parser("stamp", help="claim a build directory for a tree")
    p.add_argument("--kbuild", type=Path, required=True)
    p.add_argument("--tree", type=Path, required=True)
    p = sub.add_parser("record", help="write kernel-build.json from a stamped directory")
    p.add_argument("--kbuild", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--requested", type=Path, required=True)
    p.add_argument("--clock", choices=ki.CLOCK, required=True)
    p.add_argument("--cpio-mtime", default="")
    p = sub.add_parser("declare", help="the row of a generation built before this ADR")
    p.add_argument("--gen", required=True)
    p.add_argument("--current", action="store_true", help="what slot A holds")
    p.add_argument("--retired", action="store_true")
    p.add_argument("--clock", choices=ki.CLOCK, required=True)
    p.add_argument("--unpinned", action="store_true", help="the recipe is not on record (a retired row only)")
    p.add_argument("--uts-version", default="", help="what uname -v printed")
    p.add_argument("--cpio-mtime", default="")
    p.add_argument("--image", type=Path, help="the unpacked kernel Image")
    p.add_argument("--dtb", type=Path)
    p.add_argument("--boot-img", type=Path, help="the signed p25 image, as first signed")
    p.add_argument("--first-deployed", default="")
    p.add_argument("--tree-commit", default="")
    p.add_argument("--notes", default="")
    p = sub.add_parser("list", help="trees, build directories and registry rows")
    p.add_argument("--root", type=Path, default=Path(DEFAULT_ROOT), help="where trees and build directories live")
    p = sub.add_parser("prune", help="what the kernel root may hold: listed, or with --apply enforced")
    p.add_argument("--root", type=Path, default=Path(DEFAULT_ROOT), help="where trees and build directories live")
    p.add_argument("--apply", action="store_true", help="remove what is stale (the default only lists)")
    p.add_argument("--budget-gb", type=int, default=DEFAULT_BUDGET_GB, help="the kernel root's budget in GiB")
    for name in ("register", "signed", "deployed"):
        p = sub.add_parser(name)
        p.add_argument("--gen", required=True)
        if name == "register":
            p.add_argument("--build", type=Path, required=True)
        if name == "signed":
            p.add_argument("--boot-img", type=Path, required=True)
        if name == "deployed":
            p.add_argument("--on", default=dt.date.today().isoformat(), help="first deploy date")
    return ap


def main(argv: list[str] | None = None) -> int:
    args = make_parser().parse_args(argv)
    repo = args.repo.resolve()
    try:
        if args.command == "prepare":
            result = prepare(repo, args.gen, args.root.resolve(), args.replace)
        elif args.command == "verify":
            result = verify(repo, args.dir.resolve(), args.gen)
        elif args.command == "check":
            result = check(repo, args.gen, args.recipe)
        elif args.command == "toolchain":
            result = ki.toolchain(repo)
        elif args.command == "stamp":
            result = stamp(args.kbuild.resolve(), args.tree.resolve())
        elif args.command == "record":
            result = record_build(args.kbuild.resolve(), args.out.resolve(), args.requested, args.clock,
                                  args.cpio_mtime)
        elif args.command == "declare":
            if not (args.current or args.retired):
                raise GenerationError("declare --current or --retired: say what the generation is")
            result = declare(repo, args)
        elif args.command == "register":
            result = register(repo, args.gen, args.build)
        elif args.command == "signed":
            result = signed(repo, args.gen, args.boot_img)
        elif args.command == "deployed":
            result = deployed(repo, args.gen, args.on)
        elif args.command == "prune":
            result = prune(repo, args.root.resolve(), args.apply, budget_gb=args.budget_gb)
        else:
            listing(repo, args.root.resolve())
            return 0
        print(json.dumps(result, indent=2, sort_keys=True))
    except (GenerationError, ki.IdentityError) as exc:
        say(f"FAIL {exc}")
        return 1
    except (OSError, ValueError, KeyError, IndexError, TypeError, subprocess.CalledProcessError) as exc:
        say(f"FAIL {type(exc).__name__}: {exc}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
