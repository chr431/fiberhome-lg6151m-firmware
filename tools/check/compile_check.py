#!/usr/bin/env python3
"""Compile every C source under src/ on the host toolchain (audit W1).

`make check` judged 12 Python artefacts against each other while 14 of the
79 C files - including v5super_core.c and v5state_core.c - were compiled
nowhere: a PR with a syntax error merged green until the next image build.
This gate compiles every src/**/*.c to an object with the host cc, so the
lowest rung of "anything a host can prove" finally includes compiling.

What this gate is NOT: the image build. tools/build/build_services.sh keeps
its own -Werror aarch64-musl build; this is the host-side floor (compile
must succeed; warnings are counted and shown, not fatal, because host gcc
and the pinned cross gcc do not warn identically).

Compiler resolution: $CC, then cc/gcc/clang on PATH; on a Windows host with
none of those, WSL's gcc (LG_WSL_DISTRO, default Ubuntu-24.04) with the
tree copied to /tmp first - the 9p mount makes 79 in-place compiles take
minutes, the copy makes them seconds. No compiler anywhere is a failure
with the remedy in the message, not a green skip.

Headers outside src/ are found where the venue has them: the OpenSSL
sysroot's, and Lua 5.4's for the plugin host (the one place that is asked
is _common.lua_headers). A venue without them is red with the remedy too.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

# These checkers run as scripts, are imported by host tests, and are loaded
# by path from rootfs_release.py; the shim keeps from _common working in
# all three.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT, lua_headers

# Sources that are not userspace translation units. Every entry carries its
# reason here, in the gate's output, and nowhere else silently.
KERNEL_MODULE_SOURCES = {
    "src/lg6151m-pmic/mt6361-peek.c": (
        "out-of-tree kernel module (linux/module.h, insmod/rmmod per its "
        "header comment); built against the kernel tree, see "
        "docs/reference/mt6361-regulator.md"
    ),
    "src/lg6151m-pmic/mt6685-peek.c": (
        "out-of-tree kernel module (linux/module.h, insmod/rmmod per its "
        "header comment); built against the same kernel tree, see "
        "docs/hardware/mt6990-errata.md"
    ),
    "src/lg6151m-pmic/mt6361-keys-peek.c": (
        "out-of-tree kernel module (linux/module.h, insmod/rmmod per its "
        "header comment); built against the same kernel tree, see "
        "docs/hardware/mt6990-errata.md"
    ),
    "src/lg6151m-pmic/mt6361-pwrkey.c": (
        "out-of-tree kernel module (linux/module.h, insmod/rmmod per its "
        "header comment); built against the same kernel tree, see "
        "docs/hardware/mt6990-errata.md"
    ),
}

FLAGS = ["-std=c11", "-Wall", "-Wextra"]


def discover(root: Path) -> list[str]:
    """Every .c under <root>/src, repo-relative, forward slashes, sorted."""
    src = root / "src"
    if not src.is_dir():
        return []
    return sorted(p.relative_to(root).as_posix() for p in src.rglob("*.c"))


def include_dirs(root: Path, pkg_config: list[str] | None = None) -> list[str]:
    """Every directory under src/ that holds a .c or .h (cross-component
    #include "x.h" relies on them; build_services.sh spells the same set),
    repo-relative, plus the headers outside src/ when the venue has them (the
    OpenSSL sysroot's, Lua 5.4's for the plugin host): those are absolute."""
    src = root / "src"
    dirs = {p.parent for pattern in ("*.c", "*.h") for p in src.rglob(pattern)}
    out = [d.relative_to(root).as_posix() for d in dirs]
    sysroot = root / "_local" / "build" / "p1" / "sysroot"
    if (sysroot / "include" / "openssl" / "ssl.h").is_file():
        out.append((sysroot / "include").resolve().as_posix())
    out.extend(lua_headers(root, pkg_config) or [])
    return sorted(out)


def resolve_compiler(env=None) -> tuple[list[str], str] | None:
    """(argv-prefix, human description) or None. $CC wins, then the PATH
    candidates; a Windows host falls back to WSL's gcc."""
    env = os.environ if env is None else env
    cc = env.get("CC", "").strip()
    if cc:
        if shutil.which(cc) or env.get("LG_CC_ASSUME_PRESENT") == "1":
            return [cc], f"$CC={cc}"
        return None  # an explicit CC that does not exist is an error, not a hint
    if os.name == "nt":
        # Windows first, before the PATH: an MSYS `cc` targets Windows and
        # cannot parse this tree's Linux headers. WSL's gcc can.
        distro = env.get("LG_WSL_DISTRO", "Ubuntu-24.04")
        try:
            probe = subprocess.run(
                ["wsl.exe", "-d", distro, "--", "gcc", "--version"],
                capture_output=True, timeout=60)
        except (OSError, subprocess.SubprocessError):
            return None
        if probe.returncode == 0:
            return (["wsl.exe", "-d", distro, "--"], f"WSL {distro} gcc")
        return None
    for name in ("cc", "gcc", "clang"):
        if shutil.which(name):
            return [name], name
    return None


def _wsl_path(path: Path) -> str:
    """D:\\a\\\\b -> /mnt/d/a/b (the same translation deploy.py signs through)."""
    text = path.resolve().as_posix()
    drive = path.resolve().drive
    if len(drive) == 2 and drive[1] == ":":
        return "/mnt/" + drive[0].lower() + text[2:]
    return text


def _runner_script(files: list[str], incs: list[str], cc_cmd: str) -> str:
    """One bash script compiling every file in parallel, emitting deterministic
    machine-parsable lines: 'F <rel>' before each, 'R <rc> <warnings>' after,
    stderr as '  | ...' under a failure. One interpreter boot for the whole set.
    The compiler command and include flags are baked in: a script run through
    wsl.exe cannot read the Windows environment (WSLENV is not ours to require)."""
    inc_flags = " ".join(f"-I{i}" for i in incs)
    # shellcheck disable=SC2086  (FLAGS/incs are word-split on purpose)
    compile_cmd = f'{cc_cmd} {" ".join(FLAGS)} {inc_flags}'
    lines = [
        "set -u",
        'D="$(mktemp -d /tmp/v5cc-XXXXXX)"',
        'pids=""',
        'cleanup() { for pid in $pids; do kill "$pid" 2>/dev/null || true; done; rm -rf "$D"; }',
        "trap cleanup EXIT",
        "trap 'trap - EXIT; cleanup; exit 130' INT",
        "trap 'trap - EXIT; cleanup; exit 143' TERM",
        'JOBS="$(nproc 2>/dev/null || echo 4)"',
        'case "$JOBS" in ""|*[!0-9]*) JOBS=4 ;; esac',
        '[ "$JOBS" -gt 8 ] && JOBS=8',
        '[ "$JOBS" -lt 1 ] && JOBS=1',
        'compile_one() {',
        '  local idx="$1" rel="$2" out rc w',
        f'  out=$({{ {compile_cmd} -c -o "$D/$idx.o" "$rel"; }} 2>&1); rc=$?',
        "  w=$(printf '%s\\n' \"$out\" | grep -c 'warning:' || true)",
        '  {',
        '    echo "F $rel"',
        '    echo "R $rc $w"',
        '    if [ "$rc" -ne 0 ]; then printf \'%s\\n\' "$out" | sed \'s/^/  | /\'; fi',
        '  } > "$D/$idx.res"',
        '}',
        'running=0',
    ]
    for idx, rel in enumerate(files):
        lines += [
            f'compile_one {idx} "{rel}" &',
            'pids="$pids $!"',
            'running=$((running + 1))',
            'if [ "$running" -ge "$JOBS" ]; then if wait -n 2>/dev/null; then running=$((running - 1)); else wait; running=0; fi; fi',
        ]
    lines += [
        'for pid in $pids; do wait "$pid" || true; done',
    ]
    for idx in range(len(files)):
        lines.append(f'cat "$D/{idx}.res"')
    return "\n".join(lines) + "\n"


def emit(text: str) -> None:
    """Print a line the console can encode, whatever code page it uses.

    The runner decodes compiler output with errors="replace", and a replaced
    byte is U+FFFD - which a Windows console on a legacy code page (cp936,
    cp1252) cannot encode. On 2026-11-22 that killed the gate *while it was
    reporting a compile failure*: UnicodeEncodeError at the print, on the one
    path that must never lose its message.
    """
    enc = getattr(sys.stdout, "encoding", None) or "utf-8"
    try:
        text.encode(enc)
    except (UnicodeEncodeError, LookupError):
        text = text.encode(enc, "replace").decode(enc, "replace")
    print(text)


def run_gate(root: Path, compiler: tuple[list[str], str] | None,
             env: dict | None = None, pkg_config: list[str] | None = None) -> tuple[int, str]:
    files = discover(root)
    exempt = {rel: KERNEL_MODULE_SOURCES[rel] for rel in files
              if rel in KERNEL_MODULE_SOURCES}
    # The exemption table is written for this repository; a venue root in a
    # host test owes it nothing.
    stale = (set(KERNEL_MODULE_SOURCES) - set(exempt)
             if root.resolve() == ROOT.resolve() else set())
    compile_set = [f for f in files if f not in exempt]
    if not files:
        return 1, "compile: FAIL (no C sources under src/)"
    if stale:
        return 1, ("compile: FAIL (exempt entries match no source: "
                   + ", ".join(sorted(stale)) + ")")
    if compiler is None:
        return 1, ("compile: FAIL - no C compiler found. Set $CC, install "
                   "gcc/clang, or (Windows) provide WSL gcc via "
                   "LG_WSL_DISTRO. A missing compiler is a red gate, not a "
                   "skip (audit W1/W2).")
    argv, desc = compiler
    wsl = argv[0] == "wsl.exe"
    incs = include_dirs(root, pkg_config)
    # Every compile reads the headers outside src/: the OpenSSL sysroot's, and
    # the plugin host's Lua. Where one sits on a slow mount - a 9p tree, or a
    # venue's link into one - every include lookup there is a round trip, for
    # every file: the 86 compiles read the same 142 headers 86 times over it
    # and the gate cost 33 s (2026-11-28), and one Lua directory on the same
    # mount added a round trip to every include again (2026-12-05). One copy
    # of each beside the venue.
    sysroot = (root / "_local" / "build" / "p1" / "sysroot" / "include").resolve().as_posix()
    lua_dirs = [d for d in (lua_headers(root, pkg_config) or []) if d in incs]
    copies = [(sysroot, "sysroot-include")] if sysroot in incs else []
    copies += [(d, "lua-include-%d" % n) for n, d in enumerate(lua_dirs)]
    staged = tempfile.TemporaryDirectory(prefix="v5cc-headers-")
    if wsl:
        # Header lookups go to the /tmp copy, never the 9p mount: the tree's
        # own include dirs under /tmp/v5cc-src, the others beside them.
        place = "/tmp/v5cc-src/"
    else:
        for source, name in copies:
            shutil.copytree(source, Path(staged.name) / name)
        place = str(Path(staged.name)) + "/"

    def beside(i: str) -> str:
        """An include dir's name inside the runner's script."""
        for source, name in copies:
            if i == source:
                return place + name
        if wsl and not Path(i).is_absolute():
            return "/tmp/v5cc-src/" + i
        return i

    incs = [beside(i) for i in incs]
    if wsl:
        cc_cmd = "gcc"
    else:
        cc_cmd = argv[-1]
    script_text = _runner_script(compile_set, incs, cc_cmd)
    with tempfile.NamedTemporaryFile("w", suffix=".sh", newline="\n",
                                     delete=False, encoding="utf-8") as fh:
        fh.write(script_text)
        script = fh.name
    try:
        if wsl:
            distro = argv[2]
            copy = subprocess.run(
                argv + ["bash", "-c",
                        'mkdir -p /tmp/v5cc-src && rm -rf /tmp/v5cc-src/src && '
                        f'cp -r "{_wsl_path(root / "src")}" /tmp/v5cc-src/src'
                        + "".join(f' && rm -rf /tmp/v5cc-src/{name} && '
                                  f'cp -r "{_wsl_path(Path(source))}" /tmp/v5cc-src/{name}'
                                  for source, name in copies)],
                capture_output=True, text=True, timeout=120,
                encoding="utf-8", errors="replace")
            if copy.returncode != 0:
                return 1, ("compile: FAIL - WSL copy of src/ failed: "
                           + copy.stderr.strip()[:200])
            # --cd: the script's relative source paths resolve inside the
            # /tmp copy, one interpreter boot, no 9p reads per file.
            cmd = ["wsl.exe", "-d", distro, "--cd", "/tmp/v5cc-src", "--",
                   "bash", _wsl_path(Path(script))]
            cwd = None
        else:
            cmd = ["bash", script]
            cwd = str(root)
        try:
            # The compiler speaks UTF-8; decoding it with the console's code
            # page (cp936 here) turned gcc's own quotes into U+FFFD before the
            # gate could show them (2026-11-22).
            proc = subprocess.run(cmd, capture_output=True, text=True,
                                  timeout=900, cwd=cwd,
                                  encoding="utf-8", errors="replace")
        except subprocess.TimeoutExpired:
            return 1, "compile: FAIL - compiler pass exceeded 900 s"
    finally:
        try:
            os.unlink(script)
        except OSError:
            pass
        staged.cleanup()

    results: dict[str, tuple[int, int]] = {}
    blobs: dict[str, list[str]] = {}
    current = None
    for line in (proc.stdout or "").splitlines():
        if line.startswith("F "):
            current = line[2:]
        elif line.startswith("R ") and current:
            parts = line[2:].split()
            if len(parts) == 2:
                try:
                    results[current] = (int(parts[0]), int(parts[1]))
                except ValueError:
                    pass
        elif line.startswith("  | ") and current:
            blobs.setdefault(current, []).append(line[4:])
    missing = [f for f in compile_set if f not in results]
    failures = {f: blobs.get(f, []) for f, (rc, _w) in results.items() if rc != 0}
    warnings = sum(w for _rc, w in results.values())

    for rel, blob in failures.items():
        emit(f"compile: FAIL {rel}")
        for line in blob[:8]:
            emit(f"    {line}")
        if any("openssl/" in row for row in blob):
            emit("    hint: v5webd needs OpenSSL headers - "
                  "tools/build/openssl_build.sh sysroot, or libssl-dev in CI")
        if any("lua.h" in row for row in blob):
            emit("    hint: the plugin host needs Lua 5.4 headers (ADR-0054) - "
                  "sh tools/build/lua_build.sh host, or liblua5.4-dev in CI")
    for note in missing:
        emit(f"compile: FAIL {note} (no result line from the runner)")
    if failures or missing:
        return 1, (f"compile: FAIL ({len(failures) + len(missing)} of "
                   f"{len(compile_set)} files, cc={desc})")
    for rel, reason in exempt.items():
        emit(f"compile: exempt {rel} - {reason}")
    return 0, (f"compile: OK ({len(compile_set)} files, "
               f"{len(exempt)} exempt, warnings={warnings}, cc={desc})")


def main(argv=None) -> int:
    import argparse
    ap = argparse.ArgumentParser(
        description="Compile every src/**/*.c on the host toolchain (gate)")
    ap.parse_args(argv)
    rc, summary = run_gate(ROOT, resolve_compiler())
    emit(summary)
    return rc


if __name__ == "__main__":
    sys.exit(main())
