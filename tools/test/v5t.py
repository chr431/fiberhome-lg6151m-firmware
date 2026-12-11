#!/usr/bin/env python3
"""v5t - the test front door: one venue, four tiers, a budget.

The discipline is docs/reference/test-discipline.md (ADR-0045); this is its
door. Started from any shell, it finds the proving venue by itself:

  * Windows-native Python hands the run to WSL. Windows is not a proving
    venue: a red there is not chased (2026-11-28: the same tree was red on
    two modules, for CRLF and for a path separator, and green on Linux).
  * A tree on a 9p mount (/mnt/<drive>) is mirrored onto a Linux filesystem
    first. Measured 2026-11-28: the 15 gates take 4.7 s on ext4, and the
    compile gate alone had not finished after five minutes on /mnt/d.
  * A tree already on a Linux filesystem runs in place, which is CI.

The mirror is a directory that holds the working tree's files, a full git
clone of its own (fast, and it never writes to the source repository), the
modes git says the files have (9p reports 777 for all of them) and a symlink
to the source's `_local/`.

usage: v5t [loop|gate|contracts|nightly|unit|doctor|report|lint|sync] [options]
       v5t                       the loop: the cheap gates, then tier `loop`
       v5t gate                  `make check`, then the contracts
       v5t contracts             the real-time contract scenarios alone
       v5t nightly               the gate, then the contracts and the nightly tier
       v5t unit test_a test_b    only these modules, whatever their tier
       v5t doctor                what this venue is, and what it can prove
       v5t report                per-module wall times, the critical path, budgets
       v5t lint                  the discipline's mechanical checks, with the audit table
       v5t lint --report         the same table, but it does not fail
       v5t sync                  mirror the tree and stop
options: --jobs N  --tiers a,b  --budget enforce|report  --list  --no-mirror
         --write-budgets (report)  -v
       The budget mode is the flag's, else the run's V5_BUDGET, else enforce:
       CI sets V5_BUDGET=report and judges no wall time (ADR-0045, amended
       2026-12-01) - the budget is the workstation's tripwire.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

from unit_run import BudgetModeError, budget_mode  # noqa: E402 - one definition, both doors

TIERS = ("loop", "gate", "contracts", "nightly")
COMMANDS = ("loop", "gate", "contracts", "nightly", "unit", "doctor", "report", "lint", "sync",
            "classify")
# The tier whose budget judges each command (tests/TESTS.tsv, `# <x>_budget_s:`).
BUDGET_OF = {"loop": "loop", "gate": "gate", "contracts": "contracts", "nightly": "nightly",
             "unit": ""}
# A module's budget is its measured wall time times this, at least two
# seconds: twice the measurement catches the tenfold regression the budgets
# exist for, and leaves a shared CI runner its slower day (2026-11-28: the
# runner's module times were within a few tenths of the workstation's).
FACTOR = 2.0
# Top-level entries of the mirror that are the mirror's own, never the tree's.
KEEP = {".git", "out", "_local"}
PIN = "python-host-tests"  # the toolchain.lock row that names the proving Python
DEFAULT_DISTRO = "Ubuntu-24.04"
BUDGET_LINE = re.compile(r"^#\s+(\w+)_budget_s:\s*([0-9.]+)\s*$")


def say(text: str = "") -> None:
    print(text)
    sys.stdout.flush()


def stream(cmd: list[str], cwd: str | None = None, env: dict | None = None,
           rewrite: tuple[str, str] | None = None) -> int:
    """Run a child to completion, its output passing through line by line."""
    proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, encoding="utf-8",
                            errors="replace", bufsize=1)
    assert proc.stdout is not None
    for line in proc.stdout:
        if rewrite:
            line = line.replace(rewrite[0], rewrite[1])
        sys.stdout.write(line)
    sys.stdout.flush()
    return proc.wait()


def git(root: Path, *args: str) -> bytes:
    return subprocess.check_output(["git", "-C", str(root), *args], stderr=subprocess.PIPE)


def git_step(*args: str) -> None:
    """A git step of the mirror. Its talk is plumbing, not the run's output:
    kept and shown only when the step fails. (The fetch's refspec warnings
    were 4 KB a run on stderr, one pipe more than the hand-off to WSL held -
    2026-12-04.)"""
    proc = subprocess.run(["git", *args], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE)
    if proc.returncode != 0:
        raise SystemExit("v5t: git %s failed (%d)\n%s" % (
            " ".join(args[:3]), proc.returncode, proc.stderr.decode("utf-8", "replace").strip()))


def is_ninep(path: Path) -> bool:
    """A tree on a Windows drive mounted into WSL: /mnt/<drive>/..."""
    return os.name == "posix" and re.match(r"^/mnt/[a-z](/|$)", str(path)) is not None


def to_wsl_path(path: Path) -> str:
    """D:\\a\\b -> /mnt/d/a/b."""
    text = str(path.resolve())
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return "/mnt/%s/%s" % (m.group(1).lower(), m.group(2).replace("\\", "/"))


def to_windows_path(path: str) -> str:
    """/mnt/d/a/b -> D:/a/b (unchanged when it is not a drive mount)."""
    m = re.match(r"^/mnt/([a-z])(/.*)?$", path)
    if not m:
        return path
    return m.group(1).upper() + ":" + (m.group(2) or "/")


def read_budgets(root: Path) -> dict[str, float]:
    path = root / "tests" / "TESTS.tsv"
    out: dict[str, float] = {}
    if path.is_file():
        for line in path.read_text(encoding="utf-8").splitlines():
            m = BUDGET_LINE.match(line)
            if m:
                out[m.group(1)] = float(m.group(2))
    return out


def ledger_rows(root: Path) -> list[list[str]]:
    path = root / "tests" / "TESTS.tsv"
    if not path.is_file():
        return []
    return [line.split("\t") for line in path.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.startswith("#") and not line.startswith("module\t")]


# ---------------------------------------------------------------- the mirror

def mirror_root(src: Path) -> Path:
    """One mirror per source tree, under the user's cache directory."""
    base = Path(os.environ.get("XDG_CACHE_HOME") or (Path.home() / ".cache"))
    return base / "v5" / ("mirror-" + hashlib.sha1(str(src).encode("utf-8")).hexdigest()[:12])


def _copy_tree(src: Path, dst: Path, names: list[str]) -> None:
    for name in names:
        if (src / name).is_file():
            (dst / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src / name, dst / name)


MANIFEST = "v5t-sync.manifest.json"  # what the last sync mirrored, under out/


def sync_plan(src: Path) -> Path:
    """The Windows stage's half of a sync: what changed, worked out on NTFS.

    Every tracked and untracked file with its size and mtime is compared with
    the manifest of the last sync; the difference is what the mirror will be
    asked to read over 9p. The manifest is advanced by the WSL side, and only
    after its half succeeded.
    """
    names = [n.decode("utf-8", "replace")
             for n in git(src, "ls-files", "-co", "--exclude-standard", "-z").split(b"\0") if n]
    manifest: dict[str, list[int]] = {}
    for name in names:
        try:
            stat = os.stat(src / name, follow_symlinks=False)
        except OSError:
            continue  # still in the index, gone from the tree: not the mirror's either
        manifest[name] = [stat.st_size, stat.st_mtime_ns]
    previous: dict = {}
    path = src / "out" / MANIFEST
    if path.is_file():
        try:
            previous = json.loads(path.read_text(encoding="utf-8"))
        except ValueError:
            previous = {}  # another run is advancing it right now: read everything again
    changed = [n for n, size_time in manifest.items() if previous.get(n) != size_time]
    (src / "out").mkdir(exist_ok=True)  # a fresh clone has no out/: it is gitignored
    plan = src / "out" / ("v5t-sync.%d.plan.json" % os.getpid())
    plan.write_text(json.dumps({"head": git(src, "rev-parse", "HEAD").decode().strip(),
                                "changed": changed, "manifest": manifest}),
                    encoding="utf-8", newline="\n")
    return plan


def sync(src: Path, dst: Path, plan: dict | None = None) -> dict:
    """Make `dst` hold what `src`'s working tree holds. Says what it did.

    `plan` is what the Windows stage worked out on NTFS, where a stat costs
    microseconds: every file with its size and mtime, and the few that
    differ from the last sync. Without one, the 9p tree is asked instead,
    which costs seconds (measured 2026-11-28: 3.0 s to stat 825 files).
    """
    if (src / ".git").is_file():
        raise SystemExit("v5t: %s is a linked worktree; the mirror wants the repository "
                         "that owns .git" % src)
    t_start = time.time()
    if plan:
        names = sorted(plan["manifest"])
        head, changed = plan["head"], plan["changed"]
    else:
        names = [n.decode("utf-8", "replace")
                 for n in git(src, "ls-files", "-co", "--exclude-standard", "-z").split(b"\0") if n]
        head = git(src, "rev-parse", "HEAD").decode().strip()
        changed = names
    fresh = not (dst / ".git" / "objects").is_dir()
    if fresh:
        if dst.exists():
            shutil.rmtree(dst)
        dst.parent.mkdir(parents=True, exist_ok=True)
        git_step("clone", "--quiet", "--no-checkout", str(src), str(dst))
        changed = names
    else:
        git_step("-C", str(dst), "fetch", "--quiet", "origin", "+refs/*:refs/*")
    # Detached at the source's HEAD and holding the source's index: `git` in
    # the mirror answers, about the mirror, what it would answer about the source.
    git_step("-C", str(dst), "update-ref", "--no-deref", "HEAD", head)
    shutil.copyfile(src / ".git" / "index", dst / ".git" / "index")
    t_git = time.time()

    rsync = shutil.which("rsync")
    with tempfile.NamedTemporaryFile("wb", suffix=".list", delete=False) as fh:
        fh.write(b"\0".join(n.encode("utf-8") for n in changed) + b"\0")
        listing = fh.name
    try:
        if rsync and changed:
            subprocess.check_call([rsync, "-rt", "--no-perms", "--no-owner", "--no-group",
                                   "--from0", "--files-from=" + listing, "--ignore-missing-args",
                                   str(src) + "/", str(dst) + "/"])
        elif changed:
            _copy_tree(src, dst, changed)
    finally:
        os.unlink(listing)
    t_copy = time.time()

    # Modes come from git, never from the mount; a file the tree no longer
    # lists goes; __pycache__ is the venue's own.
    modes: dict[str, str] = {}
    for entry in git(dst, "ls-files", "-s", "-z").split(b"\0"):
        if entry and b"\t" in entry:
            modes[entry.split(b"\t", 1)[1].decode("utf-8", "replace")] = \
                entry.split(b" ", 1)[0].decode()
    listed = set(names)
    for dirpath, dirnames, filenames in os.walk(dst):
        here = Path(dirpath)
        if here == dst:
            dirnames[:] = [d for d in dirnames if d not in KEEP]
        dirnames[:] = [d for d in dirnames if d != "__pycache__"]
        for filename in filenames:
            full = here / filename
            rel = full.relative_to(dst).as_posix()
            if rel not in listed:
                full.unlink()
                continue
            want = 0o755 if modes.get(rel) == "100755" else 0o644
            if (full.lstat().st_mode & 0o777) != want:
                full.chmod(want)
    local, target = dst / "_local", src / "_local"
    if target.is_dir() and not (local.is_symlink() and os.readlink(local) == str(target)):
        if local.is_symlink() or local.exists():
            if local.is_dir() and not local.is_symlink():
                shutil.rmtree(local)
            else:
                local.unlink()
        local.symlink_to(target)
    return {"files": len(names), "copied": len(changed), "fresh": fresh,
            "rsync": rsync is not None, "t_git": t_git - t_start, "t_copy": t_copy - t_git,
            "t_modes": time.time() - t_copy}


def run_mirrored(args: list[str], plan: dict | None = None, plan_file: Path | None = None) -> int:
    """Linux on a 9p tree: sync, run in the mirror, hand the output back.

    One run owns the mirror while it uses it: two runs sharing a mirror would
    sync a half-edited tree under each other's tests, so the second waits.
    """
    import fcntl

    src, dst = ROOT, mirror_root(ROOT)
    dst.parent.mkdir(parents=True, exist_ok=True)
    lock = open(str(dst) + ".lock", "a+b")
    fcntl.flock(lock, fcntl.LOCK_EX)
    try:
        return _mirrored(args, plan, plan_file, src, dst)
    finally:
        fcntl.flock(lock, fcntl.LOCK_UN)
        lock.close()


def _mirrored(args: list[str], plan: dict | None, plan_file: Path | None,
              src: Path, dst: Path) -> int:
    t0 = time.time()
    stats = sync(src, dst, plan)
    if plan is not None and plan_file:
        # The mirror now holds this state; only now may the manifest say so.
        (src / "out" / MANIFEST).write_text(json.dumps(plan["manifest"], sort_keys=True),
                                            encoding="utf-8", newline="\n")
    detail = (" [git %.1f, copy %.1f, modes %.1f]"
              % (stats["t_git"], stats["t_copy"], stats["t_modes"])) if os.environ.get("V5T_VERBOSE") else ""
    say("v5t: mirrored %d files (%d read) %s %s in %.1fs%s%s"
        % (stats["files"], stats["copied"], "into" if stats["fresh"] else "to", dst,
           time.time() - t0, "" if stats["rsync"] else " (no rsync: the slow copy)", detail))
    env = dict(os.environ, V5T_SOURCE=str(src), GIT_OPTIONAL_LOCKS="0")
    rc = stream([sys.executable, str(dst / "tools" / "test" / "v5t.py"), *args], cwd=str(dst),
                env=env, rewrite=(str(dst) + "/", str(src) + "/"))
    try:  # the times belong to the source: `v5t report` reads them there
        times = dst / "out" / "test-times.json"
        if times.is_file():
            (src / "out").mkdir(exist_ok=True)
            shutil.copyfile(times, src / "out" / "test-times.json")
    except OSError:
        pass
    return rc


# ---------------------------------------------------------------- Windows

NOTICE = "localhost"  # the launcher's proxy notice: the one line of its stderr that is not news


def _text(raw: bytes) -> str:
    """The launcher's stderr as text: UTF-16 when it carries NUL bytes (ASCII
    written two bytes a character), else UTF-8; what is neither is replaced."""
    order = ("utf-16-le", "utf-8") if b"\x00" in raw else ("utf-8", "utf-16-le")
    for encoding in order:
        try:
            return raw.decode(encoding)
        except UnicodeDecodeError:
            continue
    return raw.decode("utf-8", errors="replace")


def wsl_notices(err: bytes) -> list[str]:
    """wsl.exe's stderr as lines, without its own start-up notice.

    The launcher complains about the host's proxy on every start, in UTF-16
    or in UTF-8, and the venue's own messages follow it on the same stream
    in UTF-8. So the notice's line is cut out at the byte level in either
    encoding, and everything else is kept: only the notice is not news
    (2026-12-04: while the notice was present the whole stream was dropped,
    and a hand-off that died left nothing to read but its exit code).
    """
    utf16 = NOTICE.encode("utf-16-le")
    while True:  # a notice in UTF-16: from its word to its two-byte newline
        at = err.find(utf16)
        if at < 0:
            break
        end = err.find(b"\n\x00", at)
        err = b"" if end < 0 else err[end + 2:]
    lines = []
    for line in _text(err).replace("\x00", "").splitlines():
        line = line.strip()
        if line and NOTICE not in line:
            lines.append(line)
    return lines


def hand_off(proc: subprocess.Popen, rewrite: tuple[str, str] | None = None) -> bytes:
    """Pass a child's stdout through line by line; return its stderr whole.

    stderr is read from the first moment in a thread, never after stdout: a
    child that says more on stderr than the pipe holds blocks there, and a
    reader still waiting for the end of stdout waits forever (2026-12-04: the
    mirror's git fetch wrote 4 KB of refspec warnings, one pipe more than
    wsl.exe's stderr holds, and `v5t` on the workstation hung with its output
    complete, or returned 1 after two lines).
    """
    assert proc.stdout is not None and proc.stderr is not None
    err: list[bytes] = []
    reader = threading.Thread(target=lambda: err.append(proc.stderr.read()), daemon=True)
    reader.start()
    for raw in proc.stdout:  # bytes: the console's code page is not the venue's
        line = raw.decode("utf-8", "replace")
        sys.stdout.write(line.replace(*rewrite) if rewrite else line)
        sys.stdout.flush()
    reader.join()
    return err[0] if err else b""


def run_in_wsl(args: list[str]) -> int:
    """Windows-native Python is not a venue: WSL runs, this only passes output."""
    wsl = shutil.which("wsl") or shutil.which("wsl.exe")
    if not wsl:
        say("v5t: Windows-native Python is not a proving venue, and wsl.exe was not found.\n"
            "      Run the tests under WSL/Linux: docs/reference/test-discipline.md.")
        return 2
    say("v5t: started on Windows-native Python %s; the venue is WSL %s"
        % (sys.version.split()[0], os.environ.get("V5_WSL_DISTRO", DEFAULT_DISTRO)))
    cmd = [wsl, "-d", os.environ.get("V5_WSL_DISTRO", DEFAULT_DISTRO), "--", "python3",
           to_wsl_path(ROOT / "tools" / "test" / "v5t.py"), *args]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    mounted, windows = to_wsl_path(ROOT) + "/", to_windows_path(to_wsl_path(ROOT)) + "/"
    err = hand_off(proc, (mounted, windows))
    for line in wsl_notices(err):
        say("wsl: " + line)
    return proc.wait()


# ---------------------------------------------------------------- the tiers

def run_tier(command: str, args: argparse.Namespace) -> int:
    root = ROOT
    source = Path(os.environ["V5T_SOURCE"]) if os.environ.get("V5T_SOURCE") else root
    make = ["make", "-C", str(root)]
    terms = source / "_local" / "leak_terms.txt"
    if terms.is_file():  # the private terms never leave the source tree
        make.append("LEAK_TERMS_FILE=" + str(terms))
    unit = [sys.executable, str(root / "tools" / "check" / "unit_run.py")]
    through: list[str] = []
    if args.jobs:
        through += ["--jobs", str(args.jobs)]
    if args.list:
        through.append("--list")
    if args.budget != "enforce":
        through += ["--budget", args.budget]

    steps: list[list[str]] = []
    contracts = unit + ["--tiers", "contracts", "--rerun-failed", "1"]
    if command == "loop":
        # The gates and the loop's modules judge nothing the other needs, and
        # the gates judge nothing of their own in order, so all of it runs at
        # once: the loop's wall is the longest of the three, not their sum
        # (2026-11-28: 8 s of gates and 18 s of modules became 18 s side by
        # side). Each step's output arrives whole, in the order written here.
        jobs = str(args.jobs or min(8, os.cpu_count() or 4))
        return run_side_by_side(args, "loop", [
            ("gates", make + ["-j" + jobs, "--output-sync=recurse", "gates-loop"]),
            ("unit", unit + ["--tiers", "loop"] + through)])
    if command == "gate":
        steps = [make + ["check"], contracts + through]
    elif command == "contracts":
        steps = [contracts + through]
    elif command == "nightly":
        steps = [make + ["check"], unit + ["--tiers", "contracts,nightly", "--budget", "report"]]
    elif command == "unit":
        tiers = [t for t in (args.tiers.split(",") if args.tiers else []) if t]
        modules = ",".join(args.modules)
        steps = [unit + (["--tiers", args.tiers] if tiers else [])
                 + (["--modules", modules] if modules else []) + through]

    t0 = time.time()
    rc = 0
    for cmd in steps:
        if rc == 0:
            rc = stream(cmd, cwd=str(root))
    wall = time.time() - t0

    budget_name = tiers[0] if command == "unit" and len(tiers) == 1 else BUDGET_OF.get(command, "")
    return rc or over_budget(wall, budget_name, args)


def run_side_by_side(args: argparse.Namespace, command: str,
                     steps: list[tuple[str, list[str]]]) -> int:
    """Independent steps at once, each one's output kept whole and printed in
    the order given, so a transcript still reads as if they had run in turn."""
    t0 = time.time()
    procs = [subprocess.Popen(cmd, cwd=str(ROOT), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, encoding="utf-8", errors="replace")
             for _name, cmd in steps]
    outputs: list[str] = [""] * len(procs)

    def drain(index: int, proc: subprocess.Popen) -> None:  # a pipe nobody reads would stall its writer
        outputs[index] = proc.stdout.read()

    readers = [threading.Thread(target=drain, args=(i, proc)) for i, proc in enumerate(procs)]
    for reader in readers:
        reader.start()
    rc = 0
    for proc in procs:
        rc = rc or proc.wait()
    for reader in readers:
        reader.join()
    for out in outputs:
        sys.stdout.write(out)
    sys.stdout.flush()
    return rc or over_budget(time.time() - t0, BUDGET_OF.get(command, ""), args)


def over_budget(wall: float, budget_name: str, args: argparse.Namespace) -> int:
    """Say what the run cost against its tier's budget; red when it is over."""
    budget = read_budgets(ROOT).get(budget_name)
    if budget is None:
        say("v5t: %.1fs wall%s" % (wall, " (no budget set for this tier)" if args.verbose else ""))
        return 0
    over = wall > budget
    say("v5t %s: %.1fs wall against the %s budget of %gs%s"
        % (budget_name, wall, budget_name, budget, " - OVER" if over else ""))
    return 1 if over and args.budget == "enforce" else 0


# ---------------------------------------------------------------- doctor

def doctor() -> int:
    from _common import NEEDS, venue_needs

    root = ROOT
    source = Path(os.environ["V5T_SOURCE"]) if os.environ.get("V5T_SOURCE") else root
    problems: list[str] = []
    say("v5t doctor - %s" % time.strftime("%Y-%m-%d %H:%M:%S"))
    say("  venue      %s, %s" % (os.environ.get("WSL_DISTRO_NAME", "Linux"), sys.platform))
    say("  tree       %s%s" % (root, "  (a mirror of %s)" % source if root != source else ""))
    if root == source and is_ninep(source):
        problems.append("this tree is on a 9p mount: the compile gate alone takes minutes "
                        "there (drop --no-mirror / V5T_NO_MIRROR)")
    pinned = ""
    lock = root / "toolchain.lock"
    if lock.is_file():
        for line in lock.read_text(encoding="utf-8").splitlines():
            cells = line.split("\t")
            if cells and cells[0] == PIN:
                pinned = cells[1].strip() if len(cells) > 1 else ""
    have = venue_needs(root)
    say("  python     %s  (pinned %s)" % (sys.version.split()[0], pinned or "nothing"))
    want = tuple(int(x) for x in re.findall(r"\d+", pinned)[:2])
    if want and tuple(sys.version_info[:2]) != want:
        problems.append("python %d.%d is not the pinned %s: CI and this venue must agree"
                        % (sys.version_info[0], sys.version_info[1], pinned))
    met = sorted(n for n in NEEDS if have.get(n))
    unmet = sorted(n for n in NEEDS if not have.get(n))
    say("  needs met  %s" % (", ".join(met) or "none"))
    say("  needs unmet  %s" % (", ".join(unmet) or "none"))
    for tool in ("make", "rsync"):
        if shutil.which(tool) is None:
            problems.append("%s is not installed: tools/test/venue.sh installs the venue" % tool)
    rows = ledger_rows(root)
    if not rows:
        problems.append("tests/TESTS.tsv cannot be read")
    for tier in TIERS:
        skips = sorted({n for r in rows if len(r) > 2 and r[1] == tier and r[2] != "-"
                        for n in r[2].split(",") if not have.get(n)})
        say("  %-9s   %s" % (tier, "skips what needs " + ", ".join(skips) if skips
                            else "fully provable"))
    for problem in problems:
        say("  PROBLEM    " + problem)
    if problems:
        say("v5t doctor: FAIL")
        return 1
    say("v5t doctor: OK - this venue proves every tier, to the needs above")
    return 0


# ---------------------------------------------------------------- report

def report(args: argparse.Namespace) -> int:
    root = ROOT
    path = root / "out" / "test-times.json"
    rows = {r[0]: r for r in ledger_rows(root) if len(r) >= 5}
    if not path.is_file():
        say("v5t report: no out/test-times.json under %s yet - run a tier first" % root)
        return 1
    data = json.loads(path.read_text(encoding="utf-8"))
    times = data.get("modules", {})
    say("v5t report - last run %s" % data.get("last_run", {}).get("at", "?"))
    say("%-32s %-9s %7s %6s %8s  %s" % ("module", "tier", "seconds", "tests", "budget", "over"))
    total = longest = 0.0
    for name, info in sorted(times.items(), key=lambda kv: -kv[1].get("seconds", 0)):
        row = rows.get(name, [name, "?", "-", "-", "-"])
        budget = None if row[3] in ("-", "") else float(row[3])
        seconds = info.get("seconds", 0.0)
        total += seconds
        longest = max(longest, seconds)
        say("%-32s %-9s %7.1f %6d %8s  %s"
            % (name, row[1], seconds, info.get("tests", 0),
               "-" if budget is None else "%g" % budget,
               "" if budget is None else "%.2fx" % (seconds / budget)))
    say("")
    say("modules %d, sum %.1fs, longest module %.1fs" % (len(times), total, longest))
    say("tier budgets: %s" % ", ".join("%s %gs" % kv for kv in sorted(read_budgets(root).items())))
    if args.write_budgets:  # the ledger is rewritten row by row; nothing else moves
        target = root / "tests" / "TESTS.tsv"
        lines = target.read_text(encoding="utf-8").splitlines()
        out = []
        for line in lines:
            cells = line.split("\t")
            if not line.startswith("#") and len(cells) == 6 and cells[0] in times:
                seconds = times[cells[0]].get("seconds", 0.0)
                cells[3] = "%g" % max(2, math.ceil(seconds * FACTOR))
                line = "\t".join(cells)
            out.append(line)
        target.write_text("\n".join(out) + "\n", encoding="utf-8", newline="\n")
        say("budgets written to tests/TESTS.tsv (measured x %g, at least 2 s)" % FACTOR)
    return 0


# ---------------------------------------------------------------- CI

# A pull request that changed only these is a docs-only change: CI's `docs`
# job judges it and nothing else waits. A version bump is never docs-only.
DOC_ONLY = re.compile(r"^(docs/|releases/|CHANGELOG\.md$|VERSIONS\.tsv$|flash-state\.tsv$"
                      r"|README\.md$|AGENTS\.md$|COMPATIBILITY\.md$|LICENSE$"
                      r"|\.github/PULL_REQUEST_TEMPLATE\.md$)")


def docs_only(base: str) -> bool:
    """Whether everything `base...HEAD` changed is a document or a ledger."""
    if not base:
        return False  # a push to main is judged whole, whatever it changed
    changed = [n.decode("utf-8", "replace") for n in
               git(ROOT, "diff", "--name-only", "-z", base + "...HEAD").split(b"\0") if n]
    return bool(changed) and all(DOC_ONLY.match(name) for name in changed)


# ---------------------------------------------------------------- main

def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", nargs="?", default="loop", choices=COMMANDS)
    ap.add_argument("modules", nargs="*", help="for `unit`: the modules to run")
    ap.add_argument("--tiers", default="", help="for `unit`: the tiers to judge")
    ap.add_argument("--jobs", type=int, default=0)
    ap.add_argument("--budget", choices=("enforce", "report"), default=None,
                    help="judge the budgets (enforce, the default on a workstation) or only "
                         "say them (report); the run's V5_BUDGET decides when unnamed - CI says "
                         "report")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--no-mirror", action="store_true",
                    help="run on the 9p tree itself (slow; for debugging the mirror)")
    ap.add_argument("--write-budgets", action="store_true", help="for `report`")
    ap.add_argument("--report", action="store_true",
                    help="for `lint`: print the audit table but do not fail")
    ap.add_argument("--sync-plan", default="", help=argparse.SUPPRESS)
    ap.add_argument("--base", default="", help="for `classify`: the branch to diff against")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args(argv)
    try:
        args.budget = budget_mode(args.budget)
    except BudgetModeError as exc:
        ap.error(str(exc))
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
    onward = list(argv if argv is not None else sys.argv[1:])
    if args.command == "classify":
        # CI asks: is this pull request docs-only? Printed as a step output.
        only = docs_only(args.base)
        say("docs_only=%s" % ("true" if only else "false"))
        return 0
    if args.command == "report":
        # The times were copied back to the source: reading them needs no venue.
        return report(args)
    if args.command == "lint":
        # Static analysis: the tree's own Python is enough, wherever it
        # stands. A person gets the audit table; --report does not fail.
        cmd = [sys.executable, str(ROOT / "tools" / "check" / "testlint.py"), "--audit"]
        return stream(cmd + (["--report"] if args.report or args.budget == "report" else []))

    if os.name == "nt":
        # What changed is worked out here, where a stat is cheap. The shell's
        # V5_BUDGET does not cross into WSL by itself: the mode travels as
        # the flag it resolved to.
        if os.environ.get("V5_BUDGET") and "--budget" not in onward:
            onward += ["--budget", args.budget]
        plan = sync_plan(ROOT)
        try:
            return run_in_wsl(onward + ["--sync-plan", to_wsl_path(plan)])
        finally:
            try:
                plan.unlink()
            except OSError:
                pass
    if is_ninep(ROOT) and not (args.no_mirror or os.environ.get("V5T_NO_MIRROR") == "1"):
        if args.verbose:
            os.environ["V5T_VERBOSE"] = "1"
        plan_file = Path(args.sync_plan) if args.sync_plan else None
        plan = json.loads(plan_file.read_text(encoding="utf-8")) if plan_file else None
        return run_mirrored(onward, plan, plan_file)
    if args.command == "doctor":
        return doctor()
    if args.command == "sync":
        stats = sync(ROOT, mirror_root(ROOT))
        say("v5t: mirrored %d files to %s" % (stats["files"], mirror_root(ROOT)))
        return 0
    return run_tier(args.command, args)


if __name__ == "__main__":
    sys.exit(main())
