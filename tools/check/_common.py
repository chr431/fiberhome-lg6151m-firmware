"""Shared helpers for V5 repository checks.

One definition each of the facts every checker used to re-derive: where the
repository is, which files git tracks, which suffixes are binary, and how a
tab-separated table is read (2026-11-21 audit, W7).
"""
from __future__ import annotations

import datetime as _dt
import os
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DOCS = ROOT / "docs"

# Suffixes the hygiene and registry checks refuse to treat as text.
BIN_EXT = {".img", ".squashfs", ".ko", ".so", ".bin", ".zip", ".tar", ".gz", ".xz", ".log"}

FM_RE = re.compile(r"^---\r?\n.*?\r?\n---\r?\n", re.S)
TITLE_RE = re.compile(r"^#\s+(.+)$", re.M)


def _ls_files(root: Path) -> tuple[list[str] | None, str]:
    """git's tracked set and, when it cannot answer, the reason it gave."""
    try:
        out = subprocess.check_output(
            ["git", "-C", str(root), "ls-files", "-z"], stderr=subprocess.PIPE
        )
    except FileNotFoundError:
        return None, "git is not installed"
    except subprocess.CalledProcessError as exc:
        detail = exc.stderr.decode("utf-8", "replace").strip().splitlines()
        return None, detail[-1] if detail else "git ls-files exited %d" % exc.returncode
    except OSError as exc:
        return None, str(exc)
    return [name.decode("utf-8", "replace") for name in out.split(b"\0") if name], ""


class TrackedSetRefused(RuntimeError):
    """Git cannot name the files, so a gate that judges them has nothing to say.

    A gate must not report a pass over an empty set: zero files scanned is the
    absence of a judgement, not a clean one (the shape toollint took in #10).
    """


def tracked_files(root: Path = ROOT) -> list[str]:
    """Repository-relative paths git tracks, in git's order; [] when git cannot tell."""
    files, _why = _ls_files(root)
    return files or []


def tracked_files_or_refuse(root: Path = ROOT) -> list[str]:
    """The tracked set, or TrackedSetRefused when there is none to judge.

    Two different absences, two messages: a tree git cannot read (no git, not a
    repository, a failing `git ls-files`) and a repository that tracks nothing.
    Both are refused - a gate that scans tracked files has nothing to judge in
    either - but the message names which one happened. Callers that tolerate
    "no git" keep tracked_files(); the gates use this.
    """
    files, why = _ls_files(root)
    if files is None:
        raise TrackedSetRefused("git cannot list the tracked files under %s: %s"
                                % (root, why))
    if not files:
        raise TrackedSetRefused("git lists no tracked files under %s: "
                                "a gate that scans tracked files has nothing to judge"
                                % root)
    return files


def read_tsv_rows(path: Path, header: tuple[str, ...] | None = None) -> list[list[str]]:
    """Tab-separated data rows, with blank and '#' lines skipped.

    With `header`, the first data row must equal it and is consumed; a file
    that does not have it is an error, not a table with no rows.
    """
    rows: list[list[str]] = []
    seen_header = header is None
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        cells = [cell.strip() for cell in line.split("\t")]
        if not seen_header:
            if tuple(cells) != tuple(header):
                raise ValueError(
                    f"{rel(path)}:{number}: header must be {'/'.join(header)}, "
                    f"got {'/'.join(cells)}"
                )
            seen_header = True
            continue
        rows.append(cells)
    if not seen_header:
        raise ValueError(f"{rel(path)}: no header row")
    return rows


def rel(path: Path) -> str:
    return path.relative_to(ROOT).as_posix()


def has_front_matter(text: str) -> bool:
    return bool(FM_RE.match(text)) or text.startswith("---\n") or text.startswith("---\r\n")


def title_of(text: str, fallback: str) -> str:
    m = TITLE_RE.search(text)
    return m.group(1).strip() if m else fallback


def docs_markdown(include_templates: bool = False) -> list[Path]:
    out = []
    for path in sorted(DOCS.rglob("*.md")):
        if not include_templates and "templates" in path.parts:
            continue
        out.append(path)
    return out


def parse_date(value: str) -> _dt.date | None:
    try:
        return _dt.date.fromisoformat(value)
    except ValueError:
        return None


def fail(msg: str) -> None:
    raise SystemExit(msg)


# What a test module may name under `needs` in tests/TESTS.tsv, and the probe
# that says whether this venue meets one (ADR-0045). A module skips only on a
# need it names, and only when the venue does not meet it.
NEEDS = ("sh", "cc", "pty", "git", "patch", "squashfs", "pillow", "cryptography",
         "cross", "wsl-build", "local-install", "local-hostapd", "local-fsd-captures",
         "shellcheck", "afalg", "zstd", "sandbox", "lua", "openssl", "asan")

# A workstation's own artifacts, under _local/, each a need of its own: what
# one module skips on is not what another does. CI creates an empty _local/
# for the leak terms, which is none of them (2026-11-28: a single "local"
# need read as met there, and an honest skip failed the gate).
LOCAL_ARTIFACTS = {
    "local-install": ("work/p2-core/install.sh",),
    "local-hostapd": ("build/source-built-wifi/hostapd/hostapd",),
    "local-fsd-captures": ("evidence/2026-11-15-fsd-reply-bytes",
                           "evidence/2026-11-15-fsd-state-diff"),
}


def _pkg_config(args: list[str], pkg_config: list[str] | None = None) -> list[str] | None:
    """pkg-config's words for `args`, or None when the command is not there or
    does not know the name asked for. A venue may bring a command in its
    place."""
    try:
        out = subprocess.run(
            [*(pkg_config or ["pkg-config"]), *args],
            capture_output=True, text=True, timeout=30, check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    if out.returncode != 0:
        return None
    return out.stdout.split()


def lua_headers(root: Path = ROOT, pkg_config: list[str] | None = None) -> list[str] | None:
    """The directories Lua 5.4's headers are in on this venue, or None when it
    has no Lua (ADR-0054: the plugin host links Lua): the two places
    tests/unit/c/lua_flags.sh looks - the tree's own build of the release
    sources.lock pins, else the system's liblua5.4 as pkg-config names it. An
    own build without its headers is a Lua that names no directory."""
    host = root / "_local" / "build" / "lua" / "host"
    if (host / "liblua.a").is_file():
        include = host / "include"
        return [include.resolve().as_posix()] if (include / "lua.h").is_file() else []
    words = _pkg_config(["--cflags", "lua5.4"], pkg_config)
    if words is None:
        return None
    return [flag[2:] for flag in words if flag.startswith("-I") and len(flag) > 2]


def openssl_flags(pkg_config: list[str] | None = None) -> list[str] | None:
    """Where OpenSSL's headers and libraries are on this venue - the system's,
    as pkg-config names them for libssl-dev, the one place
    tests/unit/c/openssl_flags.sh looks too: the uplink runner's broker links
    it (ADR-0054), and a host test cannot link the tree's aarch64 sysroot.
    None when the venue has no OpenSSL."""
    return _pkg_config(["--cflags", "--libs", "openssl"], pkg_config)


def venue_needs(root: Path = ROOT) -> dict[str, bool]:
    """What this host can provide, measured rather than assumed."""
    import importlib.util
    import shutil
    import socket
    import sys

    cc = bool(os.environ.get("CC")) or any(shutil.which(n) for n in ("cc", "gcc", "clang"))
    if os.name == "nt":
        # Windows native is not a proving venue (`v5t` moves the run to WSL);
        # the answer stays honest about where a C suite would have gone.
        cc = cc or shutil.which("wsl") is not None or shutil.which("wsl.exe") is not None
    try:
        pty_ok = hasattr(os, "openpty") and importlib.util.find_spec("pty") is not None
    except (ImportError, ValueError):
        pty_ok = False
    afalg = False
    try:
        probe = socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET, 0)
        probe.bind(("hash", "sha256"))
        probe.close()
        afalg = True
    except (AttributeError, OSError, TypeError):
        pass
    # The plugin sandbox (ADR-0054): the privilege to make the namespaces the
    # runner makes, as the root it changes the root and the account from, and
    # a kernel that takes a seccomp filter. Measured by trying, in a child
    # that reports and leaves - never by platform name.
    sandbox = False
    if sys.platform.startswith("linux") and hasattr(os, "fork"):
        r, w = os.pipe()
        try:
            import ctypes

            libc = ctypes.CDLL(None, use_errno=False)
            pid = os.fork()
            if pid == 0:
                try:
                    os.close(r)
                    made = libc.unshare(0x00020000 | 0x04000000 | 0x08000000 |
                                        0x20000000 | 0x40000000) == 0
                    with open("/proc/sys/kernel/seccomp/actions_avail", "rb") as avail:
                        made = made and b"allow" in avail.read()
                    made = made and os.geteuid() == 0
                    os.write(w, b"1" if made else b"0")
                except BaseException:
                    pass
                finally:
                    os._exit(0)
            os.close(w)
            w = None
            os.waitpid(pid, 0)
            sandbox = os.read(r, 2) == b"1"
        except (OSError, AttributeError, ImportError, ValueError, TypeError):
            sandbox = False
        finally:
            for fd in (r, w):
                if fd is not None:
                    try:
                        os.close(fd)
                    except OSError:
                        pass
    # The address sanitizer, for a suite that needs freed memory to fault as
    # it does on the box's libc (ADR-0054's package check): measured by
    # linking a program of no content with it, never by a compiler's name.
    asan = False
    if cc and sys.platform.startswith("linux"):
        import tempfile

        try:
            with tempfile.TemporaryDirectory(prefix="v5t-asan-") as where:
                exe = os.path.join(where, "probe")
                built = subprocess.run(
                    [os.environ.get("CC") or "cc", "-fsanitize=address", "-x", "c", "-o", exe, "-"],
                    input=b"int main(void){return 0;}\n", capture_output=True, timeout=120)
                asan = built.returncode == 0 and os.path.exists(exe)
        except (OSError, subprocess.SubprocessError):
            asan = False
    return {
        "sandbox": sandbox,
        "asan": asan,
        "lua": lua_headers(root) is not None,
        "openssl": openssl_flags() is not None,
        "sh": shutil.which("sh") is not None,
        "cc": cc,
        "pty": pty_ok and sys.platform.startswith("linux"),
        "git": shutil.which("git") is not None,
        "patch": shutil.which("patch") is not None,
        "squashfs": shutil.which("unsquashfs") is not None
        and shutil.which("mksquashfs") is not None,
        "pillow": importlib.util.find_spec("PIL") is not None,
        "cryptography": importlib.util.find_spec("cryptography") is not None,
        "cross": os.environ.get("V5_CROSS_CC", "") != "",
        "wsl-build": os.environ.get("V5_RUN_WSL_BUILDS") == "1",
        **{need: all((root / "_local" / rel).exists() for rel in rels)
           for need, rels in LOCAL_ARTIFACTS.items()},
        "shellcheck": shutil.which("shellcheck") is not None,
        # the registered kernel base is a zstd archive, hashed through xargs
        "zstd": shutil.which("zstd") is not None and shutil.which("xargs") is not None,
        "afalg": afalg,
    }
