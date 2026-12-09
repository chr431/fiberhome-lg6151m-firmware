#!/usr/bin/env python3
"""kernel_modules.py - a module ships only from the build that made the Image (ADR-0046 T8).

    python3 tools/build/kernel_modules.py check-build --gen g<N> --kbuild <dir>
    python3 tools/build/kernel_modules.py ship --gen g<N> --module <name.ko> --out <overlay root>

Until this tool a module was tied to a kernel by a string every build of
the tree shared: `pmic_overlay.py` checked that a `.ko` said
`vermagic=6.18.44-v5`, which is true of any build of any tree of this
kernel. Three things are required now, and each missing one is a refusal
that stages nothing:

  * the build directory is stamped (kernel_build.sh wrote
    `.v5-kbuild.json` when it claimed it): an unstamped directory was made
    by hand, or by an older tool, and nothing knows what it built;
  * the stamp's recipe is the registry row's recipe for `--gen`;
  * the Image in that directory hashes to the row's `image_sha256`.

vermagic stays as the on-box guard (the box refuses a foreign module) and is
still checked here; it is no longer the proof.

Host-only: no device write, no network. `--repo` is a parameter because a
host test builds its own.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kernel_identity as ki  # noqa: E402  (the registry and the digests: one owner)

IMAGE = "arch/arm64/boot/Image"
RELEASE = "include/config/kernel.release"


class ModulesError(RuntimeError):
    """The build directory is not this generation's: nothing is shipped."""


def check_build(repo: Path, gen: str, kbuild: Path) -> dict:
    """The three requirements; returns the stamp on success."""
    kbuild = Path(kbuild)
    stamp = kbuild / ki.KBUILD_STAMP
    if not stamp.is_file():
        raise ModulesError(f"{kbuild} is not stamped with {ki.KBUILD_STAMP}: only a directory"
                           " kernel_build.sh claimed may ship a module")
    held = json.loads(stamp.read_text(encoding="utf-8"))
    row = ki.row_for(repo, gen)
    if row is None:
        raise ModulesError(f"{gen} is not in {ki.REGISTRY}: register its build first")
    if held.get("gen") != gen or held.get("recipe") != row["recipe"]:
        raise ModulesError(f"{kbuild} is stamped for {held.get('gen')} recipe"
                           f" {str(held.get('recipe'))[:16]} and {gen} is {row['recipe'][:16]}")
    image = kbuild / IMAGE
    if not image.is_file():
        raise ModulesError(f"{image} is missing: the directory built no kernel")
    digest = ki.sha256_file(image)
    if digest != row["image_sha256"]:
        raise ModulesError(f"{image} is {digest[:16]} and the registry's {gen} is"
                           f" {row['image_sha256'][:16]}: not the kernel of this generation")
    return held


def ship(repo: Path, gen: str, module: str, kbuild: Path, out: Path) -> dict:
    held = check_build(repo, gen, kbuild)
    release = (kbuild / RELEASE).read_text(encoding="utf-8").strip()
    found = sorted(kbuild.rglob(module))
    if len(found) != 1:
        raise ModulesError(f"{len(found)} file(s) named {module} under {kbuild}, exactly one expected")
    data = found[0].read_bytes()
    if b"vermagic=" + release.encode() + b" " not in data:
        raise ModulesError(f"{module} was not built for kernel {release}")
    rel = found[0].relative_to(kbuild).as_posix()
    destination = out / "lib" / "modules" / release / "kernel" / rel
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(found[0], destination)
    destination.chmod(0o644)
    manifest = {"format": "v5.modules.v1", "gen": gen, "recipe": held["recipe"],
                "kernel_release": release,
                "modules": [{"path": destination.relative_to(out).as_posix(),
                             "bytes": destination.stat().st_size,
                             "sha256": hashlib.sha256(destination.read_bytes()).hexdigest()}]}
    (out / f"v5-modules-{Path(module).stem}.json").write_text(
        json.dumps(manifest, indent=1, sort_keys=True) + "\n", encoding="utf-8")
    return manifest


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--repo", type=Path, default=ki.ROOT, help="the repository (default: the one this tool is in)")
    sub = ap.add_subparsers(dest="command", required=True)
    for name in ("check-build", "ship"):
        p = sub.add_parser(name)
        p.add_argument("--gen", required=True)
        p.add_argument("--kbuild", type=Path, required=True, help="the kernel's O= build directory")
        if name == "ship":
            p.add_argument("--module", required=True, help="a module file name, e.g. spmi.ko")
            p.add_argument("--out", type=Path, required=True, help="the overlay root to write under")
    args = ap.parse_args(argv)
    try:
        if args.command == "check-build":
            result = check_build(args.repo.resolve(), args.gen, args.kbuild.resolve())
            result = {name: result[name] for name in ("gen", "recipe", "tree_commit")}
        else:
            result = ship(args.repo.resolve(), args.gen, args.module, args.kbuild.resolve(), args.out.resolve())
        print(json.dumps(result, indent=2, sort_keys=True))
    except (ModulesError, ki.IdentityError) as exc:
        print(f"kernel_modules: FAIL {exc}", file=sys.stderr)
        return 1
    except (OSError, ValueError, KeyError, TypeError) as exc:
        print(f"kernel_modules: FAIL {type(exc).__name__}: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
