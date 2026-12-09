#!/usr/bin/env python3
"""Device lock for the V5 lab device (single writer at a time).

Implements the lock the access contract already requires (docs/access.md
section 5): atomic mkdir, owner/time/purpose recorded inside, released after
the session, and a 15-minute staleness rule whose takeover must be recorded.

Ported from the V4 bench tool of the same name. The heartbeat, the
double-checked staleness test and the takeover ledger are kept because each of
them was paid for by a real collision on this board (two sessions writing the
device at once, and a lock judged stale while a long job still held it). The
V5 port changes three things: the lock lives in this repository's _local/,
staleness is 15 minutes instead of 30, and a takeover needs --reason so the
history file says why.

usage:
  python3 tools/devkit/device_lock.py status
  python3 tools/devkit/device_lock.py acquire --owner lead --purpose "slot switch" [--wait 30]
  python3 tools/devkit/device_lock.py touch --owner lead
  python3 tools/devkit/device_lock.py release --owner lead
  python3 tools/devkit/device_lock.py run --owner lead --purpose "..." -- <cmd ...>
  python3 tools/devkit/device_lock.py hold --owner lead --purpose "..." --minutes 20

exit codes: 0 ok, 2 held by another owner or takeover refused, 3 usage
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import threading
import time
import uuid
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
STALE_SEC = int(os.environ.get("V5_DEVICE_LOCK_STALE", "900"))
HEARTBEAT_SEC = int(os.environ.get("V5_DEVICE_LOCK_HEARTBEAT", "60"))


def local_dir() -> Path:
    return Path(os.environ.get("V5_LOCAL_DIR", str(REPO / "_local")))


def lock_dir() -> Path:
    return local_dir() / "device.lock"


def owner_file() -> Path:
    return lock_dir() / "owner.json"


def history_file() -> Path:
    return local_dir() / "device.lock.history.log"


def now() -> str:
    return time.strftime("%Y-%m-%d %H:%M:%S", time.localtime())


def read_owner() -> dict:
    try:
        return json.loads(owner_file().read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def age_seconds() -> float | None:
    """Seconds since the holder was last seen, or None when the lock cannot be read.

    The owner file mtime is authoritative. An unreadable lock used to report
    age 0 ("fresh", so BUSY forever); it is now *unknown*, and unknown is
    treated as stale so the documented --reason path can recover the device
    (2026-11-22 audit, W8.4).
    """
    for path in (owner_file(), lock_dir()):
        try:
            return time.time() - path.stat().st_mtime
        except OSError:
            continue
    return None


def age_text(age: float | None) -> str:
    return "unknown" if age is None else "%ds" % int(age)


def stale(age: float | None) -> bool:
    """Unknown age counts as stale: an unreadable lock must not be permanent."""
    return age is None or age > STALE_SEC


def pid_alive(pid) -> bool | None:
    """Whether a recorded pid is still running. None when this host cannot tell.

    POSIX answers with signal 0; Windows asks the kernel for the exit code.
    Tests override this; a failed probe is never evidence that the holder is
    gone.
    """
    try:
        pid = int(pid)
    except (TypeError, ValueError):
        return False
    if pid <= 0:
        return False
    if os.name == "nt":
        try:
            import ctypes

            kernel32 = ctypes.windll.kernel32
            handle = kernel32.OpenProcess(0x1000, False, pid)  # QUERY_LIMITED_INFORMATION
            if not handle:
                return False
            try:
                code = ctypes.c_ulong()
                if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)):
                    return None
                return code.value == 259  # STILL_ACTIVE
            finally:
                kernel32.CloseHandle(handle)
        except Exception:
            return None
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return None
    return True


def record(message: str) -> bool:
    """Append one line to the takeover ledger; a failure is loud, never silent."""
    try:
        path = history_file()
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("a", encoding="utf-8") as fh:
            fh.write("%d %s %s\n" % (int(time.time()), now(), message))
        return True
    except OSError as exc:
        print("WARN device_lock: could not write the lock ledger: %s" % exc, file=sys.stderr)
        return False


def status() -> int:
    if not lock_dir().is_dir():
        print("FREE")
        return 0
    owner = read_owner()
    age = age_seconds()
    print(
        "HELD owner=%s purpose=%s age=%s stale=%s"
        % (
            owner.get("owner", "?"),
            owner.get("purpose", "?"),
            age_text(age),
            "YES" if stale(age) else "no",
        )
    )
    return 0


def touch(owner: str | None = None) -> int:
    if not lock_dir().is_dir():
        print("FREE nothing to touch")
        return 0
    held = read_owner()
    if owner and held.get("owner") != owner:
        print("REFUSED held by %s" % held.get("owner", "?"))
        return 2
    held["last_seen"] = now()
    try:
        owner_file().write_text(json.dumps(held, ensure_ascii=False), encoding="utf-8")
        os.utime(owner_file(), None)
    except OSError as exc:
        print("TOUCH-FAIL %s" % exc)
        return 2
    print("TOUCHED owner=%s" % held.get("owner", "?"))
    return 0


def refresh(held: dict, owner: str) -> None:
    """Re-stamp the holder in place with this session's pid and a fresh 'last_seen'."""
    held["owner"] = owner
    held["pid"] = os.getpid()
    held["token"] = uuid.uuid4().hex[:12]
    held["last_seen"] = now()
    owner_file().write_text(json.dumps(held, ensure_ascii=False), encoding="utf-8")
    os.utime(owner_file(), None)


def acquire(owner: str, purpose: str, wait: int = 0, reason: str = "") -> int:
    deadline = time.time() + max(0, wait)
    while True:
        try:
            lock_dir().mkdir(parents=True)
        except FileExistsError:
            held = read_owner()
            age = age_seconds()
            if held.get("owner") == owner:
                # The same name is not the same session (audit W8.4): two
                # concurrent drills with one --owner used to both proceed.
                # This pid, a dead recorded pid, or a stale lock may continue;
                # a live other pid is a concurrent session and is refused.
                live_other = pid_alive(held.get("pid"))
                if stale(age) or held.get("pid") == os.getpid() or live_other is False:
                    refresh(held, owner)
                    print("ALREADY-OWNED age=%s" % age_text(age))
                    return 0
                print(
                    "BUSY owner=%s is held by live pid %s; the same --owner name "
                    "is not the same session" % (owner, held.get("pid", "?"))
                )
                return 2
            if stale(age):
                time.sleep(3)  # second read: a half-written owner file is not staleness
                age = age_seconds()
                if stale(age):
                    if not reason:
                        print(
                            "REFUSED stale lock by %s (age=%s); takeover needs --reason"
                            % (held.get("owner", "?"), age_text(age))
                        )
                        return 2
                    record(
                        "TAKEOVER by=%s from=%s age=%s reason=%s"
                        % (owner, held.get("owner", "?"), age_text(age), reason)
                    )
                    shutil.rmtree(lock_dir(), ignore_errors=True)
                    continue
            if time.time() >= deadline:
                print(
                    "BUSY owner=%s purpose=%s age=%s"
                    % (held.get("owner", "?"), held.get("purpose", "?"), age_text(age))
                )
                return 2
            time.sleep(2)
            continue
        payload = {
            "owner": owner,
            "purpose": purpose,
            "pid": os.getpid(),
            "token": uuid.uuid4().hex[:12],
            "time": now(),
            "last_seen": now(),
        }
        owner_file().write_text(json.dumps(payload, ensure_ascii=False), encoding="utf-8")
        record("ACQUIRE owner=%s purpose=%s" % (owner, purpose))
        print("ACQUIRED owner=%s token=%s" % (owner, payload["token"]))
        return 0


def release(owner: str, token: str = "") -> int:
    if not lock_dir().is_dir():
        print("FREE nothing to release")
        return 0
    held = read_owner()
    if held.get("owner") != owner:
        print("REFUSED held by %s" % held.get("owner", "?"))
        return 2
    # A name is not an identity here either: releasing the lock of a live
    # process under the same name is the theft the lock exists to prevent.
    # The owner's own pid, a matching token, or a dead holder may release.
    if held.get("pid") not in (None, os.getpid()) and pid_alive(held.get("pid")) is not False:
        if not token or token != held.get("token"):
            print(
                "REFUSED owner=%s is held by live pid %s; pass --token from that "
                "session to release it" % (owner, held.get("pid", "?"))
            )
            return 2
    shutil.rmtree(lock_dir(), ignore_errors=True)
    record("RELEASE owner=%s" % owner)
    print("RELEASED owner=%s" % owner)
    return 0


class Heartbeat:
    """Keep the lock fresh while a long command runs.

    A heartbeat that dies silently is worse than none: the wrapped command
    keeps running while the lock becomes legally takeable (audit W8.4). A
    failed beat is recorded, printed, and stops the thread; `run` reports it.
    """

    def __init__(self, owner: str):
        self.owner = owner
        self.stop = threading.Event()
        self.failed = ""
        self.thread = threading.Thread(target=self._loop, daemon=True)

    def _beat(self) -> bool:
        return touch(self.owner) == 0

    def _loop(self) -> None:
        while not self.stop.wait(HEARTBEAT_SEC):
            try:
                ok = self._beat()
            except Exception as exc:  # a dead thread must not look alive
                ok, self.failed = False, "heartbeat raised %s" % exc
            if not ok:
                self.failed = self.failed or "heartbeat could not refresh the lock"
                record("HEARTBEAT-FAIL owner=%s: %s" % (self.owner, self.failed))
                print(
                    "WARN device_lock: %s (owner=%s)" % (self.failed, self.owner),
                    file=sys.stderr,
                )
                return

    def __enter__(self) -> "Heartbeat":
        self.thread.start()
        return self

    def __exit__(self, *_exc) -> None:
        self.stop.set()
        if self.thread.is_alive():
            self.thread.join(timeout=2.0)


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status", help="show the current holder")
    acq = sub.add_parser("acquire", help="take the lock")
    acq.add_argument("--owner", required=True)
    acq.add_argument("--purpose", default="")
    acq.add_argument("--wait", type=int, default=0)
    acq.add_argument("--reason", default="", help="required to take over a stale lock")
    tch = sub.add_parser("touch", help="refresh the holder timestamp")
    tch.add_argument("--owner", required=True)
    rel = sub.add_parser("release", help="release the lock you hold")
    rel.add_argument("--owner", required=True)
    rel.add_argument("--token", default="", help="the token printed by acquire (another live session)")
    run = sub.add_parser("run", help="hold the lock while running one command")
    run.add_argument("--owner", required=True)
    run.add_argument("--purpose", default="")
    run.add_argument("--wait", type=int, default=0)
    run.add_argument("--reason", default="")
    run.add_argument("argv", nargs=argparse.REMAINDER)
    hold = sub.add_parser("hold", help="hold the lock for N minutes with a heartbeat")
    hold.add_argument("--owner", required=True)
    hold.add_argument("--purpose", default="")
    hold.add_argument("--minutes", type=float, default=15.0)
    args = ap.parse_args()

    if args.cmd == "status":
        return status()
    if args.cmd == "acquire":
        return acquire(args.owner, args.purpose, args.wait, args.reason)
    if args.cmd == "touch":
        return touch(args.owner)
    if args.cmd == "release":
        return release(args.owner, args.token)
    if args.cmd == "run":
        argv = list(args.argv)
        if argv and argv[0] == "--":
            argv = argv[1:]
        if not argv:
            print("run: missing command after --")
            return 3
        rc = acquire(args.owner, args.purpose or " ".join(argv[:2]), args.wait, args.reason)
        if rc != 0:
            return rc
        heartbeat = Heartbeat(args.owner)
        try:
            with heartbeat:
                rc = subprocess.call(argv)
        finally:
            release(args.owner)
        if heartbeat.failed:
            # The command ran, but it did not run under a fresh lock. Say so
            # and make the exit code name the lock, not only the command.
            print(
                "WARN device_lock: the command ran while the lock heartbeat had "
                "failed: %s" % heartbeat.failed,
                file=sys.stderr,
            )
            return rc if rc != 0 else 2
        return rc
    if args.cmd == "hold":
        rc = acquire(args.owner, args.purpose, 0)
        if rc != 0:
            return rc
        end = time.time() + args.minutes * 60
        try:
            while time.time() < end:
                time.sleep(min(HEARTBEAT_SEC, max(1.0, end - time.time())))
                if touch(args.owner) != 0:
                    record("HEARTBEAT-FAIL owner=%s: hold could not refresh" % args.owner)
                    print(
                        "WARN device_lock: hold could not refresh the lock; stopping",
                        file=sys.stderr,
                    )
                    return 2
        finally:
            release(args.owner)
        return 0
    return 3


if __name__ == "__main__":
    sys.exit(main())
