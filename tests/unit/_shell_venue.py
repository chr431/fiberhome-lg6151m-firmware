"""_shell_venue - what this host's shell can do, measured rather than assumed.

A device script is judged here by running it against shell stubs (see
_update_harness.py for the update venue and test_image_wan.py for S36wan's).
Two host properties decide whether such a venue can work at all:

  * it can **exec a shebang script from another program**: the device runs the
    operator's uplink hook as `timeout 20 "$V5UPLINK"`, and a stub that cannot
    be executed turns a hook verdict into a spawn failure (rc 126);
  * a **PATH-resolved, extensionless shell stub shadows the real tool**: the
    update venue puts `dd` first in PATH to make a p25 write a no-op.

Both hold on Linux and neither holds under Git-Bash/MSYS on Windows. Measured
2026-11-19 on the Windows workstation (winuxcmd MSYS, bash 5.3.20): a two-line
script run through `timeout 5 <path>` exits 126 while a direct exec of the same
file prints its line, and `PATH=<dir with a dd stub>:$PATH dd ...` runs
/usr/bin/dd.exe instead of the stub. The same two probes pass under WSL Ubuntu
24.04 (bash 5.2.21), which is where CI and the device-shaped runs live.

The probe is a *venue* check, not a product claim: a false answer does not say
the device script is wrong, it says this host cannot judge it.
"""
from __future__ import annotations

import functools
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

SH = shutil.which("sh")


def _write_script(path: Path, line: str) -> None:
    path.write_text("#!/bin/sh\n" + line + "\n", encoding="utf-8", newline="\n")
    path.chmod(0o755)


@functools.lru_cache(maxsize=1)
def exec_runs_scripts() -> bool:
    """True when another program can exec a shebang script by path."""
    if SH is None:
        return False
    timeout = shutil.which("timeout")
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / "stub"
        _write_script(script, "echo ran")
        if timeout is None:
            return False
        done = subprocess.run([timeout, "10", str(script)], capture_output=True,
                              text=True, timeout=30)
        return done.returncode == 0 and "ran" in done.stdout


@functools.lru_cache(maxsize=1)
def path_stub_shadows() -> bool:
    """True when a PATH-first stub beats the real tool of the same name.

    The name matters: a stub called `dd` has to win over /usr/bin/dd.exe, and
    on MSYS it does not (the .exe is found first even though its directory comes
    later in PATH). A stub with a name no tool carries would answer yes and
    prove nothing, which is why this probe uses a real name.
    """
    if SH is None:
        return False
    with tempfile.TemporaryDirectory() as tmp:
        stub = Path(tmp) / "dd"
        _write_script(stub, "echo stub")
        env = dict(os.environ)
        env["PATH"] = str(stub.parent) + os.pathsep + env.get("PATH", "")
        done = subprocess.run([SH, "-c", "dd if=/dev/null of=/dev/null 2>/dev/null"],
                              capture_output=True, text=True, env=env, timeout=30)
        return done.returncode == 0 and done.stdout.strip() == "stub"


def why_not() -> str:
    """One line naming what this host cannot do, for a skip reason."""
    missing = []
    if not exec_runs_scripts():
        missing.append("cannot exec a shell script from another program")
    if not path_stub_shadows():
        missing.append("a PATH-first shell stub does not shadow the real tool")
    return "this host's shell " + " and ".join(missing)
