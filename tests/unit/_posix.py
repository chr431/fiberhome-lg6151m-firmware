"""Give the device-script tests a POSIX userland to run under.

The scripts under src/ target the device BusyBox, which has chmod, tee and the
rest. A host that can run sh but whose PATH is a reduced MSYS2 (no coreutils)
fails those tests for a host reason, not a device reason. This module finds a
directory that supplies the applets and prepends it to PATH; when it cannot, it
reports exactly what is missing so a test can skip with a real reason.
"""
from __future__ import annotations

import os
import shutil
from pathlib import Path

# Applets the device has and the host tests need beyond a shell.
REQUIRED = ("chmod", "tee")


def _candidate_dirs() -> list[Path]:
    """Directories that may carry a full userland next to a Windows toolchain."""
    out: list[Path] = []
    git = shutil.which("git")
    if git:
        exe = Path(git).resolve()
        # Git for Windows keeps coreutils in <root>/usr/bin next to <root>/cmd.
        out.append(exe.parent.parent / "usr" / "bin")
        out.append(exe.parent / "usr" / "bin")
    out.extend((Path("C:/msys64/usr/bin"), Path("C:/msys64/mingw64/usr/bin")))
    return out


def missing(path: str) -> list[str]:
    return [tool for tool in REQUIRED if shutil.which(tool, path=path) is None]


def with_userland(path: str) -> str:
    """Return a PATH that supplies every REQUIRED applet, or the input unchanged."""
    if not missing(path):
        return path
    for candidate in _candidate_dirs():
        if not candidate.is_dir():
            continue
        probe = os.pathsep.join([str(candidate), path])
        if not missing(probe):
            return probe
    return path


def bootstrap() -> str:
    """Idempotently extend os.environ PATH; returns the resulting PATH."""
    current = os.environ.get("PATH", "")
    fixed = with_userland(current)
    if fixed != current:
        os.environ["PATH"] = fixed
    return os.environ["PATH"]
