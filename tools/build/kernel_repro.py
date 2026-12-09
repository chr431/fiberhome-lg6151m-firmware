#!/usr/bin/env python3
"""kernel_repro.py - does this kernel build reproduce that one? One command, one verdict.

    python3 tools/build/kernel_repro.py compare --a <Image> --b <Image>
    python3 tools/build/kernel_repro.py compare --build-a <kbuild dir> --build-b <kbuild dir>

"The tree rebuilds the box's kernel" used to mean "differs in two places I
can explain". This tool makes the explanation mechanical. It knows the three
stamps a build leaves in an arm64 Image and nowhere else (measured
2026-11-27 and 2026-11-28, three builds of one tree):

  * the GNU build-id note (20 bytes after the note named `GNU` of type 3),
    itself a hash of the rest;
  * the mtime field of every entry of the built-in initramfs cpio
    (`usr/gen_init_cpio` reads the clock);
  * the two `UTS_VERSION` strings, the temporary one and the final one.

Verdicts:

  reproduced: byte-identical
  reproduced: N build stamps differ     each printed with both values
  not reproduced: M bytes outside the stamp regions   exit 1
  incomparable                           exit 1: a stamp differs in length, so
                                         everything after it is displaced

The last case is a legacy-clock image against a commit-clock image (g19
against g20): the temporary string grows from `# SMP ` to `#1 SMP <time>`,
the link moves what follows it, and no byte comparison can sort relocation
from change. `--build-a/--build-b` compares the two build directories
instead, object by object. Every compiled object must be byte-identical
except the three that carry a stamp (`init/version.o`, the temporary string;
`init/version-timestamp.o`, the final one; `usr/initramfs_data.o`, the cpio),
and those must differ in their stamp alone: a carrier's strings may differ
only in a `UTS_VERSION`, the initramfs in its mtimes. Archives, link outputs
and `.cmd` files are derived from the objects and are not judged.

Host-only: reads files, writes nothing. Runs wherever Python does.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import sys
from pathlib import Path

NOTE = bytes.fromhex("040000001400000003000000") + b"GNU\x00"
NOTE_AT, NOTE_LEN = 16, 20
CPIO_MAGIC = b"070701"
CPIO_HEADER = 110
CPIO_MTIME_AT = 6 + 5 * 8          # ino mode uid gid nlink, then mtime
UTS = re.compile(rb"#[0-9]* SMP[ -~]*")
PRINTABLE = re.compile(rb"[ -~]{4,}")
# The objects a build stamp lives in, and the stamp each carries
CARRIERS = {"init/version.o": "uts", "init/version-timestamp.o": "uts",
            "usr/initramfs_data.o": "cpio", "usr/initramfs_data.cpio": "cpio",
            "usr/initramfs_inc_data": "cpio"}
# Derived from the objects (made by ar, the linker, or recording a command
# line) or an intermediate a later step consumes: neither is judged.
DERIVED_NAMES = {"vmlinux", "vmlinux.o", "System.map", ".tmp_System.map", ".version",
                 "Image", ".v5-kbuild.json", "include/generated/utsversion.h",
                 "init/utsversion-tmp.h", "Makefile"}
# dependency files, assembler output, test logs: they name absolute paths
INTERMEDIATE = (".cmd", ".a", ".d", ".tmp", ".s", ".log", ".dwo")


def derived(rel: str) -> bool:
    name = rel.rsplit("/", 1)[-1]
    # out/: the modules_install tree kernel_build.sh once wrote inside its
    # own build directory, before its --out was made absolute.
    # usr/gen_init_cpio: a host tool, and for a legacy row the wrapper of it.
    # .tmp_* and *vmlinux*: the link's own steps.
    return (rel in DERIVED_NAMES or name in DERIVED_NAMES or rel.startswith("out/")
            or rel.startswith("usr/gen_init_cpio") or name.endswith(INTERMEDIATE)
            or name.startswith((".tmp_", "vmlinux", ".vmlinux")))


def tree_of(directory: Path) -> Path | None:
    """The tree a build directory was made from: its stamp names it, and a
    directory older than the stamps still says it in the Makefile kbuild
    writes (`include <tree>/Makefile`)."""
    try:
        return Path(json.loads((directory / ".v5-kbuild.json").read_text(encoding="utf-8"))["tree"])
    except (OSError, ValueError, KeyError):
        pass
    try:
        found = re.search(r"^include (\S+)/Makefile$", (directory / "Makefile").read_text(encoding="utf-8"), re.M)
    except OSError:
        return None
    return Path(found.group(1)) if found else None


def build_roots(*directories: Path) -> list[bytes]:
    """The absolute paths a build writes into its files: its own and its tree's."""
    roots = []
    for directory in directories:
        for path in (directory.resolve(), tree_of(directory)):
            if path is not None:
                roots.append(os.fsencode(str(path)))
    return roots


def neutralized(data: bytes, roots: list[bytes], build_ids: bool = False) -> bytes:
    """The file with the builds' paths, and optionally every GNU build-id, blanked.

    Same length throughout, so what is left keeps its offsets. The host
    tools name their sources by absolute path (measured 2026-11-29: seven
    `scripts/` objects of two builds of one tree, two bytes apart each),
    and a vDSO carries its own build-id into `vdso-wrap.o`: a path and a
    build-id are not part of a kernel, wherever they sit.
    """
    out = bytearray(data)
    for root in roots:
        start = 0
        while (at := out.find(root, start)) >= 0:
            out[at:at + len(root)] = b"/" + b"X" * (len(root) - 1)
            start = at + len(root)
    if build_ids:
        start = 0
        while (at := out.find(NOTE, start)) >= 0:
            out[at + NOTE_AT:at + NOTE_AT + NOTE_LEN] = bytes(NOTE_LEN)
            start = at + NOTE_AT + NOTE_LEN
    return bytes(out)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def cpio_chains(data: bytes) -> list[list[dict]]:
    """Every newc archive in `data`: its entries, each with its mtime and where it is written.

    A chain counts only if it runs from a valid header through valid headers
    to `TRAILER!!!`: a lone `070701` in a string is not an archive.
    """
    chains = []
    covered = -1
    for hit in re.finditer(re.escape(CPIO_MAGIC), data):
        if hit.start() < covered:
            continue      # a header inside an archive already read
        entries, at, start = [], hit.start(), hit.start()
        while len(data) >= at + CPIO_HEADER:
            head = data[at:at + CPIO_HEADER]
            if not re.fullmatch(rb"070701[0-9A-Fa-f]{104}", head):
                break
            field = [int(head[6 + n * 8:14 + n * 8], 16) for n in range(13)]
            size, name_size = field[6], field[11]
            if not 0 < name_size < 4096 or size > (64 << 20) or len(entries) > 4096:
                break
            name = data[at + CPIO_HEADER:at + CPIO_HEADER + name_size - 1]
            entries.append({"name": name.decode("ascii", "replace"), "mtime": field[5],
                            "at": at + CPIO_MTIME_AT})
            if name == b"TRAILER!!!":
                break
            # gen_init_cpio.c's cpio_pad(): within the archive, the name and
            # then the data are each padded to a 4-byte boundary
            at = start + ((at - start + CPIO_HEADER + name_size + 3) & ~3)
            at = start + ((at - start + size + 3) & ~3)
        if len(entries) >= 2 and entries[-1]["name"] == "TRAILER!!!":
            chains.append(entries)
            covered = at + CPIO_HEADER
    return chains


def stamps(data: bytes) -> dict[str, list]:
    """Where the build stamps are in an Image, as (start, end) ranges."""
    found: dict[str, list] = {"build_id": [], "cpio_mtime": [], "uts": []}
    for hit in re.finditer(re.escape(NOTE), data):
        found["build_id"].append((hit.start() + NOTE_AT, hit.start() + NOTE_AT + NOTE_LEN))
    for chain in cpio_chains(data):
        for entry in chain:
            found["cpio_mtime"].append((entry["at"], entry["at"] + 8))
    for hit in UTS.finditer(data):
        found["uts"].append((hit.start(), hit.end()))
    for name in found:
        found[name].sort()
    return found


def ranges_outside(data_a: bytes, data_b: bytes, masked: list[tuple[int, int]]) -> list[tuple[int, int]]:
    """The ranges in which two equal-length buffers differ, with `masked` zeroed first."""
    a, b = bytearray(data_a), bytearray(data_b)
    for start, end in masked:
        a[start:end] = bytes(end - start)
        b[start:end] = bytes(end - start)
    out: list[tuple[int, int]] = []
    step = 1 << 16
    for base in range(0, len(a), step):
        top = min(base + step, len(a))
        if a[base:top] == b[base:top]:
            continue
        index = base
        while index < top:
            if a[index] != b[index]:
                first = index
                while index < top and a[index] != b[index]:
                    index += 1
                if out and first - out[-1][1] <= 8:
                    out[-1] = (out[-1][0], index)
                else:
                    out.append((first, index))
            else:
                index += 1
    return out


def zeroed(data: bytes, ranges: list[tuple[int, int]]) -> bytes:
    out = bytearray(data)
    for start, end in ranges:
        out[start:end] = bytes(end - start)
    return bytes(out)


def compare_images(path_a: Path, path_b: Path) -> tuple[int, list[str]]:
    a, b = path_a.read_bytes(), path_b.read_bytes()
    lines = [f"a {path_a}  {len(a)} B  {sha256(a)[:16]}", f"b {path_b}  {len(b)} B  {sha256(b)[:16]}"]
    if a == b:
        return 0, lines + ["verdict reproduced: byte-identical"]
    left, right = stamps(a), stamps(b)
    lengths = ([end - start for start, end in left["uts"]], [end - start for start, end in right["uts"]])
    if lengths[0] != lengths[1]:
        return 1, lines + [
            "verdict incomparable: a build stamp differs in length, so everything after it is displaced",
            "  a: " + " | ".join(a[s:e].decode("ascii", "replace").strip() for s, e in left["uts"]),
            "  b: " + " | ".join(b[s:e].decode("ascii", "replace").strip() for s, e in right["uts"]),
            "  (a legacy-clock image against a commit-clock one: compare --build-a <dir> --build-b <dir>)"]
    if len(a) != len(b):
        return 1, lines + [f"verdict not reproduced: the sizes differ ({len(a)} B and {len(b)} B)"]
    for kind in ("build_id", "cpio_mtime", "uts"):
        if [r[0] for r in left[kind]] != [r[0] for r in right[kind]]:
            return 1, lines + [f"verdict not reproduced: the {kind} stamps sit at different offsets"
                               " - the layouts differ"]
    masked = [r for kind in ("build_id", "cpio_mtime", "uts") for r in left[kind]]
    outside = ranges_outside(a, b, masked)
    count = sum(end - start for start, end in outside)
    if outside:
        where = ", ".join(f"{start:#x}" for start, _ in outside[:8]) + (" ..." if len(outside) > 8 else "")
        return 1, lines + [f"verdict not reproduced: {count} bytes outside the stamp regions differ"
                           f" ({len(outside)} range(s) at {where})"]
    changed = 0
    for kind in ("build_id", "cpio_mtime", "uts"):
        for (start, end) in left[kind]:
            if a[start:end] != b[start:end]:
                changed += 1
                lines.append(f"  stamp {kind}: a {a[start:end].decode('ascii', 'replace').strip()!r}"
                             f"  b {b[start:end].decode('ascii', 'replace').strip()!r}")
    return 0, lines + [f"verdict reproduced: {changed} build stamp(s) differ, nothing else"]


def strings(data: bytes) -> set[bytes]:
    return {run.group(0) for run in PRINTABLE.finditer(data)}


def sections_digest(data: bytes) -> str | None:
    """sha256 over an ELF's sections but its debug information and its build-id note.

    Why those two are left out (measured 2026-11-29): the debug information
    names the build directory (`DW_AT_comp_dir`), and the GNU build-id is the
    linker's hash over the whole vmlinux, debug information included. The
    same tree built in `/root/v5/kbuild/g19` and in `/root/v5-kbuild-g19`
    gave two vmlinux files that differ in 40 bytes, the two build-id notes,
    and nothing else once the debug sections are gone. A path is not part of
    a kernel. None for anything that is not a little-endian ELF64 file.
    """
    if data[:6] != b"\x7fELF\x02\x01":
        return None
    shoff = struct.unpack_from("<Q", data, 0x28)[0]
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    if not shoff or not shnum or shnum == 0xFFFF:
        return None
    headers = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + n * shentsize) for n in range(shnum)]
    names_at, names_size = headers[shstrndx][4], headers[shstrndx][5]
    names = data[names_at:names_at + names_size]
    h = hashlib.sha256()
    for name, kind, flags, _addr, offset, size, *_rest in headers:
        label = names[name:names.index(b"\0", name)].decode("ascii", "replace")
        if ".debug" in label or label.startswith((".line", ".gnu.debug")) or label == ".note.gnu.build-id":
            continue
        h.update(f"{label}\0{kind}\0{flags}\0".encode())
        if kind != 8:                       # SHT_NOBITS occupies no bytes
            h.update(data[offset:offset + size])
        h.update(b"\0")
    return h.hexdigest()


def carrier_difference(rel: str, a: bytes, b: bytes, roots: list[bytes] = ()) -> str:
    """Why two versions of a stamp-carrying object differ; "" when it is the stamp alone."""
    if CARRIERS[rel] == "uts":
        # the debug information of these two names every include directory
        left = strings(neutralized(a, roots))
        right = strings(neutralized(b, roots))
        moved = (left - right) | (right - left)
        if all(b" SMP" in text for text in moved):
            return ""
        return "strings other than the version differ"
    chains = cpio_chains(a)
    if len(chains) == len(cpio_chains(b)) and chains:
        masks = [(entry["at"], entry["at"] + 8) for chain in chains for entry in chain]
        if zeroed(a, masks) == zeroed(b, masks):
            return ""
    return "differs outside the initramfs mtimes"


def listing(directory: Path) -> dict[str, Path]:
    return {path.relative_to(directory).as_posix(): path
            for dirpath, _dirnames, filenames in os.walk(directory)
            for name in filenames if not derived(Path(dirpath, name).relative_to(directory).as_posix())
            for path in [Path(dirpath, name)]}


def compare_builds(dir_a: Path, dir_b: Path) -> tuple[int, list[str]]:
    left, right = listing(dir_a), listing(dir_b)
    lines = [f"a {dir_a}  {len(left)} object(s)", f"b {dir_b}  {len(right)} object(s)"]
    roots = build_roots(dir_a, dir_b)
    other = sorted(set(left) ^ set(right))
    stamps, unexplained, debug_only, placed, embedded = [], [], [], [], []
    for rel in sorted(set(left) & set(right)):
        a, b = left[rel].read_bytes(), right[rel].read_bytes()
        if a == b:
            continue
        digest_a, digest_b = sections_digest(a), sections_digest(b)
        if digest_a is not None and digest_a == digest_b:
            debug_only.append(rel)      # another build directory, the same kernel
            continue
        if digest_a is not None:
            blank = lambda ids: (sections_digest(neutralized(a, roots, ids)),   # noqa: E731
                                 sections_digest(neutralized(b, roots, ids)))
            if blank(True)[0] == blank(True)[1]:
                (embedded if blank(False)[0] != blank(False)[1] else placed).append(rel)
                continue
        if rel not in CARRIERS:
            other.append(rel)
            continue
        why = carrier_difference(rel, a, b, roots)
        (unexplained if why else stamps).append(rel if not why else f"{rel} ({why})")
    for group, words in ((debug_only, "in their debug information or build-id alone"
                                       " (another build directory)"),
                         (placed, "in a path alone (a host tool naming its sources)"),
                         (embedded, "in an embedded build-id alone")):
        if group:
            lines.append(f"  {len(group)} object(s) differ {words}: " + ", ".join(group[:4])
                         + (" ..." if len(group) > 4 else ""))
    if other:
        return 1, lines + [f"verdict not reproduced: {len(other)} object(s) outside the stamp carriers"
                           " differ or are missing: " + ", ".join(other[:8])
                           + (" ..." if len(other) > 8 else "")]
    if unexplained:
        return 1, lines + [f"verdict not reproduced: a stamp carrier differs beyond its stamp: "
                           + ", ".join(unexplained)]
    for rel in stamps:
        a, b = left[rel].read_bytes(), right[rel].read_bytes()
        lines.append(f"  stamp {rel}: " + " | ".join(
            sorted({text.decode("ascii", "replace").strip()[:72]
                    for text in (strings(neutralized(a, roots)) ^ strings(neutralized(b, roots)))})))
    return 0, lines + [f"verdict reproduced: {len(stamps)} stamp carrier(s) differ,"
                       f" {len(set(left) & set(right)) - len(stamps)} object(s) the same but for their"
                       f" build stamps"]


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)
    p = sub.add_parser("compare", help="two Images, or two build directories")
    p.add_argument("--a", type=Path, help="an arm64 Image")
    p.add_argument("--b", type=Path, help="the Image it is compared with")
    p.add_argument("--build-a", type=Path, help="a kernel build directory")
    p.add_argument("--build-b", type=Path, help="the build directory it is compared with")
    args = ap.parse_args(argv)
    images, builds = args.a and args.b, args.build_a and args.build_b
    if bool(images) == bool(builds):
        ap.error("give --a and --b (Images) or --build-a and --build-b (build directories)")
    if images:
        code, lines = compare_images(args.a, args.b)
    else:
        code, lines = compare_builds(args.build_a, args.build_b)
    print("\n".join("kernel_repro: " + line for line in lines))
    return code


if __name__ == "__main__":
    raise SystemExit(main())
