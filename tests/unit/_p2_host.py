"""The P2 host venue: the daemons built once, a tier of the scenarios run.

tests/unit/p2_host_build.sh builds the services under test into a
content-addressed cache - a hash of every source it reads - outside the tree;
tests/unit/p2_scenarios.py drives the real binaries and writes a JSON report;
the test modules assert on that report. This is the one way to both, for the
two tiers that use them (docs/reference/test-discipline.md): `loop` runs the
deterministic scenarios, `contracts` the ones that wait for real seconds.

A scenario that raised is in the report under its own name, with `error`, so
the test for that scenario is the one that fails. Only a venue that cannot be
built at all fails every test, and it says why once.
"""
from __future__ import annotations

import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
# The user's cache, never the tree: a test leaves nothing behind (R7).
CACHE = pathlib.Path(os.environ.get("XDG_CACHE_HOME") or (pathlib.Path.home() / ".cache")) \
    / "v5" / "host-build"


def build() -> pathlib.Path:
    """The host binaries, rebuilt when any source they read has changed.

    One build at a time: two tiers may start together and compute the same
    key, and the second must find the first's binaries, not race them.
    """
    CACHE.parent.mkdir(parents=True, exist_ok=True)
    done = subprocess.run(["flock", str(CACHE) + ".lock", "bash", "tests/unit/p2_host_build.sh",
                           "--cache=" + str(CACHE)],
                          cwd=str(ROOT), capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=600)
    marker = [line for line in done.stdout.splitlines() if line.startswith("P2_OUT=")]
    if done.returncode != 0 or not marker:
        raise RuntimeError("the P2 host build failed:\n%s%s"
                           % (done.stdout[-2000:], done.stderr[-4000:]))
    return pathlib.Path(marker[-1].split("=", 1)[1].strip())


def unit_suite(bin_dir: pathlib.Path) -> subprocess.CompletedProcess:
    """The C unit suite (p2_unit), over the manifests the image ships."""
    return subprocess.run([str(bin_dir / "p2_unit"),
                           str(ROOT / "rootfs" / "etc" / "v5" / "services")],
                          cwd=str(ROOT), capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=300)


def scenarios(bin_dir: pathlib.Path, tier: str, only=()) -> dict:
    """One tier's scenarios, as the report's `scenarios` mapping.

    `only` narrows the run to named scenarios, so two modules can split one
    tier and run as separate processes (the ledger is the split's owner).
    """
    report = pathlib.Path(tempfile.mkdtemp(prefix="v5-p2-report-")) / ("report-%s.json" % tier)
    cmd = [sys.executable, "tests/unit/p2_scenarios.py", "--bin", str(bin_dir),
           "--tier", tier, "--report", str(report)]
    if only:
        cmd += ["--only", ",".join(only)]
    done = subprocess.run(cmd,
                          cwd=str(ROOT), capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=600)
    if not report.is_file():
        raise RuntimeError("the %s scenarios left no report:\n%s%s"
                           % (tier, done.stdout[-2000:], done.stderr[-4000:]))
    evidence = os.environ.get("V5_TEST_EVIDENCE")
    if evidence:  # asked for, and only then: the report is kept beside the run's evidence
        pathlib.Path(evidence).mkdir(parents=True, exist_ok=True)
        shutil.copyfile(report, pathlib.Path(evidence) / ("p2-scenarios-%s.json" % tier))
    return json.loads(report.read_text(encoding="utf-8")).get("scenarios") or {}
