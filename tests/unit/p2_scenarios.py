#!/usr/bin/env python3
"""Host-side integration measurements for the V5 P2 service plane.

Runs in the proving venue (Linux; tools/test/v5t.py finds it) and writes a
JSON report. This script drives the real binaries; the assertions live in
test_p2_services.py (the deterministic scenarios) and test_p2_contracts.py
(the real-time ones, against a guard band).

Measured facts:
  - respawn delay after kill -9 of a supervised child (contract <= 5 s)
  - state publish latency after SET (contract <= 1 s)
  - health detection delay for a stopped service (contract <= 1 s)
  - logd disk-watermark alert delay (contract <= 2 s)
  - SIGHUP reload, rotation, config backup/restore, v5ctl status/diag
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import traceback
from pathlib import Path

REPORT_VERSION = 1


def now_ms() -> float:
    return time.monotonic() * 1000.0


def wait_until(predicate, timeout_s: float, interval_s: float = 0.02):
    """Return (ok, elapsed_ms) once predicate() is truthy."""
    start = now_ms()
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            if predicate():
                return True, now_ms() - start
        except Exception:
            pass
        time.sleep(interval_s)
    return False, now_ms() - start


def unix_request(path: Path, line: str, timeout: float = 2.0) -> str:
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    try:
        sock.connect(str(path))
        sock.sendall(line.encode() + b"\n")
        buf = b""
        while b"\n" not in buf:
            chunk = sock.recv(65536)
            if not chunk:
                break
            buf += chunk
        return buf.split(b"\n", 1)[0].decode(errors="replace")
    finally:
        sock.close()


def read_json(path: Path):
    with path.open(encoding="utf-8") as fh:
        return json.load(fh)


def request_or_empty(path: Path, line: str) -> str:
    """A request to a sink that may never have started: '' rather than a raise,
    so a sink that refused its arguments fails its checks, not the scenario."""
    try:
        return unix_request(path, line)
    except OSError:
        return ""


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


class Child:
    def __init__(self, name: str, cmd, log_path: Path):
        self.name = name
        self.log_path = log_path
        self.log = log_path.open("wb")
        self.proc = subprocess.Popen(cmd, stdout=self.log, stderr=subprocess.STDOUT, cwd=str(Path.cwd()))
        self.pid = self.proc.pid

    def stop(self, sig=signal.SIGTERM, timeout: float = 5.0) -> None:
        if self.proc.poll() is None:
            try:
                self.proc.send_signal(sig)
            except ProcessLookupError:
                pass
            try:
                self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                try:
                    self.proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    pass
        try:
            self.log.close()
        except Exception:
            pass


class Scenario:
    def __init__(self, bin_dir: Path):
        self.bin = bin_dir
        self.tmp = Path(tempfile.mkdtemp(prefix="v5-p2-scen-"))
        self.children: list[Child] = []

    def path(self, *parts) -> Path:
        p = self.tmp.joinpath(*parts)
        p.parent.mkdir(parents=True, exist_ok=True)
        return p

    def start(self, name: str, *args) -> Child:
        exe = self.bin / name
        child = Child(name, [str(exe), *[str(a) for a in args]], self.path("logs", name + ".out"))
        self.children.append(child)
        return child

    def cleanup(self) -> None:
        for child in reversed(self.children):
            child.stop()
        self.children.clear()


def scenario_state(s: Scenario) -> dict:
    state_dir = s.path("state")
    state_dir.mkdir(parents=True, exist_ok=True)
    sock = state_dir / "state.sock"
    child = s.start("v5state", "--state-dir", state_dir, "--socket", sock, "--no-events")
    ok, _ = wait_until(lambda: unix_request(sock, "PING") == "OK", 5)
    if not ok:
        raise RuntimeError("v5state socket did not become ready")

    t0 = now_ms()
    reply = unix_request(sock, "SET services.probe.state=running")
    ok, waited = wait_until(
        lambda: read_json(state_dir / "state.json").get("facts", {}).get("services.probe.state") == "running",
        3,
    )
    publish_ms = now_ms() - t0
    state = read_json(state_dir / "state.json")
    sections = [k for k in ("services", "network", "wifi", "modem", "health") if k in state]

    get_reply = unix_request(sock, "GET services.probe.state")
    dump_reply = unix_request(sock, "DUMP")
    state_reply = unix_request(sock, "STATE")
    stats_reply = unix_request(sock, "STATS")
    del_reply = unix_request(sock, "DEL services.probe.state")
    del_check = unix_request(sock, "GET services.probe.state")
    publish_reply = unix_request(sock, "PUBLISH")
    unknown_reply = unix_request(sock, "NOPE")

    # ADR-0033: generation counts content, not traffic. A re-SET of the value
    # already stored must not move it; a changed value must.
    noop_set = unix_request(sock, "SET services.probe2.hold=steady")
    gen_before = unix_request(sock, "DUMP")
    unix_request(sock, "SET services.probe2.hold=steady")
    gen_noop = unix_request(sock, "DUMP")
    unix_request(sock, "SET services.probe2.hold=moved")
    gen_moved = unix_request(sock, "DUMP")

    child.stop()
    s.children.remove(child)

    # P1 -> v1 migration: keep facts and continue the generation.
    legacy = state_dir / "state.json"
    legacy.write_text(
        json.dumps(
            {
                "schema": "v5.state.v1",
                "generation": 41,
                "boot_id": "legacy-boot",
                "updated_at": "2026-01-01T00:00:00Z",
                "facts": {"a.b": "v", "c": "d"},
            }
        ),
        encoding="utf-8",
    )
    init = subprocess.run(
        [str(s.bin / "v5state"), "--state-dir", str(state_dir), "--socket", str(sock), "--no-events", "--init-only"],
        capture_output=True,
        text=True,
        timeout=20,
    )
    migrated = read_json(legacy)

    return {
        "schema": state.get("schema"),
        "sections": sections,
        "publish_ok": ok,
        "publish_ms": round(publish_ms, 1),
        "get_reply": get_reply,
        "dump_reply": dump_reply,
        "state_reply_prefix": state_reply[:2],
        "stats_ok": stats_reply.startswith("OK {"),
        "del_reply": del_reply,
        "del_check": del_check,
        "publish_reply_prefix": publish_reply[:2],
        "unknown_reply": unknown_reply,
        "noop_set_reply": noop_set,
        "gen_before": gen_before,
        "gen_noop": gen_noop,
        "gen_moved": gen_moved,
        "migration_rc": init.returncode,
        "migration_generation": migrated.get("generation"),
        "migration_fact": migrated.get("facts", {}).get("a.b"),
        "publish_us": state.get("publish_us"),
    }


def scenario_super(s: Scenario) -> dict:
    services = s.path("super", "services")
    services.mkdir(parents=True, exist_ok=True)
    state_dir = s.path("super", "state")
    state_dir.mkdir(parents=True, exist_ok=True)
    logs = s.path("super", "logs")
    logs.mkdir(parents=True, exist_ok=True)
    state_sock = state_dir / "state.sock"
    log_sock = logs / "log.sock"
    super_sock = s.path("super", "super.sock")

    (services / "dummy.svc").write_text(
        "name = dummy\nexec = /bin/sleep\nargs = 30\nrespawn = always\n"
        "backoff_base_ms = 200\nbackoff_max_ms = 5000\nstable_ms = 500\n"
        "stop_timeout_ms = 1000\n",
        encoding="utf-8",
    )
    # ADR-0036: a probed service gates its dependents on readiness, not on
    # "the child exists". latebind binds its socket only after a sleep, so a
    # dependent that starts before that would be the old false guarantee.
    late_sock = services / "late.sock"
    late_state = s.path("super", "late-state")
    late_state.mkdir(parents=True, exist_ok=True)
    late_script = s.path("super", "latebind.sh")
    late_script.write_text(
        "#!/bin/sh\nsleep 1.2\nexec '" + str(s.bin / "v5state") + "'"
        " --state-dir '" + str(late_state) + "' --socket '" + str(late_sock) + "' --no-events\n",
        encoding="utf-8",
    )
    late_script.chmod(0o755)
    (services / "latebind.svc").write_text(
        "name = latebind\nexec = " + str(late_script) + "\nprobe = socket:" + str(late_sock) +
        "\nrespawn = always\nbackoff_base_ms = 100\nstable_ms = 20000\n",
        encoding="utf-8",
    )
    (services / "probe_gate.svc").write_text(
        "name = probe_gate\nexec = /bin/sleep\nargs = 32\ndepends = latebind\n"
        "respawn = always\nbackoff_base_ms = 100\n",
        encoding="utf-8",
    )
    # A service that never learned about v5logd: its stderr must still reach
    # the record through the supervisor's pipe, tagged with the unit name.
    # The words carry the level it has none of: the line that says it failed
    # is a warn and reaches the important sink; a counter at zero is not a
    # failure. (The box, 2026-12-05: 330 real failures in three days spent
    # their whole life as info in the rolling window.)
    chatty = s.path("super", "chatty.sh")
    chatty.write_text(
        "#!/bin/sh\n"
        "echo \"operation failed: no route\" >&2\n"
        "echo \"probe: 10.0.0.1 is up (ok 3 / fail 0), applying\" >&2\n"
        "for i in 1 2 3; do echo \"chatty-line-$i\" >&2; sleep 0.2; done\n"
        "sleep 30\n",
        encoding="utf-8",
    )
    chatty.chmod(0o755)
    # exec + args, not exec=<script>: the kernel's shebang would make the
    # real argv ("/bin/sh", script) differ from the manifest's identity and
    # v5ctl diag would rightly flag it.
    (services / "chatty.svc").write_text(
        "name = chatty\nexec = /bin/sh\nargs = " + str(chatty) + "\nrespawn = always\n"
        "backoff_base_ms = 100\nstable_ms = 20000\n",
        encoding="utf-8",
    )
    # A unit that dies by a signal: the crash is named, gets the level a
    # crash gets, and is kept in the crash sink. Until 2026-12-05 this was
    # "crashy exited status=11" at info - and on this kernel, with no coredump
    # support, that line was the only evidence the crash ever left.
    (services / "crashy.svc").write_text(
        "name = crashy\nexec = /bin/sleep\nargs = 33\nrespawn = always\n"
        "backoff_base_ms = 100\nstable_ms = 20000\n",
        encoding="utf-8",
    )
    # A oneshot that fails is worth seven days; a service that keeps failing
    # is an error. Two scripts, because diag judges an identity by argv.
    fail3 = s.path("super", "fail3.sh")
    fail3.write_text("#!/bin/sh\nexit 3\n", encoding="utf-8")
    fail3.chmod(0o755)
    fail4 = s.path("super", "fail4.sh")
    fail4.write_text("#!/bin/sh\nexit 4\n", encoding="utf-8")
    fail4.chmod(0o755)
    (services / "oneshot.svc").write_text(
        "name = oneshot\nexec = /bin/sh\nargs = " + str(fail3) + "\nrespawn = never\n",
        encoding="utf-8",
    )
    (services / "fails.svc").write_text(
        "name = fails\nexec = /bin/sh\nargs = " + str(fail4) + "\nrespawn = on-failure\n"
        "backoff_base_ms = 1000\nbackoff_max_ms = 5000\nstable_ms = 20000\n",
        encoding="utf-8",
    )
    s.start("v5state", "--state-dir", state_dir, "--socket", state_sock, "--no-events")
    s.start("v5logd", "--log-dir", logs, "--socket", log_sock, "--state-socket", state_sock,
            "--alert-file", logs / "alert.json", "--min-free", "1")
    super_child = s.start("v5super", "--manifest-dir", services, "--socket", super_sock,
                          "--state-socket", state_sock, "--log-socket", log_sock)

    def status():
        reply = unix_request(super_sock, "STATUS")
        if not reply.startswith("OK "):
            return None
        return json.loads(reply[3:])

    ok, _ = wait_until(lambda: (status() or {}).get("services", {}).get("dummy", {}).get("pid", 0) > 0, 8)
    if not ok:
        raise RuntimeError("supervisor did not start the dummy service")
    pid1 = status()["services"]["dummy"]["pid"]

    # ADR-0036 window: sample while latebind is still sleeping. The
    # dependent must never run beside an unready dependency, and must run
    # after readiness - the exact guarantee depends used to claim falsely.
    probe_saw_unready = False
    probe_violation = False
    probe_ready_at = None
    probe_gate_at = None
    t_probe = now_ms()
    while now_ms() - t_probe < 4000:
        svcs = (status() or {}).get("services", {})
        late = svcs.get("latebind", {})
        gate = svcs.get("probe_gate", {})
        if late.get("state") == "running" and late.get("ready", 0) == 0:
            probe_saw_unready = True
        if gate.get("pid", 0) > 0 and late.get("ready", 0) == 0:
            probe_violation = True
        if probe_ready_at is None and late.get("ready", 0) == 1:
            probe_ready_at = now_ms() - t_probe
        if probe_gate_at is None and gate.get("pid", 0) > 0:
            probe_gate_at = now_ms() - t_probe
        if probe_ready_at is not None and probe_gate_at is not None:
            break
        time.sleep(0.05)

    t0 = now_ms()
    os.kill(pid1, signal.SIGKILL)
    ok, waited = wait_until(
        lambda: (status() or {}).get("services", {}).get("dummy", {}).get("pid", 0) not in (0, pid1), 8
    )
    respawn_ms = now_ms() - t0
    pid2 = (status() or {}).get("services", {}).get("dummy", {}).get("pid", 0)

    # A crash, as the kernel reports one to its parent: the wait status says
    # "signal 11", and nothing else ever will.
    crashy_pid = (status() or {}).get("services", {}).get("crashy", {}).get("pid", 0)
    if crashy_pid > 0:
        os.kill(crashy_pid, signal.SIGSEGV)

    # SIGHUP reload picks up a new manifest.
    (services / "dummy2.svc").write_text(
        "name = dummy2\nexec = /bin/sleep\nargs = 31\nrespawn = always\nbackoff_base_ms = 100\n",
        encoding="utf-8",
    )
    os.kill(super_child.pid, signal.SIGHUP)
    reload_ok, _ = wait_until(
        lambda: (status() or {}).get("services", {}).get("dummy2", {}).get("state") == "running", 8
    )

    restart_reply = unix_request(super_sock, "RESTART dummy2")
    restart_ok, _ = wait_until(
        lambda: (status() or {}).get("services", {}).get("dummy2", {}).get("restarts", 0) >= 1, 8
    )
    stop_reply = unix_request(super_sock, "STOP dummy2")
    stop_ok, _ = wait_until(
        lambda: (status() or {}).get("services", {}).get("dummy2", {}).get("state") == "stopped", 8
    )
    start_reply = unix_request(super_sock, "START dummy2")
    start_ok, _ = wait_until(
        lambda: (status() or {}).get("services", {}).get("dummy2", {}).get("state") == "running", 8
    )

    def bus_facts():
        try:
            return read_json(state_dir / "state.json").get("facts", {})
        except Exception:
            return {}

    # The bus republishes on its own cadence, and a single read lands on
    # whatever it holds: a shared CI runner read "backoff" here on 2026-11-28
    # for a service that was running. Every other observation in this
    # scenario is waited for; the two facts are too.
    settled, _ = wait_until(
        lambda: (bus_facts().get("services.dummy.state") == "running"
                 and bus_facts().get("super.state") == "running"), 5
    )
    state_facts = bus_facts()
    state_facts["settled"] = settled

    child_stderr_ok, _ = wait_until(
        lambda: (logs / "messages.log").exists() and
        "chatty-line-1" in read_text(logs / "messages.log") and
        "\"src\":\"chatty\"" in read_text(logs / "messages.log"), 6)

    # The deaths are recorded before the supervisor is killed: each in the
    # main sink at its level, and in the sink that keeps it for days.
    def sink_text(name):
        path = logs / name
        return read_text(path) if path.exists() else ""

    def line_at(text, needle, level):
        return any(needle in line and '"level":"%s"' % level in line
                   for line in text.splitlines())

    deaths_ok, _ = wait_until(
        lambda: line_at(sink_text("messages.log"), "crashy killed by SIGSEGV (11", "crit") and
        line_at(sink_text("messages.log"), "fails exited 4 after", "error") and
        line_at(sink_text("messages.log"), "oneshot exited 3 after", "warn") and
        line_at(sink_text("messages.log"), "operation failed: no route", "warn"), 8)
    messages = sink_text("messages.log")
    critical = sink_text("critical.log")
    important = sink_text("important.log")
    intake_path = super_sock.parent / "incidents.intake"
    # The intake is a second writer and can land after the log lines above:
    # a shared runner read it too early on 2026-12-07 and called a real crash
    # missing. Every observation in this scenario is waited for.
    intake_ok, _ = wait_until(
        lambda: intake_path.exists() and "SEV2\tprocess\tcrashy" in read_text(intake_path), 8)
    intake = read_text(intake_path) if intake_path.exists() else ""
    deaths = {
        "deaths_recorded": deaths_ok,
        "crash_named_crit": line_at(messages, "crashy killed by SIGSEGV (11", "crit"),
        "crash_in_critical": line_at(critical, "crashy killed by SIGSEGV (11", "crit"),
        "crash_in_intake": intake_ok and "SEV2\tprocess\tcrashy" in intake,
        "exit_is_error": line_at(messages, "fails exited 4 after", "error"),
        "exit_in_important": line_at(important, "fails exited 4 after", "error"),
        "oneshot_failure_is_warn": line_at(messages, "oneshot exited 3 after", "warn"),
        "failed_text_is_warn": line_at(messages, "operation failed: no route", "warn"),
        "failed_text_in_important": "operation failed: no route" in important,
        "zero_counter_stays_info": line_at(messages, "ok 3 / fail 0", "info"),
        "zero_counter_not_important": "ok 3 / fail 0" not in important,
    }
    # diag judges every manifest by "exactly one process": a oneshot that has
    # done its work, and a unit between two back-to-back runs, are not that.
    (services / "oneshot.svc").unlink(missing_ok=True)
    (services / "fails.svc").unlink(missing_ok=True)

    # Supervisor crash: children must not outlive it (PR_SET_PDEATHSIG), and a
    # replacement supervisor must bring the set back without duplicates.
    os.kill(super_child.pid, signal.SIGKILL)
    super_child.proc.wait(timeout=5)

    def exact_argv_count(want):
        count = 0
        for entry in os.listdir("/proc"):
            if not entry.isdigit():
                continue
            try:
                with open("/proc/" + entry + "/cmdline", "rb") as fh:
                    raw = fh.read()
            except OSError:
                continue
            argv = [part.decode(errors="replace") for part in raw.split(b"\\0") if part]
            if argv == want:
                count += 1
        return count

    children_gone, _ = wait_until(
        lambda: exact_argv_count(["/bin/sleep", "30"]) == 0 and exact_argv_count(["/bin/sleep", "31"]) == 0,
        3,
    )
    t0 = now_ms()
    super_child2 = s.start("v5super", "--manifest-dir", services, "--socket", super_sock,
                           "--state-socket", state_sock, "--log-socket", log_sock)
    super_back, waited = wait_until(
        lambda: (status() or {}).get("services", {}).get("dummy", {}).get("state") == "running"
        and (status() or {}).get("services", {}).get("dummy2", {}).get("state") == "running",
        8,
    )
    super_restart_ms = now_ms() - t0
    # The supervisor's own death: init respawns it and says nothing, so the
    # next instance says it - a crash like any other, at the level a crash gets.
    restart_ok, _ = wait_until(
        lambda: line_at(sink_text("messages.log"),
                        "supervisor restarted: the previous instance", "crit"), 6)
    intake = read_text(intake_path) if intake_path.exists() else ""
    deaths["supervisor_restart_is_crit"] = restart_ok
    deaths["supervisor_restart_in_intake"] = "SEV1\tprocess\tv5super" in intake
    # A7: a service that leaves the roster retires its facts. The bus cannot
    # know who owns a key, so the producer does the DEL; without it the last
    # state lives for the boot's life. Done after the crash block because a
    # supervisor's own restart legitimately re-reads the roster.
    def facts_now():
        try:
            return read_json(state_dir / "state.json").get("facts", {})
        except Exception:
            return {}

    dummy2_fact_before, _ = wait_until(
        lambda: "services.dummy2.state" in facts_now(), 5
    )
    (services / "dummy2.svc").unlink()
    os.kill(super_child2.pid, signal.SIGHUP)
    retired_ok, _ = wait_until(
        lambda: "services.dummy2.state" not in facts_now(), 8
    )
    # The two ADR-0036 stubs are venue-only and their wrapper-exec argv is
    # not the manifest's identity (latebind execs v5state; probe_gate is a
    # sleep). The diag's exact-argv scan would rightly flag that, and
    # duplicate prevention is not what this diag call checks - so they leave
    # the manifest dir first.
    (services / "latebind.svc").unlink(missing_ok=True)
    (services / "probe_gate.svc").unlink(missing_ok=True)
    diag = subprocess.run(
        [str(s.bin / "v5ctl"), "--state-dir", str(state_dir), "--state-socket", str(state_sock),
         "--super-socket", str(super_sock), "--log-socket", str(log_sock),
         "--manifest-dir", str(services), "diag"],
        capture_output=True, text=True, timeout=20,
    )
    del super_child2

    return {
        "child_stderr_ok": child_stderr_ok,
        "super_kill_children_gone": children_gone,
        "super_kill_restart_ok": super_back,
        "super_kill_restart_ms": round(super_restart_ms, 1),
        "super_kill_no_duplicates": diag.returncode == 0,
        "respawn_ok": ok,
        "respawn_ms": round(respawn_ms, 1),
        "pid_before": pid1,
        "pid_after": pid2,
        "reload_ok": reload_ok,
        "restart_reply": restart_reply,
        "restart_ok": restart_ok,
        "stop_reply": stop_reply,
        "stop_ok": stop_ok,
        "start_reply": start_reply,
        "start_ok": start_ok,
        "dummy2_fact_before": dummy2_fact_before,
        "retired_ok": retired_ok,
        "state_facts_settled": settled,
        "state_fact_dummy": state_facts.get("services.dummy.state"),
        "state_fact_super": state_facts.get("super.state"),
        "probe_saw_unready": probe_saw_unready,
        "probe_violation": probe_violation,
        "probe_ready_at_ms": probe_ready_at,
        "probe_gate_at_ms": probe_gate_at,
        "state_fact_latebind_ready": state_facts.get("services.latebind.ready"),
        **deaths,
    }


def scenario_health(s: Scenario) -> dict:
    """The health plane against the real daemons: a registry row sees a kill.

    v5health no longer reads manifests to *find* its checks - the checks are
    rows in a registry (ADR-0018) - but a process row judges the cmdline the
    unit's manifest declares, so the venue has to write those manifests: the
    two probe units are two names (copies of sleep), not one binary with two
    argument sets, and the observer's own row is resolved from a third
    manifest that spells out exactly how this test starts it.
    """
    base = s.path("health")
    services = base / "services"
    services.mkdir(parents=True, exist_ok=True)
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    logs = base / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    state_sock = state_dir / "state.sock"
    log_sock = logs / "log.sock"
    super_sock = base / "super.sock"
    health_file = base / "health.json"
    incidents = base / "incidents.tsv"
    keeper = base / "keeper"
    prober = base / "prober"
    shutil.copyfile("/bin/sleep", keeper)
    keeper.chmod(0o755)
    shutil.copyfile("/bin/sleep", prober)
    prober.chmod(0o755)

    (services / "svc_keep.svc").write_text(
        "name = svc_keep\nexec = " + str(keeper) + "\nargs = 30\nrespawn = always\n"
        "backoff_base_ms = 200\nstable_ms = 500\nstop_timeout_ms = 1000\n",
        encoding="utf-8",
    )
    (services / "svc_probe.svc").write_text(
        "name = svc_probe\nexec = " + str(prober) + "\nargs = 31\nrespawn = never\n"
        "stop_timeout_ms = 1000\n",
        encoding="utf-8",
    )
    # A process row judges the cmdline the unit's manifest declares, so the
    # judge is pointed at the venue's manifest tree. The observer's own row is
    # not here: its cmdline carries eight options and a manifest args line is
    # under 128 characters, so that row is probed directly by
    # scenario_health_self_attestation instead.
    checks = base / "checks.tsv"
    health_args = ["--checks", checks, "--state-dir", state_dir, "--state-socket", state_sock,
                   "--super-socket", super_sock, "--health-file", health_file,
                   "--incident-file", incidents, "--tick-ms", "100",
                   "--services-dir", services]
    checks.write_text(
        "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\tstaleness_ms\t"
        "dwell_ms\tcoalesce_ms\tsev\tverb\tverb_budget\texcludes\n"
        "service.svc_keep\tprocess\tL1\tpresent\tproc:svc_keep\t-\t200\t-\t-\t400\t-\tSEV2\t"
        "restart:svc_keep\t2/3600\t-\n"
        "service.svc_probe\tprocess\tL3\tpresent\tproc:svc_probe\t-\t200\t-\t-\t400\t-\tSEV3\t"
        "none\t-\t-\n"
        "bus.snapshot\tresource\tL1\tlt:15000\tage:" + str(state_dir / "state.json") +
        "\tv5state\t200\t-\t0\t400\t-\tSEV2\tnone\t-\t-\n"
        "table.rejected\tclaim\tL2\teq:0\tstats:rejected\t-\t100\t-\t0\t0\t-\tSEV2\t"
        "none\t-\t-\n"
        # A15: an L3 row that declines to claim (a fact never published) must
        # not hold the top signal at unknown.
        "demo.claim\tclaim\tL3\teq:ok\tfact:demo.absent\tv5state\t100\t-\t0\t0\t-\tSEV3\t"
        "none\t-\t-\n",
        encoding="utf-8",
    )
    s.start("v5state", "--state-dir", state_dir, "--socket", state_sock, "--no-events")
    s.start("v5logd", "--log-dir", logs, "--socket", log_sock, "--state-socket", state_sock,
            "--alert-file", logs / "alert.json", "--min-free", "1")
    s.start("v5super", "--manifest-dir", services, "--socket", super_sock,
            "--state-socket", state_sock, "--log-socket", log_sock)
    health_child = s.start("v5health", *health_args)

    def checks_json():
        return read_json(health_file).get("checks", {})

    ok, _ = wait_until(
        lambda: checks_json().get("service.svc_probe", {}).get("value") == "ok", 10
    )
    if not ok:
        raise RuntimeError("health never reported svc_probe healthy")

    # A15: the idle L3 row (demo.claim) stays unknown; the top signal must be
    # ok instead of following it down to unknown for the box's life.
    def overall_now():
        try:
            return read_json(health_file).get("overall")
        except Exception:
            return None

    healthy_overall, _ = wait_until(lambda: overall_now() == "ok", 10)
    overall_healthy = overall_now()

    def pid_of(name):
        reply = unix_request(super_sock, "STATUS " + name)
        return json.loads(reply[3:])["pid"] if reply.startswith("OK ") else 0

    pid = pid_of("svc_probe")
    t0 = now_ms()
    os.kill(pid, signal.SIGKILL)
    detected, waited = wait_until(
        lambda: checks_json().get("service.svc_probe", {}).get("value") == "down", 5
    )
    detect_ms = now_ms() - t0
    # A3: the bus's own refusals are a health claim. An invalid SET is refused
    # with an ERR no producer reads; the row must see it without asking STATS.
    unix_request(state_sock, "SET Bad-Key=x")
    rejected_seen, _ = wait_until(
        lambda: checks_json().get("table.rejected", {}).get("value") == "down", 5
    )
    rejected_row = checks_json().get("table.rejected", {})
    snapshot = read_json(health_file)
    ledger = read_text(incidents) if incidents.exists() else ""
    health_child.stop()
    s.children.remove(health_child)
    return {
        "ready": ok,
        "detect_ok": detected,
        "detect_ms": round(detect_ms, 1),
        "overall": snapshot.get("overall"),
        "counts": snapshot.get("counts"),
        "svc_probe": snapshot.get("checks", {}).get("service.svc_probe", {}),
        "svc_keep": snapshot.get("checks", {}).get("service.svc_keep", {}),
        "ledger_has_down": "service.svc_probe" in ledger and "->down" in ledger,
        "ledger_lines": len([line for line in ledger.splitlines() if line.strip()]),
        "plane_started": "plane.started" in ledger,
        "rejected_seen": rejected_seen,
        "rejected_row": rejected_row,
        "overall_healthy": overall_healthy,
    }


def scenario_health_verdict(s: Scenario) -> dict:
    """One fact, one verdict (2026-11-18).

    The 2026-11-17 soak ended with every sample reading unknown for three hours
    and no ledger row for any of it, because the plane had restarted while the
    producers were still failing (boot 2b042847 -> 3fdb90dd at up=234 s). This
    scenario pins the contract against the real daemons - the judge's three
    defects, not the soak's whole history:

    1. a producer that publishes the plane's own word "unknown" ("I have no
       claim") used to read down - eq: compared strings;
    2. a fact that disappears reads unknown (not down, not a crash);
    3. a plane that restarts while a producer is already failing used to read
       unknown for ever, because the assembly mask was unbounded. It now
       commits the honest value once its own dwell has passed and records it.
    """
    base = s.path("health_verdict")
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    sock = state_dir / "state.sock"
    health_file = base / "health.json"
    incidents = base / "incidents.tsv"
    checks = base / "checks.tsv"
    checks.write_text(
        "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\t"
        "staleness_ms\tdwell_ms\tcoalesce_ms\tsev\tverb\tverb_budget\texcludes\n"
        "bus.claim\tclaim\tL3\teq:ok\tfact:test.state\tv5state\t100\t-\t0\t300\t-\t"
        "SEV3\tnone\t-\t-\n"
        "bus.wire\tclaim\tL3\teq:up\tfact:test.wire\tv5state\t100\t-\t0\t300\t-\t"
        "SEV3\tnone\t-\t-\n",
        encoding="utf-8",
    )
    s.start("v5state", "--state-dir", state_dir, "--socket", sock, "--no-events")
    ok, _ = wait_until(lambda: unix_request(sock, "PING") == "OK", 5)
    if not ok:
        raise RuntimeError("v5state socket did not become ready")

    def health_args():
        return ["--checks", checks, "--state-dir", state_dir, "--state-socket", sock,
                "--health-file", health_file, "--incident-file", incidents,
                "--tick-ms", "100"]

    def verdict(row: str) -> str:
        # The file does not exist until the plane's first pass: a wait_until
        # predicate must answer "not yet", not raise.
        try:
            checks_now = read_json(health_file).get("checks", {})
        except (OSError, ValueError):
            return ""
        return (checks_now.get(row) or {}).get("value", "")

    child = s.start("v5health", *health_args())
    ok, _ = wait_until(lambda: verdict("bus.claim") == "unknown", 5)
    if not ok:
        raise RuntimeError("health never rendered an unknown start: " + str(verdict("bus.claim")))

    # 1. a failing fact is down - and it is recorded.
    unix_request(sock, "SET test.state=failed")
    down_ok, _ = wait_until(lambda: verdict("bus.claim") == "down", 5)
    first_ledger = read_text(incidents) if incidents.exists() else ""

    # 2. the plane's own word is no claim: "unknown" is never down.
    unix_request(sock, "SET test.wire=unknown")
    time.sleep(1.0)
    wire_flap = verdict("bus.wire")

    # 3. a restart while the producer is still failing commits the honest value
    #    again instead of reading unknown for ever (the unbounded mask).
    child.stop(sig=signal.SIGKILL)
    s.children.remove(child)
    child = s.start("v5health", *health_args())
    recovered, waited = wait_until(lambda: verdict("bus.claim") == "down", 5)
    ledger = read_text(incidents) if incidents.exists() else ""

    # 4. and a fact that goes away reads unknown - no crash, no down.
    unix_request(sock, "DEL test.state")
    gone, _ = wait_until(lambda: verdict("bus.claim") == "unknown", 5)

    return {
        "down_from_failing_fact": down_ok,
        "first_ledger_has_row": "bus.claim" in first_ledger and "->down" in first_ledger,
        "unknown_is_no_claim": wire_flap == "unknown",
        "unknown_wire_value": wire_flap,
        "down_after_restart": recovered,
        "down_after_restart_ms": round(waited, 1),
        "ledger_rows": len([line for line in ledger.splitlines() if line.strip()]),
        "absent_fact_is_unknown": gone,
    }


def scenario_health_generation(s: Scenario) -> dict:
    """ADR-0033: the snapshot re-parse is generation-gated, freshness is the
    plane answering, and the roster walks /proc only for due rows.

    Three contracts against the real daemons:
      1. an idle bus does not re-parse - cycles advance, parses do not, and
         the roster never walks a registry with no process rows past its
         seed pass;
      2. a changed fact still reaches the verdict through the gate;
      3. a dead state plane unknowns its fact rows at once, with the reason
         in the detail - not only after a staleness bound.
    """
    base = s.path("health_gen")
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    sock = state_dir / "state.sock"
    health_file = base / "health.json"
    incidents = base / "incidents.tsv"
    checks = base / "checks.tsv"
    # bus.wire carries a huge staleness bound on purpose: only the plane
    # going quiet (not a slow snapshot) may unknown it in this scenario.
    checks.write_text(
        "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\t"
        "staleness_ms\tdwell_ms\tcoalesce_ms\tsev\tverb\tverb_budget\texcludes\n"
        "bus.claim\tclaim\tL3\teq:ok\tfact:test.state\tv5state\t500\t-\t0\t300\t-\t"
        "SEV3\tnone\t-\t-\n"
        "bus.wire\tclaim\tL3\teq:up\tfact:test.wire\tv5state\t500\t-\t90000\t300\t-\t"
        "SEV3\tnone\t-\t-\n",
        encoding="utf-8",
    )
    state_child = s.start("v5state", "--state-dir", state_dir, "--socket", sock, "--no-events")
    ok, _ = wait_until(lambda: unix_request(sock, "PING") == "OK", 5)
    if not ok:
        raise RuntimeError("v5state socket did not become ready")
    unix_request(sock, "SET test.state=ok")
    unix_request(sock, "SET test.wire=up")

    child = s.start("v5health", "--checks", checks, "--state-dir", state_dir,
                    "--state-socket", sock, "--health-file", health_file,
                    "--incident-file", incidents, "--tick-ms", "100")

    def snapshot_doc():
        try:
            return read_json(health_file)
        except (OSError, ValueError):
            return None

    def verdict(row: str) -> str:
        doc = snapshot_doc()
        if doc is None:
            return ""
        return ((doc.get("checks") or {}).get(row) or {}).get("value", "")

    ok, _ = wait_until(lambda: verdict("bus.claim") == "ok", 5)
    if not ok:
        raise RuntimeError("health never judged bus.claim ok through the gate")
    # Settle: the plane's own health.* pushes become no-op SETs and the
    # generation freezes; then measure an idle window.
    time.sleep(2.0)  # v5t: clock-ok settle before an idle window is measured
    first = snapshot_doc() or {}
    time.sleep(3.0)  # v5t: clock-ok the idle window itself: three seconds are counted
    second = snapshot_doc() or {}

    t0 = now_ms()
    unix_request(sock, "SET test.state=failed")
    changed, waited = wait_until(lambda: verdict("bus.claim") == "down", 5)
    detect_ms = now_ms() - t0
    third = snapshot_doc() or {}

    state_child.stop(sig=signal.SIGKILL)
    s.children.remove(state_child)
    dead, _ = wait_until(lambda: verdict("bus.wire") == "unknown", 5)
    doc = snapshot_doc() or {}
    dead_detail = ((doc.get("checks") or {}).get("bus.wire") or {}).get("detail", "")

    child.stop()
    s.children.remove(child)

    def state_field(doc, name):
        return (doc.get("state") or {}).get(name)

    return {
        "gate_ready": ok,
        "idle_parses": (state_field(second, "parses") or 0) - (state_field(first, "parses") or 0),
        "idle_cycles": (second.get("cycle") or 0) - (first.get("cycle") or 0),
        "roster_scans": (second.get("roster") or {}).get("scans"),
        "change_detected": changed,
        "detect_ms": round(detect_ms, 1),
        "parses_after_change": (state_field(third, "parses") or 0) - (state_field(second, "parses") or 0),
        "dead_plane_unknown": dead,
        "dead_detail": dead_detail,
    }


def scenario_health_liveness(s: Scenario) -> dict:
    """The row that can see a hung loop asks for the restart (2026-11-23).

    A process row is green for as long as the daemon lives, so a daemon whose
    loop has stopped is green too. On the box the GUI's loop stopped at
    10:36:56; its liveness row said down at 10:37:13 and carried no verb, so
    nothing acted for two and a half hours (docs/investigations/
    wedge-2026-11-23.md). The venue is that shape: two units whose processes
    live on, and an age row on a file the "loop" touches. While this test
    touches the file the row is ok; when it stops, the row commits down and
    its verb must restart the one unit it names - once, however long the row
    stays down - then again after a recovery, and not a third time once the
    budget is spent.
    """
    base = s.path("health_liveness")
    services = base / "services"
    services.mkdir(parents=True, exist_ok=True)
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    logs = base / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    state_sock = state_dir / "state.sock"
    log_sock = logs / "log.sock"
    super_sock = base / "super.sock"
    health_file = base / "health.json"
    incidents = base / "incidents.tsv"
    units = {}
    for name in ("svc_gui", "svc_other"):
        binary = base / name
        shutil.copyfile("/bin/sleep", binary)
        binary.chmod(0o755)
        units[name] = binary
        (services / (name + ".svc")).write_text(
            "name = " + name + "\nexec = " + str(binary) + "\nargs = 60\nrespawn = always\n"
            "backoff_base_ms = 200\nstable_ms = 500\nstop_timeout_ms = 1000\n",
            encoding="utf-8",
        )
    serve = base / "web.serve"
    serve.write_text("", encoding="utf-8")

    def touch() -> None:
        os.utime(serve, None)

    checks = base / "checks.tsv"
    checks.write_text(
        "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\tstaleness_ms\t"
        "dwell_ms\tcoalesce_ms\tsev\tverb\tverb_budget\texcludes\n"
        "service.svc_gui\tprocess\tL1\tpresent\tproc:svc_gui\t-\t150\t-\t-\t200\t-\tSEV2\t"
        "none\t-\t-\n"
        "service.svc_other\tprocess\tL1\tpresent\tproc:svc_other\t-\t150\t-\t-\t200\t-\tSEV2\t"
        "none\t-\t-\n"
        "gui.serve\tresource\tL1\tlt:600\tage:" + str(serve) +
        "\tsvc_gui\t150\t-\t0\t200\t-\tSEV2\trestart:svc_gui\t2/3600\t-\n",
        encoding="utf-8",
    )
    s.start("v5state", "--state-dir", state_dir, "--socket", state_sock, "--no-events")
    s.start("v5logd", "--log-dir", logs, "--socket", log_sock, "--state-socket", state_sock,
            "--alert-file", logs / "alert.json", "--min-free", "1")
    s.start("v5super", "--manifest-dir", services, "--socket", super_sock,
            "--state-socket", state_sock, "--log-socket", log_sock)
    # The kernel ring is given, never assumed: a venue file stands in for it.
    ring = base / "kmsg"
    ring.write_text("6,1,1.0,-;venue ring line\n", encoding="utf-8")
    health_child = s.start("v5health", "--checks", checks, "--state-dir", state_dir,
                           "--state-socket", state_sock, "--super-socket", super_sock,
                           "--health-file", health_file, "--incident-file", incidents,
                           "--kernel-ring", ring, "--tick-ms", "100",
                           "--services-dir", services)
    out = {}

    def value(row: str):
        try:
            return read_json(health_file).get("checks", {}).get(row, {})
        except Exception:
            return {}

    def pid_of(name: str) -> int:
        reply = unix_request(super_sock, "STATUS " + name)
        return json.loads(reply[3:])["pid"] if reply.startswith("OK ") else 0

    def touch_until_ok(limit_s: float) -> bool:
        """Play the loop: keep touching until the row says ok."""
        deadline = now_ms() + limit_s * 1000
        while now_ms() < deadline:
            touch()
            if value("gui.serve").get("value") == "ok":
                return True
            time.sleep(0.15)
        return False

    def hang_until_restarted(old_pid: int, limit_s: float):
        """Stop touching; return (restarted, ms) once the unit has a new pid."""
        t0 = now_ms()
        deadline = t0 + limit_s * 1000
        while now_ms() < deadline:
            pid = pid_of("svc_gui")
            if pid and pid != old_pid:
                return True, now_ms() - t0
            time.sleep(0.1)
        return False, now_ms() - t0

    try:
        out["row_ok_while_touched"] = touch_until_ok(10)
        gui0, other0 = pid_of("svc_gui"), pid_of("svc_other")

        # First hang: down, and one restart of the unit the verb names.
        restarted, ms = hang_until_restarted(gui0, 10)
        out["restarted_on_hang"] = restarted
        out["restarted_in_ms"] = round(ms, 1)
        gui1 = pid_of("svc_gui")
        out["row_down_at_restart"] = value("gui.serve").get("value")
        out["process_row_at_restart"] = value("service.svc_gui").get("value")
        out["other_untouched"] = pid_of("svc_other") == other0
        # The row stays down (nobody touches the file): the cooldown must hold
        # the verb, whatever the plane sees in the meantime.
        time.sleep(1.5)  # v5t: clock-ok the row's cooldown, about a second, must hold the verb
        out["cooldown_held"] = pid_of("svc_gui") == gui1
        out["row_still_down"] = value("gui.serve").get("value")

        # Recovery, then a second hang: the verb fires again.
        out["recovered"] = touch_until_ok(10)
        restarted, ms = hang_until_restarted(gui1, 10)
        out["restarted_again_after_recovery"] = restarted
        gui2 = pid_of("svc_gui")

        # Recovery, then a third hang: the budget (2 per hour) is spent, so
        # the row reports and the plane does not act.
        out["recovered_twice"] = touch_until_ok(10)
        restarted, ms = hang_until_restarted(gui2, 3)
        out["third_restart_refused"] = not restarted
        row = value("gui.serve")
        out["third_row"] = {"value": row.get("value"), "verb": row.get("verb"),
                            "verb_exhausted": row.get("verb_exhausted"),
                            "budget": row.get("budget")}
        out["other_untouched_at_end"] = pid_of("svc_other") == other0
        ledger = read_text(incidents) if incidents.exists() else ""
        # Columns as the plane writes them: ts, boot, boot_ms, sev, kind, check.
        out["ledger_down_rows"] = sum(1 for line in ledger.splitlines()
                                      if line.split("\t")[5:6] == ["gui.serve"] and "->down" in line)
        out["ledger_tail"] = [line[:150] for line in ledger.splitlines()[-6:]]

        # The evidence snapshot: the first SEV2 row down writes one file
        # beside the ledger with what it saw; the two hangs that follow,
        # inside the gap, write none.
        snaps = sorted(str(p) for p in base.glob("incidents.tsv.snapshot-*"))
        out["snapshots"] = len(snaps)
        out["snapshot"] = {}
        if snaps:
            body = read_text(Path(snaps[-1]))
            out["snapshot"] = {
                "bytes": len(body),
                "bounded": len(body) <= 32 * 1024,
                "names_the_row": "check=gui.serve sev=SEV2" in body,
                "has_the_ring": "venue ring line" in body,
                "has_the_task_list": "== tasks in D state:" in body,
            }
        out["ledger_snapshot_rows"] = sum(1 for line in ledger.splitlines()
                                          if line.split("\t")[4:5] == ["snapshot"])
    finally:
        health_child.stop()
        s.children.remove(health_child)
    return out


def scenario_health_age_clock(s: Scenario) -> dict:
    """A marker stamped by a clock the plane never saw is not an incident (2026-11-23).

    The box has no RTC: it boots at the epoch, and the first NTP answer steps
    the wall clock by fifty-six years. An age: row used to judge "wall clock
    now minus mtime", so a marker touched before the step read that old. At
    seventeen boots of seventeen that wrote a false SEV2 for stats.reader, and with
    a verb on web.serve it would have restarted the GUI in two of them
    (docs/investigations/wedge-2026-11-23.md). A host test cannot step the
    clock, so the venue is the other side of the same rule - the plane that
    starts after the step - with a marker whose stamp is the epoch. It must
    read unknown, not down: no verb, no ledger row, no snapshot, for as long
    as nobody touches it. The first real touch arms the row: from there a
    silent producer is down at its bound and its verb fires once.
    """
    base = s.path("health_age_clock")
    services = base / "services"
    services.mkdir(parents=True, exist_ok=True)
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    logs = base / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    state_sock = state_dir / "state.sock"
    log_sock = logs / "log.sock"
    super_sock = base / "super.sock"
    health_file = base / "health.json"
    incidents = base / "incidents.tsv"
    binary = base / "svc_gui"
    shutil.copyfile("/bin/sleep", binary)
    binary.chmod(0o755)
    (services / "svc_gui.svc").write_text(
        "name = svc_gui\nexec = " + str(binary) + "\nargs = 60\nrespawn = always\n"
        "backoff_base_ms = 200\nstable_ms = 500\nstop_timeout_ms = 1000\n",
        encoding="utf-8",
    )
    beat = base / "beat"
    beat.write_text("", encoding="utf-8")
    # v5statsd's beat at +31.270 s of the boot of 2026-11-23T11:35Z, stamped
    # while the clock still stood at the epoch.
    stamped = 31_270_000_000
    os.utime(beat, ns=(stamped, stamped))
    checks = base / "checks.tsv"
    checks.write_text(
        "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\tstaleness_ms\t"
        "dwell_ms\tcoalesce_ms\tsev\tverb\tverb_budget\texcludes\n"
        "service.svc_gui\tprocess\tL1\tpresent\tproc:svc_gui\t-\t150\t-\t-\t200\t-\tSEV2\t"
        "none\t-\t-\n"
        "gui.beat\tresource\tL1\tlt:600\tage:" + str(beat) +
        "\tsvc_gui\t150\t-\t0\t200\t-\tSEV2\trestart:svc_gui\t2/3600\t-\n",
        encoding="utf-8",
    )
    s.start("v5state", "--state-dir", state_dir, "--socket", state_sock, "--no-events")
    s.start("v5logd", "--log-dir", logs, "--socket", log_sock, "--state-socket", state_sock,
            "--alert-file", logs / "alert.json", "--min-free", "1")
    s.start("v5super", "--manifest-dir", services, "--socket", super_sock,
            "--state-socket", state_sock, "--log-socket", log_sock)
    ring = base / "kmsg"
    ring.write_text("6,1,1.0,-;venue ring line\n", encoding="utf-8")
    health_child = s.start("v5health", "--checks", checks, "--state-dir", state_dir,
                           "--state-socket", state_sock, "--super-socket", super_sock,
                           "--health-file", health_file, "--incident-file", incidents,
                           "--kernel-ring", ring, "--tick-ms", "100",
                           "--services-dir", services)
    out = {}

    def value(row: str) -> dict:
        try:
            return read_json(health_file).get("checks", {}).get(row, {})
        except Exception:
            return {}

    def pid_of(name: str) -> int:
        reply = unix_request(super_sock, "STATUS " + name)
        return json.loads(reply[3:])["pid"] if reply.startswith("OK ") else 0

    def unit_pid() -> int:
        try:
            return pid_of("svc_gui")
        except Exception:
            return 0  # the supervisor has not bound its socket yet

    try:
        # The plane is up and the unit is running: the only thing wrong is
        # the stamp. Under the old judge the beat is fifty-six years old.
        ready, _ = wait_until(lambda: unit_pid() > 0, 10)
        out["unit_ready"] = ready
        if not ready:
            raise RuntimeError("the supervisor never started the unit")
        gui0 = unit_pid()
        time.sleep(2.5)  # v5t: clock-ok the age row's dwell, two seconds, before the touch is read
        row = value("gui.beat")
        out["unreadable_value"] = row.get("value")
        out["unreadable_detail"] = row.get("detail")
        out["unit_untouched_while_unreadable"] = unit_pid() == gui0 > 0
        ledger = read_text(incidents) if incidents.exists() else ""
        out["rows_while_unreadable"] = sum(1 for line in ledger.splitlines()
                                           if line.split("\t")[5:6] == ["gui.beat"])
        out["snapshots_while_unreadable"] = len(list(base.glob("incidents.tsv.snapshot-*")))

        # The first real touch arms the row ...
        beat.touch()
        armed, _ = wait_until(lambda: value("gui.beat").get("value") == "ok", 5)
        out["armed_by_a_touch"] = armed

        # ... and from there a producer that falls silent is an incident.
        gui1 = unit_pid()
        t0 = now_ms()
        deadline = t0 + 10_000
        restarted = False
        while now_ms() < deadline:
            pid = unit_pid()
            if pid and pid != gui1:
                restarted = True
                break
            time.sleep(0.1)
        out["restart_in_ms"] = round(now_ms() - t0, 1)
        out["restart_after_a_real_touch"] = restarted
        out["down_at_restart"] = value("gui.beat").get("value")
        # The producer stays silent: the row stays down and restarts nothing more.
        gui2 = unit_pid()
        time.sleep(0.8)
        out["one_restart_only"] = restarted and unit_pid() == gui2 > 0
        ledger = read_text(incidents) if incidents.exists() else ""
        out["down_rows"] = sum(1 for line in ledger.splitlines()
                               if line.split("\t")[5:6] == ["gui.beat"] and "->down" in line)
        snaps = sorted(str(p) for p in base.glob("incidents.tsv.snapshot-*"))
        out["snapshots"] = len(snaps)
        out["snapshot_names_the_row"] = bool(snaps) and "check=gui.beat sev=SEV2" in read_text(
            Path(snaps[-1]))
    finally:
        health_child.stop()
        s.children.remove(health_child)
    return out


def scenario_logd(s: Scenario) -> dict:
    base = s.path("logd")
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    logs = base / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    state_sock = state_dir / "state.sock"
    s.start("v5state", "--state-dir", state_dir, "--socket", state_sock, "--no-events")

    alert_sock = logs / "alert.sock"
    alert_file = logs / "alert.json"
    t0 = now_ms()
    s.start("v5logd", "--log-dir", logs, "--socket", alert_sock, "--state-socket", state_sock,
            "--alert-file", alert_file, "--min-free", "1024G", "--max-bytes", "1M")
    alert_ok, _ = wait_until(lambda: alert_file.exists(), 4)
    alert_ms = now_ms() - t0
    alert_record = read_json(alert_file) if alert_file.exists() else {}
    guard_reply = unix_request(alert_sock, "hello under guard")

    rot_dir = base / "rot"
    rot_dir.mkdir(parents=True, exist_ok=True)
    rot_sock = rot_dir / "log.sock"
    s.start("v5logd", "--log-dir", rot_dir, "--socket", rot_sock, "--state-socket",
            state_dir / "none.sock", "--max-bytes", "4096", "--keep", "2", "--min-free", "1")
    ok, _ = wait_until(lambda: unix_request(rot_sock, "V5 PING") == "OK", 5)
    if not ok:
        raise RuntimeError("rotation logd never became ready")
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(5)
    sock.connect(str(rot_sock))
    payload = b"".join(
        (json.dumps({"level": "info", "src": "test", "msg": "line-%03d" % i}).encode() + b"\n")
        for i in range(120)
    )
    sock.sendall(payload)
    replies = b""
    while replies.count(b"\n") < 120:
        chunk = sock.recv(65536)
        if not chunk:
            break
        replies += chunk
    sock.close()
    rotated = (rot_dir / "messages.log.1").exists()
    sizes = {
        "current": (rot_dir / "messages.log").stat().st_size if (rot_dir / "messages.log").exists() else 0,
        "rotated": (rot_dir / "messages.log.1").stat().st_size if (rot_dir / "messages.log.1").exists() else 0,
    }
    plain_ok = False
    for path in (rot_dir / "messages.log.1", rot_dir / "messages.log"):
        for line in read_text(path).splitlines():
            try:
                parsed = json.loads(line)
            except Exception:
                continue
            if parsed.get("level") == "info" and parsed.get("msg", "").startswith("line-"):
                plain_ok = True
                break
        if plain_ok:
            break

    # Alert persistence: the alert is a record, not only a /run file.
    alert_in_log = (logs / "messages.log").exists() and \
        "\"event\":\"disk_low\"" in read_text(logs / "messages.log")

    # Feature sink: stream mode (no per-line reply), the important copy, the
    # over-long line cut, and the line after it proves the connection resynced.
    feat_dir = base / "feat"
    feat_dir.mkdir(parents=True, exist_ok=True)
    feat_sock = feat_dir / "log.sock"
    s.start("v5logd", "--log-dir", feat_dir, "--socket", feat_sock, "--state-socket",
            state_dir / "none.sock", "--max-bytes", "1M", "--keep", "4", "--min-free", "1")
    ok, _ = wait_until(lambda: unix_request(feat_sock, "V5 PING") == "OK", 5)
    if not ok:
        raise RuntimeError("feature logd never became ready")
    # v5ctl logline goes through lg_log_line, the producer envelope under test.
    subprocess.run([str(s.bin / "v5ctl"), "--log-socket", str(feat_sock),
                    "logline", "via-v5ctl"], capture_output=True, timeout=10)
    fs = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    fs.settimeout(5)
    fs.connect(str(feat_sock))
    fs.sendall(b"V5 STREAM\n")
    fs.recv(64)
    fs.sendall((json.dumps({"level": "info", "src": "feat", "msg": "hello-info"}) + "\n").encode())
    fs.sendall((json.dumps({"level": "warn", "src": "feat", "msg": "hello-warn"}) + "\n").encode())
    fs.sendall((json.dumps({"level": "info", "src": "feat", "msg": "x" * 5000}) + "\n").encode())
    fs.sendall((json.dumps({"level": "error", "src": "feat", "msg": "after-huge"}) + "\n").encode())
    # The crash sink: a crit is a crash record and does not share a window
    # with the warn/error storm a sick-but-running box prints.
    fs.sendall((json.dumps({"level": "crit", "src": "feat", "msg": "hello-crit"}) + "\n").encode())
    fs.sendall((json.dumps({"level": "alert", "src": "feat", "msg": "hello-alert"}) + "\n").encode())
    fs.close()
    ok, _ = wait_until(lambda: "hello-alert" in read_text(feat_dir / "messages.log"), 5)
    feat_ping = unix_request(feat_sock, "V5 PING") == "OK"
    feat_stats = unix_request(feat_sock, "V5 STATS")
    truncated = 0
    critical_copies = 0
    try:
        parsed_stats = json.loads(feat_stats[3:])
        truncated = int(parsed_stats.get("truncated", 0))
        critical_copies = int(parsed_stats.get("critical", 0))
    except Exception:
        pass
    important = read_text(feat_dir / "important.log") if (feat_dir / "important.log").exists() else ""
    critical = read_text(feat_dir / "critical.log") if (feat_dir / "critical.log").exists() else ""
    schema_ok = False
    for line in read_text(feat_dir / "messages.log").splitlines():
        try:
            parsed = json.loads(line)
        except Exception:
            continue
        if parsed.get("msg") == "via-v5ctl":
            schema_ok = (parsed.get("schema") == "v5.log.v1" and bool(parsed.get("ts"))
                         and isinstance(parsed.get("pid"), int))
            break

    # Spool recovery: a producer logs while no sink is listening, then the
    # sink starts and must recover the line (the boot window and a restart).
    spool_dir = base / "spool"
    spool_dir.mkdir(parents=True, exist_ok=True)
    spool_sock = spool_dir / "log.sock"
    absent = subprocess.run([str(s.bin / "v5ctl"), "--log-socket", str(spool_sock),
                             "logline", "spooled-line"],
                            capture_output=True, text=True, timeout=10)
    s.start("v5logd", "--log-dir", spool_dir, "--socket", spool_sock,
            "--state-socket", state_dir / "none.sock", "--max-bytes", "1M",
            "--keep", "4", "--min-free", "1")
    spool_ok, _ = wait_until(lambda: unix_request(spool_sock, "V5 PING") == "OK", 5)
    spool_seen, _ = wait_until(
        lambda: (spool_dir / "messages.log").exists() and
        "spooled-line" in read_text(spool_dir / "messages.log"), 5)
    spool_stats = unix_request(spool_sock, "V5 STATS")
    spool_ingested = 0
    try:
        spool_ingested = int(json.loads(spool_stats[3:]).get("ingested", 0))
    except Exception:
        pass

    # The kernel ring, with a pipe standing in for the device. Until 2026-12-05
    # nothing on the box wrote the ring after boot: the 128 KiB ring covered
    # about twelve minutes, so an oops on day three left nothing to read. The
    # sink keeps err and worse as they are printed, and a crash signature with
    # the trace that follows it - lines this kernel records at debug (7), which
    # the capture window keeps and their level would not.
    k_dir = base / "kmsg"
    k_dir.mkdir(parents=True, exist_ok=True)
    kmsg_path = k_dir / "kmsg"
    os.mkfifo(kmsg_path)
    # A writer held open for the venue's life: without one the sink would see
    # an end of file where the device never has one.
    kmsg_w = os.open(kmsg_path, os.O_RDWR | os.O_NONBLOCK)
    k_sock = k_dir / "log.sock"
    k_intake = k_dir / "incidents.intake"

    def kmsg_args(log_dir, sock, intake):
        return ["--log-dir", log_dir, "--socket", sock, "--state-socket", state_dir / "none.sock",
                "--max-bytes", "1M", "--keep", "4", "--min-free", "1", "--kmsg", kmsg_path,
                "--intake", intake]

    def krec(level, seq, text):
        os.write(kmsg_w, ("%d,%d,%d,-;%s\n" % (level, seq, seq * 10, text)).encode())

    def kernel_lines(name):
        path = k_dir / name
        out = []
        for line in (read_text(path).splitlines() if path.exists() else []):
            try:
                parsed = json.loads(line)
            except Exception:
                continue
            if parsed.get("src") == "kernel":
                out.append(parsed)
        return out

    kmsg_child = s.start("v5logd", *kmsg_args(k_dir, k_sock, k_intake))
    kmsg_ready, _ = wait_until(lambda: unix_request(k_sock, "V5 PING") == "OK", 5)
    krec(6, 100, "ccci: the ring's chatter, ninety-five a minute")   # notice: not kept
    krec(3, 101, "mtk-pmic: voltage low")                             # err: kept as error
    krec(5, 102, "more chatter")
    krec(7, 103, "WARNING: CPU: 3 PID: 421 at kernel/sched/core.c:1234 foo+0x10/0x20")
    krec(7, 104, "Modules linked in:")
    krec(7, 105, "pc : foo+0x10/0x20")
    krec(7, 106, "lr : bar+0x8/0x10")
    krec(7, 107, "---[ end trace 0000000000000000 ]---")
    # What the end line leaves open (a hung-task dump prints one trace per
    # task, and the next task's header comes before its own signature): four
    # lines are still the dump's, whatever their level.
    krec(7, 108, "task:kworker/1:2 state:D stack:    0 pid:   60")
    krec(6, 109, "chatter inside the tail, 1")
    krec(6, 110, "chatter inside the tail, 2")
    krec(6, 111, "chatter inside the tail, 3")
    krec(6, 112, "after the tail")                                     # the ring's again
    # One record, three lines: only the first carries the head.
    os.write(kmsg_w, b"3,113,1130,-;ser: register dump\nreg A=0x1\nreg B=0x2\n")
    # A record a process wrote to /dev/kmsg reads back with the LOG_USER bit
    # (8|3): it is an error line, not a malformed one (measured on the box,
    # 2026-12-06: an injected `<3>` line read as level 11 and was dropped).
    krec(11, 114, "a record written by a process")
    krec(4, 115, "cursor probe")
    kmsg_seen, _ = wait_until(
        lambda: any(p.get("kseq") == 115 for p in kernel_lines("messages.log")), 5)
    kmsgs = kernel_lines("messages.log")
    kcrit = kernel_lines("critical.log")
    kimp = kernel_lines("important.log")

    def at(seqs, level=None):
        return [p for p in seqs if (level is None or p.get("level") == level)]

    kmsg_cursor_file = k_dir / "dmesg.cursor"
    cursor_text = read_text(kmsg_cursor_file) if kmsg_cursor_file.exists() else ""
    kmsg_stats = request_or_empty(k_sock, "V5 STATS")
    kmsg_count = 0
    kmsg_ctx = 0
    try:
        parsed_kstats = json.loads(kmsg_stats[3:])
        kmsg_count = int(parsed_kstats.get("kmsg", 0))
        kmsg_ctx = int(parsed_kstats.get("kmsg_ctx", 0))
    except Exception:
        pass

    # The cursor: a sink that starts again in the same boot - the managed one
    # taking over from the bootstrap one - does not record what was handled,
    # and does record what is new.
    kmsg_child.stop()
    cursor_at_stop = read_text(kmsg_cursor_file) if kmsg_cursor_file.exists() else ""
    s.start("v5logd", *kmsg_args(k_dir, k_sock, k_intake))
    kmsg_ready2, _ = wait_until(lambda: unix_request(k_sock, "V5 PING") == "OK", 5)
    krec(3, 101, "mtk-pmic: voltage low")                             # behind the cursor
    # The ring replays from its head for every reader, so covered records come
    # again - and the cursor must not be pulled back by them: 60 is behind the
    # cursor and would be kept if 50 had moved it back. A covered record's
    # later lines are covered too: 55's tail was written with its head.
    krec(3, 50, "an old record the last sink covered")
    krec(3, 60, "also covered")
    os.write(kmsg_w, b"3,55,550,-;an old record's head\nits tail, also covered\n")
    krec(4, 120, "a late warning")
    kmsg_seen2, _ = wait_until(
        lambda: any(p.get("kseq") == 120 for p in kernel_lines("messages.log")), 5)
    kmsgs2 = kernel_lines("messages.log")
    kmsg_intake_text = read_text(k_intake) if k_intake.exists() else ""
    kmsg_stats2 = request_or_empty(k_sock, "V5 STATS")
    kmsg2_kept = 0
    kmsg2_skipped = 0
    try:
        parsed_kstats2 = json.loads(kmsg_stats2[3:])
        kmsg2_kept = int(parsed_kstats2.get("kmsg", 0))
        kmsg2_skipped = int(parsed_kstats2.get("kmsg_skipped", 0))
    except Exception:
        pass

    # Retention by severity. A generation is rewritten only when a line in it
    # is past its band; a line stamped before the clock stepped (1970) is as
    # old as the first real date after it - lines are appended in order, so it
    # was written no later - and kept when there is none.
    r_dir = base / "retain"
    r_dir.mkdir(parents=True, exist_ok=True)
    now_s = int(time.time())

    def stamp(age_days):
        return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(now_s - age_days * 86400))

    def line(age_days, level, msg):
        return json.dumps({"schema": "v5.log.v1", "ts": stamp(age_days) if age_days is not None
                           else "1970-01-01T00:00:00Z", "ts_ms": 0, "level": level,
                           "src": "test", "msg": msg}) + "\n"

    (r_dir / "important.log").write_text(
        line(8, "warn", "w8-expired") + line(10, "error", "e10-kept") +
        line(15, "error", "e15-expired") + line(20, "crit", "c20-kept") +
        line(None, "warn", "w1970-then-expired") + line(16, "error", "e16-expired") +
        line(3, "warn", "w3-kept") + line(None, "warn", "w1970-last"), encoding="utf-8")
    (r_dir / "important.log.1").write_text(
        line(9, "warn", "w9-expired") + line(2, "error", "e2-kept"), encoding="utf-8")
    (r_dir / "important.log.2").write_text(line(40, "warn", "w40-expired"), encoding="utf-8")
    (r_dir / "important.log.3").write_text(line(1, "warn", "fresh-kept"), encoding="utf-8")
    (r_dir / "critical.log").write_text(
        line(31, "crit", "c31-expired") + line(5, "alert", "a5-kept"), encoding="utf-8")
    untouched_before = (r_dir / "important.log.3").stat().st_ino
    r_sock = r_dir / "log.sock"
    s.start("v5logd", "--log-dir", r_dir, "--socket", r_sock, "--state-socket",
            state_dir / "none.sock", "--max-bytes", "1M", "--keep", "4",
            "--keep-important", "4", "--keep-critical", "4", "--min-free", "1")
    r_ready, _ = wait_until(lambda: unix_request(r_sock, "V5 PING") == "OK", 5)
    time.sleep(0.3)
    r_stats = request_or_empty(r_sock, "V5 STATS")
    r_expired = -1
    try:
        r_expired = int(json.loads(r_stats[3:]).get("expired", -1))
    except Exception:
        pass

    def survivors(name):
        path = r_dir / name
        return read_text(path) if path.exists() else ""

    retain = {
        "ready": bool(r_ready),
        "live_kept": all(m in survivors("important.log")
                         for m in ("e10-kept", "c20-kept", "w3-kept", "w1970-last")),
        "live_expired_gone": all(m not in survivors("important.log")
                                 for m in ("w8-expired", "e15-expired", "w1970-then-expired",
                                           "e16-expired")),
        "gen1_split": "e2-kept" in survivors("important.log.1") and \
                      "w9-expired" not in survivors("important.log.1"),
        "gen2_removed": not (r_dir / "important.log.2").exists(),
        "fresh_untouched": "fresh-kept" in survivors("important.log.3") and
                           (r_dir / "important.log.3").stat().st_ino == untouched_before,
        "critical_split": "a5-kept" in survivors("critical.log") and
                          "c31-expired" not in survivors("critical.log"),
        "expired_counted": r_expired,
    }
    os.close(kmsg_w)

    stats_reply = unix_request(rot_sock, "V5 STATS")
    return {
        "absent_rc": absent.returncode,
        "spool_ok": spool_ok and spool_seen,
        "spool_ingested": spool_ingested,
        "alert_ok": alert_ok,
        "alert_ms": round(alert_ms, 1),
        "alert_event": alert_record.get("event"),
        "alert_latency_ms": alert_record.get("latency_ms"),
        "guard_reply": guard_reply,
        "replies": replies.count(b"\n"),
        "rotated": rotated,
        "sizes": sizes,
        "structured_line_ok": plain_ok,
        "schema_ok": bool(schema_ok),
        "alert_in_log": alert_in_log,
        "feat_ok": ok and feat_ping,
        "feat_truncated": truncated,
        "stats_ok": stats_reply.startswith("OK {"),
        "important_warn": "hello-warn" in important,
        "important_info_absent": "hello-info" not in important,
        "feat_error_kept": "after-huge" in important,
        "critical_has_crit": "hello-crit" in critical and "hello-alert" in critical,
        "critical_not_in_important": "hello-crit" not in important and \
                                     "hello-alert" not in important,
        "critical_counted": critical_copies >= 2,
        "kmsg_ready": kmsg_ready and kmsg_ready2,
        "kmsg_seen": kmsg_seen and kmsg_seen2,
        "kmsg_err_kept": [p.get("klevel") for p in kmsgs if p.get("kseq") == 101] == [3] and
                         [p.get("kts") for p in kmsgs if p.get("kseq") == 101] == [0.00101],
        "kmsg_err_in_important": sorted(p.get("kseq") for p in at(kimp, "error")) ==
                                 [101, 113, 113, 113, 114],
        "kmsg_chatter_dropped": not ({100, 102, 112} & {p.get("kseq") for p in kmsgs}),
        "kmsg_trace_kept": [p.get("kseq") for p in kcrit] ==
                           [103, 104, 105, 106, 107, 108, 109, 110, 111] and
                           all(p.get("level") == "crit" for p in kcrit),
        "kmsg_trace_ctx": [p.get("ctx") for p in kcrit] == [None] + [True] * 8,
        "kmsg_record_lines": [p.get("msg") for p in kmsgs if p.get("kseq") == 113] ==
                             ["ser: register dump", "reg A=0x1", "reg B=0x2"],
        "kmsg_stats": kmsg_count == 15 and kmsg_ctx == 8,
        "kmsg_cursor_written": len(cursor_at_stop.split()) == 2 and
                               int(cursor_at_stop.split()[1]) >= 115,
        "kmsg_cursor_respected": len([p for p in kmsgs2 if p.get("kseq") == 101]) == 1 and
                                 not any(p.get("kseq") in (50, 55, 60) for p in kmsgs2) and
                                 not any(p.get("msg") == "its tail, also covered" for p in kmsgs2) and
                                 len([p for p in kmsgs2 if p.get("kseq") == 120]) == 1,
        "kmsg_cursor_counted": kmsg2_kept == 1 and kmsg2_skipped >= 3,
        "kmsg_intake": "SEV1\tsystem\tkernel.oops" in kmsg_intake_text,
        "retain": retain,
    }


def scenario_cfg(s: Scenario) -> dict:
    cfg = s.path("cfg", "v5.json")
    exe = str(s.bin / "v5cfg")

    def run(*args):
        return subprocess.run([exe, "-f", str(cfg), *args], capture_output=True, text=True, timeout=20)

    out = {}
    out["set1"] = run("set", "lan.ip", "192.168.9.1").stdout.strip()
    out["set2"] = run("set", "lan.dhcp", "true").stdout.strip()
    out["get"] = run("get", "lan.ip").stdout.strip()
    out["validate"] = run("validate").stdout.strip()
    out["set3"] = run("set", "lan.ip", "10.0.0.1").stdout.strip()
    out["get_changed"] = run("get", "lan.ip").stdout.strip()
    # Explicit snapshot of the known-good state (10.0.0.1), then break it.
    backup = run("backup")
    out["backup_ok"] = "OK" in backup.stdout
    out["set4"] = run("set", "lan.ip", "172.16.0.1").stdout.strip()
    out["get_broken"] = run("get", "lan.ip").stdout.strip()
    restore = run("restore")
    out["restore_ok"] = "OK" in restore.stdout
    out["get_restored"] = run("get", "lan.ip").stdout.strip()
    cfg.write_text("{ this is not json", encoding="utf-8")
    out["validate_corrupt_rc"] = run("validate").returncode
    out["restore_ok2"] = "OK" in run("restore").stdout
    out["get_after_corrupt_restore"] = run("get", "lan.ip").stdout.strip()
    return out


def scenario_ctl(s: Scenario) -> dict:
    base = s.path("ctl")
    services = base / "services"
    services.mkdir(parents=True, exist_ok=True)
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    logs = base / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    (services / "dummy.svc").write_text(
        "name = dummy\nexec = /bin/sleep\nargs = 30\nrespawn = always\nstable_ms = 500\n",
        encoding="utf-8",
    )
    state_sock = state_dir / "state.sock"
    log_sock = logs / "log.sock"
    super_sock = base / "super.sock"
    s.start("v5state", "--state-dir", state_dir, "--socket", state_sock, "--no-events")
    s.start("v5logd", "--log-dir", logs, "--socket", log_sock, "--state-socket", state_sock,
            "--alert-file", logs / "alert.json", "--min-free", "1")
    s.start("v5super", "--manifest-dir", services, "--socket", super_sock,
            "--state-socket", state_sock, "--log-socket", log_sock)
    wait_until(lambda: services and unix_request(super_sock, "PING") == "OK", 8)
    wait_until(lambda: "dummy" in read_text(state_dir / "state.json"), 8)

    common = [
        "--state-dir", str(state_dir), "--state-socket", str(state_sock),
        "--super-socket", str(super_sock), "--log-socket", str(log_sock),
        "--manifest-dir", str(services), "--log-file", str(logs / "messages.log"),
    ]
    ctl = str(s.bin / "v5ctl")
    status = subprocess.run([ctl, *common, "status", "--json"], capture_output=True, text=True, timeout=20)
    try:
        status_json = json.loads(status.stdout)
    except Exception:
        status_json = {}
    diag = subprocess.run([ctl, *common, "diag"], capture_output=True, text=True, timeout=20)
    logs_out = subprocess.run([ctl, "--log-file", str(logs / "messages.log"), "logs", "-n", "5"],
                              capture_output=True, text=True, timeout=20)
    restart = subprocess.run([ctl, *common, "restart", "dummy"], capture_output=True, text=True, timeout=20)
    # A dense fixture: the newest line must be the one printed, and a producer
    # timestamp must be shown instead of the old "-" for every daemon line.
    fixture = logs / "fixture.jsonl"
    fixture.write_text("".join(
        json.dumps({"ts": "2026-11-22T12:00:%02d" % (i % 60), "ts_ms": 1794000000000 + i,
                    "level": "info", "src": "t", "msg": "line-%03d" % i}) + "\n"
        for i in range(300)), encoding="utf-8")
    tail = subprocess.run([ctl, "--log-file", str(fixture), "logs", "-n", "3"],
                          capture_output=True, text=True, timeout=20)
    tail_lines = [line for line in tail.stdout.splitlines() if line.strip()]
    return {
        "tail_lines": tail_lines,
        "tail_rc": tail.returncode,
        "status_rc": status.returncode,
        "status_services": sorted((status_json.get("services") or {}).keys()),
        "diag_rc": diag.returncode,
        "diag_mentions_dummy": "dummy" in diag.stdout,
        "logs_rc": logs_out.returncode,
        "logs_lines": len([line for line in logs_out.stdout.splitlines() if line.strip()]),
        "restart_reply": restart.stdout.strip(),
    }


def scenario_super_stdio(s: Scenario) -> dict:
    """A service's stdio is /dev/null, not the supervisor's console (audit A5).

    The venue's noisy service prints a marker; the supervisor's own stdout is
    captured to a file. Before the isolation the marker appeared there - and
    on a real box, on the serial console, the one channel a broken management
    plane is recovered through.
    """
    base = s.path("superstdio")
    services = base / "services"
    services.mkdir(parents=True, exist_ok=True)
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    script = base / "noisy.sh"
    script.write_text("#!/bin/sh\necho V5_STDIO_MARKER\nsleep 30\n", encoding="utf-8")
    script.chmod(0o755)
    (services / "noisy.svc").write_text(
        "name = noisy\nexec = %s\nargs =\nrespawn = always\nstable_ms = 500\n" % script,
        encoding="utf-8",
    )
    state_sock = state_dir / "state.sock"
    super_sock = base / "super.sock"
    s.start("v5state", "--state-dir", state_dir, "--socket", state_sock, "--no-events")
    sup = s.start("v5super", "--manifest-dir", services, "--socket", super_sock,
                  "--state-socket", state_sock, "--no-log")
    wait_until(lambda: unix_request(super_sock, "PING") == "OK", 8)
    wait_until(lambda: "noisy" in read_text(state_dir / "state.json"), 8)
    time.sleep(0.5)  # let the marker be written if it is going anywhere
    sup.log.flush()
    text = read_text(sup.log_path)
    return {"marker_in_super_stdout": "V5_STDIO_MARKER" in text,
            "super_log_tail": text[-300:]}


def scenario_health_self_attestation(s: Scenario) -> dict:
    """Direct regression: the judge's own row is an observation, not a loop.

    The daemon runs under an argv0 the registry names (executable= lets
    argv[0] be any path); its row must read ok through the attested census,
    the seed must write plane.started, and no verb may fire. Sockets are
    intentionally absent in this direct probe.
    """
    base = s.path("observer")
    state_dir = base / "s"; state_dir.mkdir(parents=True, exist_ok=True)
    (state_dir / "state.json").write_text(json.dumps({
        "schema": "v5.state.v1", "generation": 1,
        "ts_ms": int(time.time() * 1000), "facts": {}}, sort_keys=True), encoding="utf-8")
    checks = base / "checks.tsv"
    checks.write_text(
        "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\tstaleness_ms\t"
        "dwell_ms\tcoalesce_ms\tsev\n"
        "service.v5health\tprocess\tL1\tpresent\tproc:v5observer\t-\t250\t-\t-\t500\t-\tSEV1\n",
        encoding="utf-8")
    observer_exec = "/v5observer"
    args = "--checks checks.tsv --state-dir s --health-file h --incident-file i --once --services-dir svc"
    (base / "svc").mkdir(parents=True, exist_ok=True)
    (base / "svc" / "v5observer.svc").write_text(
        "name = v5observer\nexec = " + observer_exec + "\nargs = " +
        " ".join(args.split()[0:]) + "\n", encoding="utf-8")

    def run(argv_tail: list[str]) -> dict:
        proc = subprocess.run(
            [observer_exec, *argv_tail],
            executable=str(s.bin / "v5health"), cwd=str(base),
            capture_output=True, text=True, timeout=20,
        )
        try:
            out = json.loads(proc.stdout)
        except Exception:
            out = {}
        row = (out.get("checks") or {}).get("service.v5health") or {}
        return {"rc": proc.returncode, "data": out, "chk": row,
                "stdout": proc.stdout[:1000], "stderr": proc.stderr[:1000]}

    proc = run(args.split())
    data = proc["data"]
    chk = proc["chk"]
    # The same binary started with an argument its manifest does not declare is
    # not the unit: the exact-cmdline rule says so instead of counting argv[0].
    drift = run(args.split() + ["--verbose"])
    incident = base / "i"
    incident_text = incident.read_text(encoding="utf-8", errors="replace") if incident.exists() else ""
    return {"ok": chk.get("value") == "ok" and "plane.started" in incident_text and
                   not any("restart" in line for line in incident_text.splitlines()),
            "rc": proc["rc"], "schema": data.get("schema"), "overall": data.get("overall"),
            "service": chk, "counts": data.get("counts"),
            "drift_value": (drift["chk"] or {}).get("value"),
            "drift_detail": (drift["chk"] or {}).get("detail"),
            "restart_incidents": [line for line in incident_text.splitlines() if "restart" in line],
            "stdout": proc["stdout"], "stderr": proc["stderr"],
            "reason": "the judge's own row is an attested process observation; a start seeds"}

def scenario_health_intake(s: Scenario) -> dict:
    """The ledger's intake: what another component saw reaches the ledger.

    Until 2026-12-05 a crash was recorded by the component that saw it, in its
    own window, and the incident ledger - the one file an unattended soak is
    read from - never heard of it. v5super, v5logd and S05v5logd leave a row
    at the intake; the judge reads it at its start and while it runs, each
    component at the rate a check has, and never reads a row twice. A line
    that is not a row is not swallowed in silence either: the loss is said.
    """
    base = s.path("health-intake")
    state_dir = base / "s"
    state_dir.mkdir(parents=True, exist_ok=True)
    (state_dir / "state.json").write_text(json.dumps({
        "schema": "v5.state.v1", "generation": 1,
        "ts_ms": int(time.time() * 1000), "facts": {}}, sort_keys=True), encoding="utf-8")
    services = base / "svc"
    services.mkdir(parents=True, exist_ok=True)
    checks = base / "checks.tsv"
    checks.write_text(
        "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\tstaleness_ms\t"
        "dwell_ms\tcoalesce_ms\tsev\tverb\tverb_budget\texcludes\n"
        "bus.snapshot\tresource\tL1\tlt:15000\tage:" + str(state_dir / "state.json") +
        "\tv5state\t200\t-\t0\t400\t-\tSEV2\tnone\t-\t-\n",
        encoding="utf-8")
    incidents = base / "incidents.tsv"
    intake = base / "incidents.intake"

    def row(sev, cat, comp, dur, ev, detail):
        return "%s\t%s\t%s\t%s\t%s\t%s\n" % (sev, cat, comp, dur, ev, detail)

    # What a boot leaves before the judge starts: a daemon's crash, a kernel
    # panic, a unit in a crash loop (thirteen deaths inside one minute), and
    # three lines that are no row at all.
    intake.write_text(
        row("SEV2", "process", "crashy", "1234", "critical.log", "killed by SIGSEGV (11, core dumped)") +
        row("SEV1", "system", "kernel.panic", "0", "crash/1700000000-dmesg-ramoops-0",
            "kernel panic record archived") +
        "".join(row("SEV2", "process", "stormy", "10", "critical.log", "killed by SIGKILL (9) #%d" % i)
                for i in range(13)) +
        row("SEV9", "process", "typo", "0", "-", "a severity that is none of the three") +
        "SEV2\tbogus\t\n" +
        "not a row at all\n",
        encoding="utf-8")

    # A ledger row: ts, boot_id, uptime_ms, severity, category, component,
    # duration_ms, evidence_ref, detail - nine fields, the header's own name
    # aside.
    def ledger_rows():
        rows = []
        if not incidents.exists():
            return rows
        for line in read_text(incidents).splitlines():
            if line.startswith("#") or not line.strip():
                continue
            rows.append(line.split("\t"))
        return rows

    def of(component):
        return [r for r in ledger_rows() if len(r) > 5 and r[5] == component]

    health_child = s.start("v5health", "--checks", checks, "--state-dir", state_dir,
                           "--state-socket", state_dir / "none.sock", "--super-socket",
                           base / "none.sock", "--health-file", base / "health.json",
                           "--incident-file", incidents, "--tick-ms", "100",
                           "--services-dir", services, "--intake", intake)
    drained, _ = wait_until(lambda: not intake.exists() and len(of("stormy")) >= 12, 6)

    # While it runs: the next crash reaches the ledger without a restart.
    with intake.open("a", encoding="utf-8") as fh:
        fh.write(row("SEV1", "system", "boot.unclean", "0", "critical.log",
                     "no orderly shutdown before this boot"))
    runtime, _ = wait_until(lambda: len(of("boot.unclean")) == 1, 6)
    time.sleep(0.3)
    rows = ledger_rows()
    well_formed = all(len(r) == 9 and re.match(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ|boot\+\d+$", r[0])
                      for r in rows)
    storm_rows = of("stormy")
    said = of("intake")

    def fields(component):
        return [r[3:8] for r in rows if len(r) > 8 and r[5] == component]

    return {
        "drained": drained and not intake.exists(),
        "rows_well_formed": well_formed and len(rows) > 0,
        "crash_row": fields("crashy") == [["SEV2", "process", "crashy", "1234", "critical.log"]],
        "panic_row": fields("kernel.panic") == [
            ["SEV1", "system", "kernel.panic", "0", "crash/1700000000-dmesg-ramoops-0"]],
        "storm_bounded": len(storm_rows) == 12,
        "runtime_ingested": runtime and len(of("boot.unclean")) == 1,
        "nothing_read_twice": len(storm_rows) == 12 and len(of("crashy")) == 1,
        "not_rows_are_said": len(said) == 1 and "3 lines" in said[0][8],
        "malformed_not_rows": not of("typo") and all(r[5] not in ("", "bogus") for r in rows),
        "detail_kept": any(r[8].startswith("killed by SIGSEGV (11, core dumped)") for r in rows
                           if len(r) > 8 and r[5] == "crashy"),
        "plane_started": any("plane.started" in r[8] for r in rows if len(r) > 8),
    }


def scenario_led(s: Scenario) -> dict:
    """The panel policy end to end, in its own venue (2026-11-17).

    v5state runs for real, v5led drives a venue /sys/class/leds tree, and
    three behaviours are measured against the files: the signal column
    follows the facts and the AcT, an externally cleared brightness is
    rewritten on the next pass (the V4 lesson: absolute levels, rewritten
    every pass), and the wifi lamp is the AP's own (2026-12-01): a
    health.overall=down leaves it alone, the plane's wifi.ap verdict is its
    claim, and the signal columns keep telling the truth throughout.
    """
    base = s.path("led")
    led_root = base / "leds"
    state_dir = base / "state"; state_dir.mkdir(parents=True, exist_ok=True)
    sock = state_dir / "state.sock"
    names = ["lg6851f:wifi", "lg6851f:4g-good", "lg6851f:4g-fair", "lg6851f:4g-bad",
             # physical order, not the DT label order: 5g-bad is orange and
             # 5g-fair is red (V4 FINDINGS; the labels are historical names)
             "lg6851f:5g-good", "lg6851f:5g-bad", "lg6851f:5g-fair",
             "5g_evb_voice"]
    for n in names:
        d = led_root / n
        d.mkdir(parents=True, exist_ok=True)
        (d / "brightness").write_text("0\n", encoding="utf-8")

    st = s.start("v5state", "--state-dir", state_dir, "--socket", sock, "--no-events")
    ok, _ = wait_until(lambda: unix_request(sock, "PING") == "OK", 5)
    if not ok:
        raise RuntimeError("v5state socket did not become ready")

    led = s.start("v5led", "--led-root", led_root, "--state-dir", state_dir,
                  "--state-socket", sock, "--netdev", "v5-scen-none",
                  "--interval-ms", 200, "--dwell-ms", 1000)
    time.sleep(1.0)

    def brightness(n):
        try:
            return (led_root / n / "brightness").read_text(encoding="utf-8").strip()
        except OSError:
            return "?"

    def fact(k):
        return read_json(state_dir / "state.json").get("facts", {}).get(k)

    # registered, NR, strong: 5g-good holds 255 and nothing else is lit
    unix_request(sock, "SET modem.reg=home")
    unix_request(sock, "SET modem.rssi=25")
    unix_request(sock, "SET modem.act=11")
    unix_request(sock, "SET modem.sim=ready")
    unix_request(sock, "SET network.path=ethernet")
    unix_request(sock, "SET network.wire_probe=up")
    ok, _ = wait_until(lambda: brightness("lg6851f:5g-good") == "255", 3)
    col_5g = (ok and brightness("lg6851f:5g-bad") == "0"
              and brightness("lg6851f:5g-fair") == "0"
              and brightness("lg6851f:4g-good") == "0")
    okw, _ = wait_until(lambda: brightness("5g_evb_voice") == "255", 3)
    wan_on = okw
    # the same registration on LTE lights the 4G column instead
    unix_request(sock, "SET modem.act=7")
    ok2, _ = wait_until(lambda: brightness("lg6851f:4g-good") == "255", 3)
    col_4g = ok2 and brightness("lg6851f:5g-good") == "0"

    # A fair 5G reading is the ORANGE lamp, never the red one. The DT labels
    # are historical: 5g-bad is orange, 5g-fair is red. On 2026-11-22 the
    # panel showed red under a healthy fair reading because the table followed
    # the labels.
    unix_request(sock, "SET modem.act=11")
    unix_request(sock, "SET modem.rssi=15")
    okf, _ = wait_until(lambda: brightness("lg6851f:5g-bad") == "255"
                        and brightness("lg6851f:5g-fair") == "0"
                        and brightness("lg6851f:5g-good") == "0", 3)
    amber_5g = okf
    # Back to the LTE column before the rewrite check: the file wiped below
    # must be one the current facts light, not one they correctly leave dark.
    unix_request(sock, "SET modem.act=7")
    unix_request(sock, "SET modem.rssi=25")
    _ = wait_until(lambda: brightness("lg6851f:4g-good") == "255", 3)

    # the V4 lesson, measured: wipe the file, the next pass rewrites it
    (led_root / "lg6851f:4g-good" / "brightness").write_text("0\n", encoding="utf-8")
    ok3, _ = wait_until(lambda: brightness("lg6851f:4g-good") == "255", 3)

    # CSQ 99 ("not known or not detectable") is not a weak signal: the six
    # signal channels go dark and the panel says so in one fact (2026-11-17 -
    # this used to paint the 5G bad column red on a box passing traffic)
    unix_request(sock, "SET modem.rssi=99")
    # the fact is part of the predicate: the pass writes the levels and then
    # publishes, so reading the fact after a levels-only wait can catch the
    # previous pass (measured here, first run of this scenario)
    ok4, _ = wait_until(lambda: all(brightness(n) == "0" for n in names[1:7])
                        and fact("led.signal") == "dark", 3)
    dark_on_99 = ok4 and brightness("5g_evb_voice") == "255"
    unix_request(sock, "SET modem.rssi=25")

    # red is the data plane's verdict: no bearer address -> both columns red,
    # but only after the dwell; a returned bearer lights green at once
    unix_request(sock, "SET modem.data_if_up=0")
    ok5, _ = wait_until(lambda: brightness("lg6851f:4g-bad") == "255"
                        and brightness("lg6851f:5g-fair") == "255"
                        and brightness("lg6851f:5g-bad") == "0"
                        and fact("led.signal") == "red", 4)
    red_without_bearer = ok5
    unix_request(sock, "SET modem.data_if_up=1")
    ok6, _ = wait_until(lambda: brightness("lg6851f:4g-good") == "255"
                        and brightness("lg6851f:5g-fair") == "0", 3)
    recovered = ok6

    # 2026-11-23: card out is not a contradiction to paint amber. The old
    # wwan0 address keeps data_if_up=1, but CPIN answers absent; the panel
    # reds both columns at once and names the fact (SIM pull, no dwell).
    unix_request(sock, "SET modem.reg=none")
    unix_request(sock, "SET modem.sim=absent")
    ok7, _ = wait_until(lambda: brightness("lg6851f:4g-bad") == "255"
                        and brightness("lg6851f:5g-fair") == "255"
                        and brightness("lg6851f:5g-bad") == "0"
                        and fact("led.signal") == "red"
                        and fact("led.why") == "sim_not_ready", 3)
    unix_request(sock, "SET modem.sim=ready")
    unix_request(sock, "SET modem.reg=home")
    ok8, _ = wait_until(lambda: brightness("lg6851f:4g-good") == "255"
                        and brightness("lg6851f:5g-fair") == "0", 3)
    sim_absent_reds = ok7 and ok8

    # the front panel's top lamp (WAN) follows network.path: no wire egress, no light
    unix_request(sock, "SET network.path=cellular")
    okw2, _ = wait_until(lambda: brightness("5g_evb_voice") == "0", 3)
    unix_request(sock, "SET network.path=ethernet")
    okw3, _ = wait_until(lambda: brightness("5g_evb_voice") == "255", 3)
    wan_off = okw2 and okw3

    # 2026-12-01: the wifi lamp is the AP's own. A fold of down over rows that
    # are not the AP's - a card out while the wire carried the traffic - used
    # to blink it for as long as the fold lasted. Now health.overall leaves it
    # alone, the plane's wifi.ap verdict is the claim, and where the plane is
    # silent the netdev stands in: here, one that does not exist.
    unix_request(sock, "SET health.overall=down")
    seen = set()
    for _ in range(10):
        seen.add(brightness("lg6851f:wifi"))
        time.sleep(0.1)
    dark_through_down = seen == {"0"}   # the old rule turned both phases up inside a second
    signal_stays = brightness("lg6851f:4g-good") == "255"
    unix_request(sock, "SET health.check.wifi.ap=ok")
    okw4, _ = wait_until(lambda: brightness("lg6851f:wifi") == "255", 3)
    unix_request(sock, "SET health.check.wifi.ap=down")
    okw5, _ = wait_until(lambda: brightness("lg6851f:wifi") == "0", 3)
    unix_request(sock, "SET health.check.wifi.ap=unknown")
    time.sleep(1.0)   # five passes: no verdict is a steady state, not an edge to wait for
    unknown_is_silence = brightness("lg6851f:wifi") == "0"
    wifi_lamp = okw4 and okw5 and unknown_is_silence
    bound_fact, errors_fact = fact("led.bound"), fact("led.errors")
    signal_fact = fact("led.signal")

    led.stop(); s.children.remove(led); st.stop(); s.children.remove(st)
    return {"ok": col_5g and col_4g and amber_5g and ok3 and dark_on_99
                   and red_without_bearer and recovered and sim_absent_reds
                   and wan_on and wan_off and dark_through_down and signal_stays
                   and wifi_lamp,
            "col_5g": col_5g, "col_4g": col_4g, "amber_5g_is_orange": amber_5g,
            "rewrite_after_wipe": ok3,
            "dark_on_unknown_csq": dark_on_99,
            "red_only_without_bearer": red_without_bearer,
            "green_returns_at_once": recovered,
            "sim_absent_reds": sim_absent_reds,
            "wan_on_wire": wan_on, "wan_off_cellular": wan_off,
            "dark_through_fold_down": dark_through_down,
            "signal_stays_through_down": signal_stays,
            "wifi_lamp_follows_wifi_ap": wifi_lamp,
            "led.bound": bound_fact, "led.errors": errors_fact,
            "led.signal": signal_fact,
            "reason": "absolute levels every pass; red is the data plane's verdict, "
                      "an unknown reading is dark, a worse colour waits for the dwell, "
                      "and the wifi lamp is the AP's, whatever the fold says"}

def scenario_hwmon(s: Scenario) -> dict:
    """v5hwmon against a venue sensor tree (2026-11-17).

    The daemon reads thermal zones and the pwm-fan the way it will read
    them on the box, and publishes through a real v5state: the max is the
    max, the fan verdict follows command vs tach, and a stalled fan is a
    fault while a commanded-off fan is not.
    """
    import struct, threading

    base = s.path("hwmon")
    state_dir = base / "state"; state_dir.mkdir(parents=True, exist_ok=True)
    sock = state_dir / "state.sock"
    thermal = base / "thermal"
    hwmon = base / "hwmon"

    def make_tree(temps, pwm, rpm):
        shutil.rmtree(thermal, ignore_errors=True)
        shutil.rmtree(hwmon, ignore_errors=True)
        for i, t in enumerate(temps):
            z = thermal / ("thermal_zone%d" % i)
            z.mkdir(parents=True, exist_ok=True)
            (z / "temp").write_text("%d\n" % t, encoding="utf-8")
        f = hwmon / "hwmon0"
        f.mkdir(parents=True, exist_ok=True)
        (f / "name").write_text("pwmfan\n", encoding="utf-8")
        (f / "pwm1").write_text("%d\n" % pwm, encoding="utf-8")
        (f / "fan1_input").write_text("%d\n" % rpm, encoding="utf-8")

    st = s.start("v5state", "--state-dir", state_dir, "--socket", sock, "--no-events")
    ok, _ = wait_until(lambda: unix_request(sock, "PING") == "OK", 5)
    if not ok:
        raise RuntimeError("v5state socket did not become ready")

    def facts():
        return read_json(state_dir / "state.json").get("facts", {})

    make_tree([44000, 43150], 100, 2531)
    mon = s.start("v5hwmon", "--thermal-root", thermal, "--hwmon-root", hwmon,
                  "--state-socket", sock, "--interval-ms", 1000)
    ok, _ = wait_until(lambda: facts().get("hw.temp_max") == "44000", 5)
    healthy = ok and facts().get("hw.zones") == "2" and facts().get("hw.temp_ok") == "1"         and facts().get("hw.fan_rpm") == "2531" and facts().get("hw.fan_pwm") == "100"         and facts().get("hw.fan_ok") == "1"

    # a commanded fan whose tach went silent is the fault the row exists for
    make_tree([44000], 100, 40)
    ok2, _ = wait_until(lambda: facts().get("hw.fan_ok") == "0", 5)

    # a commanded-off fan agrees with silence
    make_tree([44000], 0, 0)
    time.sleep(1.2)  # v5t: clock-ok the fan's hysteresis is about a second
    quiet = facts().get("hw.fan_ok") == "1"

    mon.stop(); s.children.remove(mon); st.stop(); s.children.remove(st)
    return {"ok": healthy and ok2 and quiet,
            "healthy_tree": healthy, "stalled_fan_flagged": ok2,
            "commanded_off_agrees": quiet,
            "reason": "telemetry reads what the sensors say and judges command vs tach"}


def scenario_timed(s: Scenario) -> dict:
    """v5timed end to end against a real local SNTP responder (2026-11-17).

    Both device-found defects of the first night (the route gate reading a
    dead netdev name, the offset bound rejecting honest answers on a wrong
    clock) lived in exactly this path - daemon, socket, validation, step -
    and a host scenario would have caught them before the box did.
    """
    import struct, threading

    base = s.path("timed")
    state_dir = base / "state"; state_dir.mkdir(parents=True, exist_ok=True)
    sock = state_dir / "state.sock"
    servers = base / "servers.conf"
    servers.write_text("127.0.0.1\n", encoding="utf-8")

    st = s.start("v5state", "--state-dir", state_dir, "--socket", sock, "--no-events")
    ok, _ = wait_until(lambda: unix_request(sock, "PING") == "OK", 5)
    if not ok:
        raise RuntimeError("v5state socket did not become ready")
    unix_request(sock, "SET modem.reg=home")
    # v5timed's gate is modem.registered (ADR: NR reports, 2026-12-04), not
    # the older modem.reg. The scenario set only the old fact and the daemon
    # answered "bearer down" for eight seconds; no test asserted the result.
    unix_request(sock, "SET modem.registered=1")
    unix_request(sock, "SET modem.data_if_up=1")

    def gate_facts():
        f = read_json(state_dir / "state.json").get("facts", {})
        return (f.get("modem.registered") == "1" and
                f.get("modem.data_if_up") == "1")

    ok_gate, _ = wait_until(gate_facts, 5)
    if not ok_gate:
        raise RuntimeError("the route-gate facts never reached the snapshot")

    # A minimal SNTP responder on 127.0.0.1:123: sane stratum-2 answers.
    NTP_DELTA = 2208988800
    srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    srv.bind(("127.0.0.1", 0))
    port = srv.getsockname()[1]

    def answer(req, addr):
        now = time.time()
        secs = int(now) + NTP_DELTA
        frac = int((now % 1) * (1 << 32))
        rsp = bytearray(48)
        rsp[0] = 0x24  # LI=0 VN=4 mode=4
        rsp[1] = 2     # stratum 2
        rsp[24:32] = req[40:48]              # originate = client transmit
        rsp[32:40] = struct.pack(">II", secs, frac)  # receive
        rsp[40:48] = struct.pack(">II", secs, frac)  # transmit
        srv.sendto(bytes(rsp), addr)

    def serve():
        srv.settimeout(10)
        try:
            while True:
                req, addr = srv.recvfrom(64)
                answer(req, addr)
        except (socket.timeout, OSError):
            pass

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()

    def facts():
        return read_json(state_dir / "state.json").get("facts", {})

    # the daemon asks port 123 by default; point it at the responder's port
    proc = subprocess.run(
        [str(s.bin / "v5timed"), "--once", "--servers-file", str(servers),
         "--state-dir", str(state_dir), "--state-socket", str(sock),
         "--port", str(port), "--timeout-ms", "2000"],
        capture_output=True, text=True, timeout=30)
    # v5state lands pushes on its heartbeat, so the fact is watched for,
    # not assumed - the daemon exits the moment it publishes.
    ok_sync, _ = wait_until(lambda: facts().get("time.synced") == "1", 8)
    synced = facts().get("time.synced") == "1"
    offset = facts().get("time.offset_ms")
    source = facts().get("time.source")

    st.stop(); s.children.remove(st)
    srv.close()
    return {"ok": ok_sync and proc.returncode == 0 and source == "127.0.0.1",
            "rc": proc.returncode, "synced": synced,
            "offset_ms": offset, "source": source,
            "stderr": proc.stderr[-300:],
            "reason": "one validated answer from a real socket syncs and publishes"}

def _talk(sock_path: Path, line: str, timeout: float = 6.0) -> tuple[str, bool]:
    """Send one line, read to EOF. Returns (bytes received, saw_eof)."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(str(sock_path))
    except OSError:
        s.close()
        raise
    s.sendall(line.encode())
    buf = b""
    while True:
        try:
            chunk = s.recv(65536)
        except socket.timeout:
            s.close()
            return buf.decode(errors="replace"), False
        if not chunk:
            s.close()
            return buf.decode(errors="replace"), True
        buf += chunk


def scenario_netd_socket(s: Scenario) -> dict:
    """The status socket's lifetime, measured (the 2026-11-17 defect).

    On the box a `v5netd status` client sat in unix_stream_read_generic for
    good: the daemon accepted the connection, answered it and kept it open, so
    a client that reads until EOF never saw one. Four rules are measured here,
    against a venue model with no interfaces so the reconciler has nothing to
    write on this host: a reply is followed by EOF, a connection that sends
    nothing is closed by its deadline, concurrent clients do not block each
    other, and the CLI fails instead of waiting when nothing answers at all.
    """
    cfg = s.path("netd", "net.json")
    base = cfg.parent
    cfg.write_text(json.dumps({
        "schema": "v5.net.v1", "name": "venue",
        "ownership": {"addresses": False, "links": False},
        "reconcile_interval_ms": 1000,
        "interfaces": [],
    }) + "\n", encoding="utf-8")
    sysctl_root = base / "sysctl"
    sysctl_root.mkdir(parents=True, exist_ok=True)
    netid = base / "netid.env"
    netid.write_text("", encoding="utf-8")
    sock = base / "netd.sock"
    daemon = s.start("v5netd", "run", "--config", cfg, "--socket", sock,
                     "--state-dir", base / "state", "--netid", netid,
                     "--sysctl-root", sysctl_root)
    ok, _ = wait_until(lambda: sock.exists(), 10)
    if not ok:
        raise RuntimeError("v5netd never bound its socket")

    # 1. one command, one reply, then EOF
    ping_reply, ping_eof = _talk(sock, "PING\n")

    # 2. the framed answer: "OK <len>" and exactly len bytes of JSON
    status_reply, status_eof = _talk(sock, "STATUS\n")
    head, _, body = status_reply.partition("\n")
    framed = head.startswith("OK ") and head[3:].isdigit() and int(head[3:]) == len(body)
    generation = None
    if framed:
        try:
            generation = json.loads(body).get("generation")
        except ValueError:
            framed = False

    # 3. a connection that says nothing is closed by the daemon, not held
    idle_t0 = now_ms()
    silent = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    silent.settimeout(15)
    silent.connect(str(sock))
    idle_data = silent.recv(64)
    idle_ms = now_ms() - idle_t0
    silent.close()

    # 4. concurrent clients: each is served, none waits behind another
    t0 = now_ms()
    replies = [_talk(sock, "PING\n") for _ in range(3)]
    concurrent_ms = now_ms() - t0

    # 5. the CLI against this daemon: rc 0, JSON on stdout
    cli = subprocess.run([str(s.bin / "v5netd"), "status", "--socket", str(sock)],
                         capture_output=True, text=True, timeout=30)
    # 6. the CLI against a listener that never answers: bounded, non-zero
    stub = base / "silent.sock"
    listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    listener.bind(str(stub))
    listener.listen(4)
    t1 = now_ms()
    try:
        dead = subprocess.run([str(s.bin / "v5netd"), "status", "--socket", str(stub)],
                              capture_output=True, text=True, timeout=40)
    finally:
        listener.close()
    dead_ms = now_ms() - t1
    alive = daemon.proc.poll() is None
    return {
        "socket_ready": ok,
        "ping_reply": ping_reply,
        "ping_eof": ping_eof,
        "framed": framed,
        "generation": generation,
        "status_eof": status_eof,
        "idle_closed": idle_data == b"",
        "idle_ms": round(idle_ms, 1),
        "concurrent_ok": all(reply == "OK\n" and eof for reply, eof in replies),
        "concurrent_ms": round(concurrent_ms, 1),
        "cli_rc": cli.returncode,
        "cli_json": cli.stdout[:1] == "{",
        "cli_stdout": cli.stdout[:300],
        "dead_rc": dead.returncode,
        "dead_ms": round(dead_ms, 1),
        "dead_stderr": dead.stderr.strip()[:200],
        "daemon_alive": alive,
        "reason": "a reply ends in EOF, an idle connection is closed, and a silent peer "
                  "costs the CLI its deadline, not its operator",
    }


def argv_pids(argv: list) -> list:
    """The pids whose cmdline is exactly argv, token for token."""
    want = b"\0".join(str(a).encode() for a in argv) + b"\0"
    found = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open("/proc/" + entry + "/cmdline", "rb") as fh:
                if fh.read() == want:
                    found.append(int(entry))
        except OSError:
            continue
    return sorted(found)


def ppid_of(pid: int) -> int:
    """The parent of a pid, or -1 (the comm field may hold spaces and parens)."""
    try:
        with open("/proc/%d/stat" % pid, encoding="utf-8") as fh:
            stat = fh.read()
        return int(stat[stat.rindex(")") + 1:].split()[1])
    except (OSError, ValueError, IndexError):
        return -1


def workers_of(argv: list, leader: int) -> list:
    """The processes with this unit's argv that are not the unit itself."""
    return [pid for pid in argv_pids(argv) if pid != leader]


def scenario_super_workers(s: Scenario) -> dict:
    """A restart asks first, and a unit's forked workers do not outlive it.

    Two halves of the 2026-11-25 resolver outage
    (docs/investigations/dnsmasq-workers.md), against a real supervisor and a
    unit shaped like dnsmasq: it forks a process that keeps the unit's argv,
    ignores SIGTERM and outlives the unit.

    1. RESTART must stop the unit with SIGTERM, not with the deadline's
       SIGKILL: the supervisor's own record says "stopping" and, for a unit
       that honours the term, never says "killing". Until 2026-11-26 the
       request skipped the state plan() stops from, and every restart was the
       kill three seconds later.
    2. With kill_group the worker is gone once the unit is replaced, whether
       the unit was restarted or killed. Without it the same worker survives,
       which is what the flag is for and why it is per unit.
    """
    state_dir = s.path("workers", "state")
    state_sock = s.path("workers", "state.sock")
    log_sock = s.path("workers", "log.sock")
    super_sock = s.path("workers", "super.sock")
    logs = s.path("workers", "logs")
    services = s.path("workers", "services")
    services.mkdir(parents=True, exist_ok=True)
    script = s.path("workers", "forker.sh")
    # A subshell does not exec, so it keeps the unit's argv, and it ignores
    # TERM inside itself: the worker is what only a kill reaches, while the
    # unit still honours the term. Bounded, so nothing this scenario starts
    # outlives it.
    script.write_text(
        "#!/bin/sh\n"
        "end=$(( $(date +%s) + 20 ))\n"
        "(trap '' TERM; while [ \"$(date +%s)\" -lt \"$end\" ]; do sleep 1; done) &\n"
        "echo \"worker=$!\"\n"
        "end=$(( $(date +%s) + 55 ))\n"
        "while [ \"$(date +%s)\" -lt \"$end\" ]; do sleep 1; done\n",
        encoding="utf-8",
    )
    script.chmod(0o755)
    (services / "forker.svc").write_text(
        "name = forker\nexec = /bin/sh\nargs = " + str(script) +
        "\nkill_group = 1\nrespawn = always\nbackoff_base_ms = 100\n"
        "stop_timeout_ms = 3000\nstable_ms = 20000\n",
        encoding="utf-8",
    )
    (services / "loner.svc").write_text(
        "name = loner\nexec = /bin/sh\nargs = " + str(script) + " loner\n"
        "respawn = always\nbackoff_base_ms = 100\nstop_timeout_ms = 3000\n"
        "stable_ms = 20000\n",
        encoding="utf-8",
    )
    fork_argv = ["/bin/sh", str(script)]
    lone_argv = ["/bin/sh", str(script), "loner"]
    out = {
        "reason": "a restart is a request to stop, and a unit's workers go when it does",
    }
    try:
        s.start("v5state", "--state-dir", state_dir, "--socket", state_sock, "--no-events")
        s.start("v5logd", "--log-dir", logs, "--socket", log_sock, "--state-socket", state_sock,
                "--alert-file", logs / "alert.json", "--min-free", "1")
        s.start("v5super", "--manifest-dir", services, "--socket", super_sock,
                "--state-socket", state_sock, "--log-socket", log_sock)

        def status(name: str) -> dict:
            reply = unix_request(super_sock, "STATUS " + name)
            if not reply.startswith("OK "):
                return {}
            return json.loads(reply[3:])

        def settled_pid(name: str, old: int) -> int:
            """The pid of a running instance that is not `old`, or 0."""
            svc = status(name)
            pid = svc.get("pid", 0)
            if svc.get("state") == "running" and pid > 0 and pid != old:
                return pid
            return 0

        # both units up, each with its worker beside it
        ok, _ = wait_until(lambda: settled_pid("forker", 0) > 0 and settled_pid("loner", 0) > 0, 8)
        p1 = settled_pid("forker", 0)
        l1 = settled_pid("loner", 0)
        ok, _ = wait_until(lambda: len(argv_pids(fork_argv)) == 2 and len(argv_pids(lone_argv)) == 2, 6)
        out["worker_forked"] = ok and p1 > 0 and l1 > 0
        # The worker is the unit's child and keeps the unit's argv: the shape
        # that read as "matches=2" on the box.
        first_workers = workers_of(fork_argv, p1)
        w1 = first_workers[0] if len(first_workers) == 1 else 0
        out["worker_is_the_units_child"] = w1 > 0 and ppid_of(w1) == p1

        # 1. a restart is asked, then the unit's worker is gone with it
        if p1 and w1:
            reply = unix_request(super_sock, "RESTART forker")
            t0 = now_ms()
            ok, _ = wait_until(lambda: settled_pid("forker", p1) > 0, 6)
            restart_ms = now_ms() - t0
            out["restart_reply"] = reply
            p2 = settled_pid("forker", p1) if ok else 0
            # the replacement forks a worker of its own, so what must be gone
            # is the one the old unit forked
            gone, _ = wait_until(lambda: p2 > 0 and w1 not in argv_pids(fork_argv), 4)
            out["worker_gone_after_restart"] = gone
            out["restart_in_ms"] = round(restart_ms, 1)
            # asked, not killed: a unit that honours the term is never "killing"
            out["restart_asked_first"] = wait_until(
                lambda: "stopping forker pid=%d" % p1 in read_text(logs / "messages.log"), 4)[0]
            out["restart_never_killed"] = (
                "killing forker pid=%d" % p1) not in read_text(logs / "messages.log")
            # 2. a unit that dies by a kill takes its worker with it.
            # The replacement reports "running" before it forks, so wait for
            # the fork instead of reading once: on a slower host the read came
            # back empty and both this half and its verdict were lost (CI,
            # 2026-11-27 - the test then failed on a missing key, not a fact).
            # 15 s, not 4: a shared CI runner measured a 1 s health contract
            # at 1.76 s on the same job, and a fork missed under that load
            # says nothing about the supervisor (2026-11-27).
            wait_until(lambda: len(workers_of(fork_argv, p2)) == 1, 15)
            workers = workers_of(fork_argv, p2)
            w2 = workers[0] if len(workers) == 1 else 0
            if p2 and w2:
                os.kill(p2, signal.SIGKILL)
                ok, _ = wait_until(lambda: settled_pid("forker", p2) > 0, 6)
                p3 = settled_pid("forker", p2) if ok else 0
                out["worker_gone_after_kill"] = wait_until(
                    lambda: p3 > 0 and w2 not in argv_pids(fork_argv), 4)[0]

        # 3. without the flag the worker outlives its unit: the default is
        #    unchanged, so the flag is a choice each unit makes
        loner_workers = workers_of(lone_argv, l1)
        wl1 = loner_workers[0] if len(loner_workers) == 1 else 0
        if l1 and wl1:
            unix_request(super_sock, "RESTART loner")
            ok, _ = wait_until(lambda: settled_pid("loner", l1) > 0, 6)
            l2 = settled_pid("loner", l1) if ok else 0
            # the old worker is still there, and no longer the unit's child
            out["loner_worker_survived"] = (
                l2 > 0 and wl1 in argv_pids(lone_argv) and ppid_of(wl1) != l2)
    finally:
        for argv in (fork_argv, lone_argv):
            for pid in argv_pids(argv):
                try:
                    os.kill(pid, signal.SIGKILL)
                except OSError:
                    pass
    return out
EV_KEY, EV_SYN, KEY_RESTART = 1, 0, 0x198
REPO = Path(__file__).resolve().parents[2]


def input_event(value: int, type_: int = EV_KEY, code: int = KEY_RESTART) -> bytes:
    """One struct input_event as the kernel writes it on a 64-bit host."""
    return struct.pack("@qqHHi", 0, 0, type_, code, value)


def scenario_reset_key(s: Scenario) -> dict:
    """The Reset key end to end, in its own venue (ADR-0043).

    The real v5keyd reads KEY_RESTART events from a pipe in place of the
    input device, the real v5reset stages and then performs the request
    against a /data of this venue's, and v5state carries the facts. Five
    things are measured: a short press only acknowledges itself; a hold
    through the threshold asks for the defaults and removes nothing yet (the
    removal is the next boot's); a pending update makes the request refuse,
    and the panel says so; a key that is down when the reader starts never
    fires until it is seen up; and v5reset boot then empties the table and
    keeps the rest.
    """
    base = s.path("reset-key")
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    sock = state_dir / "state.sock"
    events = base / "events"
    os.mkfifo(events)
    data = base / "data"
    marker = data / "v5/run/v5reset.requested"
    for rel, text in (("v5/etc/wifi.json", '{"ssid":"mine"}\n'),
                      ("v5/update/state", "floor=5.0.0-alpha.39.dev.1\n"),
                      ("v5/logs/messages.log", "line\n")):
        p = data / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
    # the repository's v5reset, pointed at this venue's /data by the same
    # V5_ overrides the device never sets
    tool = base / "v5reset-venue.sh"
    tool.write_text(
        "#!/bin/sh\n"
        'V5_DATA="%s" V5_RESET_PATHS="%s" V5_UPDATE_DIR="%s" '
        'exec sh "%s" "$@"\n'
        % (data, REPO / "configs/reset/paths.tsv", data / "v5/update",
           REPO / "rootfs/usr/sbin/v5reset"),
        encoding="utf-8")
    tool.chmod(0o755)
    hold_ms = 1200

    # --no-reboot on every instance, and that is not a formality: the reboot
    # is a real system call. The first run of this scenario left it off and
    # v5keyd, doing exactly what it is built for, rebooted the Linux host the
    # test was running on.
    def start(*extra: str) -> Child:
        return s.start("v5keyd", "--event", events, "--state-socket", sock,
                       "--log-socket", base / "no-sink.sock", "--reset-tool", tool,
                       "--hold-ms", hold_ms, "--ack-ms", 1500, "--refused-ms", 2500,
                       "--no-reboot", *extra)

    def fact(k: str):
        try:
            return read_json(state_dir / "state.json").get("facts", {}).get(k)
        except (OSError, ValueError):
            return None

    def press(value: int) -> None:
        with events.open("wb") as fh:
            fh.write(input_event(value))

    def messages() -> list:
        out = []
        for f in sorted((base / "logspool").glob("*.jsonl")) if (base / "logspool").is_dir() else []:
            for line in read_text(f).splitlines():
                try:
                    out.append(json.loads(line).get("msg", ""))
                except ValueError:
                    pass
        return out

    st = s.start("v5state", "--state-dir", state_dir, "--socket", sock, "--no-events")
    ok, _ = wait_until(lambda: unix_request(sock, "PING") == "OK", 5)
    if not ok:
        raise RuntimeError("v5state socket did not become ready")

    out: dict = {}
    keyd = start()
    out["start_facts"] = wait_until(
        lambda: fact("key.panel") == "idle" and fact("key.stuck") == "0"
        and fact("key.presses") == "0", 5)[0]

    # 1. a short press acknowledges itself and costs nothing else
    press(1)
    time.sleep(0.3)
    press(0)
    out["short_ack"] = wait_until(lambda: fact("key.panel") == "ack", 3)[0]
    out["short_counted"] = wait_until(lambda: fact("key.presses") == "1", 3)[0]
    out["short_returns"] = wait_until(lambda: fact("key.panel") == "idle", 5)[0]
    out["short_no_marker"] = not marker.exists()

    # 2. a hold through the threshold asks the real v5reset, and removes
    #    nothing: the removal is the next boot's
    press(1)
    out["hold_bar_shows"] = wait_until(lambda: str(fact("key.panel")).startswith("hold:"), 3)[0]
    out["armed"] = wait_until(lambda: fact("key.panel") == "armed", 6)[0]
    out["marker_staged"] = wait_until(marker.exists, 3)[0]
    out["marker_by_key"] = marker.exists() and "by=key\n" in marker.read_text(encoding="utf-8")
    out["nothing_removed_yet"] = (data / "v5/etc/wifi.json").exists()
    press(0)
    out["released"] = wait_until(lambda: fact("key.panel") == "idle", 4)[0]
    out["one_request"] = (marker.exists()
                          and marker.read_text(encoding="utf-8").count("format=") == 1)

    # 3. a pending update makes the request refuse; the panel says so, and
    #    the press that follows is a new press
    marker.unlink()
    (data / "v5/update/pending").write_text("job\n", encoding="utf-8")
    press(1)
    out["refused_shown"] = wait_until(lambda: fact("key.panel") == "refused", 6)[0]
    press(0)
    out["refused_no_marker"] = not marker.exists()
    out["refused_logged"] = wait_until(
        lambda: any("reset refused: " in m and "update job is pending" in m for m in messages()), 3)[0]
    (data / "v5/update/pending").unlink()
    out["refused_ends"] = wait_until(lambda: fact("key.panel") == "idle", 6)[0]
    press(1)
    time.sleep(0.3)
    press(0)
    out["press_after_refusal"] = wait_until(lambda: fact("key.presses") == "2", 3)[0]

    # 4. a key down at the start is ignored until it is seen up
    keyd.stop()
    s.children.remove(keyd)
    stuck = start("--down-at-start")
    out["stuck_fact"] = wait_until(
        lambda: fact("key.stuck") == "1" and fact("key.panel") == "stuck", 5)[0]
    time.sleep(3 * hold_ms / 1000.0)
    out["stuck_never_fires"] = not marker.exists() and fact("key.panel") == "stuck"
    press(0)
    out["stuck_cleared"] = wait_until(
        lambda: fact("key.stuck") == "0" and fact("key.panel") == "idle", 4)[0]
    press(1)
    out["works_after_release"] = wait_until(lambda: fact("key.panel") == "armed", 6)[0]
    out["staged_after_release"] = wait_until(marker.exists, 3)[0]
    press(0)
    stuck.stop()
    s.children.remove(stuck)
    st.stop()
    s.children.remove(st)
    out["held_line"] = any("reset key held" in m for m in messages())
    out["released_line"] = any("it is watched again" in m for m in messages())

    # 5. the next boot: v5reset empties the table and keeps the rest
    boot = subprocess.run(
        ["sh", str(REPO / "rootfs/usr/sbin/v5reset"), "boot"],
        env={"V5_DATA": str(data), "V5_RESET_PATHS": str(REPO / "configs/reset/paths.tsv"),
             "V5_UPDATE_DIR": str(data / "v5/update"), "PATH": os.environ.get("PATH", "")},
        capture_output=True, text=True, timeout=30)
    out["boot_rc"] = boot.returncode
    etc = data / "v5/etc"
    out["etc_emptied"] = etc.is_dir() and not any(etc.iterdir())
    out["update_kept"] = (data / "v5/update/state").exists()
    out["logs_kept"] = (data / "v5/logs/messages.log").exists()
    out["marker_gone"] = not marker.exists()
    return out


KEY_POWER = 116


def scenario_power_key(s: Scenario) -> dict:
    """The POWER key end to end, in its own venue (ADR-0044).

    The real v5keyd reads KEY_RESTART and KEY_POWER from two pipes in place
    of the two input devices, and v5state carries the facts. The power tool
    is this venue's: a script that writes a marker where the box's
    /bin/poweroff would stop the system. Measured: a short press does
    nothing; a hold through the threshold runs the tool once and publishes
    power.state=off; --no-poweroff makes the hold harmless; a key down at
    the start never fires; the two keys do not fire each other; --no-power
    publishes no power.state; and a threshold at the PMIC's own cut is
    refused on the command line.
    """
    base = s.path("power-key")
    state_dir = base / "state"
    state_dir.mkdir(parents=True, exist_ok=True)
    sock = state_dir / "state.sock"
    reset_events = base / "reset-events"
    power_events = base / "power-events"
    os.mkfifo(reset_events)
    os.mkfifo(power_events)
    asked = base / "poweroff.asked"
    tool = base / "poweroff-venue.sh"
    tool.write_text('#!/bin/sh\necho "$0 $@" >> "%s"\n' % asked, encoding="utf-8")
    tool.chmod(0o755)
    reset_tool = base / "v5reset-must-not-run.sh"
    reset_tool.write_text('#!/bin/sh\necho run >> "%s.reset-marker"\nexit 1\n' % reset_tool,
                          encoding="utf-8")
    reset_tool.chmod(0o755)

    def reset_runs() -> int:
        marker = Path(str(reset_tool) + ".reset-marker")
        return marker.read_text(encoding="utf-8").count("run") if marker.exists() else 0

    power_hold_ms = 1000

    def start(*extra: str) -> Child:
        return s.start("v5keyd", "--event", reset_events, "--power-event", power_events,
                       "--state-socket", sock, "--log-socket", base / "no-sink.sock",
                       "--reset-tool", reset_tool, "--hold-ms", 1200,
                       "--power-tool", tool, "--power-hold-ms", power_hold_ms,
                       "--no-reboot", *extra)

    def fact(k: str):
        try:
            return read_json(state_dir / "state.json").get("facts", {}).get(k)
        except (OSError, ValueError):
            return None

    def press(path: Path, value: int, code: int) -> None:
        with path.open("wb") as fh:
            fh.write(input_event(value, EV_KEY, code))

    seen: list = []

    def messages() -> list:
        """Every line every instance said. The venue keeps one log file per
        program and rewrites it at each start, so the lines are collected
        before each instance is stopped."""
        out = []
        for f in sorted((base.parent / "logs").glob("v5keyd*.out")):
            out += [line.split(": ", 1)[-1] for line in read_text(f).splitlines()
                    if line.startswith("lg6151m-keyd: ")]
        return out

    def collect() -> None:
        for m in messages():
            if m not in seen:
                seen.append(m)

    def said(text: str) -> bool:
        return any(text in m for m in seen)

    st = s.start("v5state", "--state-dir", state_dir, "--socket", sock, "--no-events")
    ok, _ = wait_until(lambda: unix_request(sock, "PING") == "OK", 5)
    if not ok:
        raise RuntimeError("v5state socket did not become ready")
    out: dict = {}
    keyd = start()
    out["start_facts"] = wait_until(
        lambda: fact("power.state") == "idle" and fact("key.panel") == "idle", 5)[0]

    # 1. a short press does nothing, and says so
    press(power_events, 1, KEY_POWER)
    time.sleep(0.3)
    press(power_events, 0, KEY_POWER)
    out["short_returns_idle"] = wait_until(lambda: fact("power.state") == "idle", 4)[0]
    time.sleep(0.3)
    out["short_no_tool"] = not asked.exists()
    collect()
    out["short_logged"] = said("power key pressed") and said("nothing done")

    # 2. a hold through the threshold runs the power tool once, and the fact says off
    press(power_events, 1, KEY_POWER)
    out["hold_shows"] = wait_until(lambda: str(fact("power.state")).startswith("hold:"), 3)[0]
    out["off"] = wait_until(lambda: fact("power.state") == "off", 6)[0]
    out["tool_ran_once"] = wait_until(asked.exists, 3)[0]
    time.sleep(0.5)
    out["tool_once_only"] = asked.exists() and asked.read_text(encoding="utf-8").count("\n") == 1
    collect()
    out["held_line"] = said("power key held")
    out["reset_untouched"] = fact("key.panel") == "idle" and not reset_runs()
    press(power_events, 0, KEY_POWER)
    keyd.stop()
    s.children.remove(keyd)

    # 3. --no-poweroff: the same hold is harmless, and "off" is never published
    asked.unlink()
    quiet = start("--no-poweroff")
    out["restarted_idle"] = wait_until(lambda: fact("power.state") == "idle", 5)[0]
    press(power_events, 1, KEY_POWER)
    time.sleep(power_hold_ms / 1000.0 + 0.5)
    collect()
    out["no_poweroff_harmless"] = said("--no-poweroff")
    time.sleep(0.5)
    out["no_poweroff_no_tool"] = not asked.exists()
    out["no_poweroff_not_off"] = fact("power.state") != "off"
    press(power_events, 0, KEY_POWER)
    out["no_poweroff_idle_again"] = wait_until(lambda: fact("power.state") == "idle", 4)[0]

    # 4. the keys do not fire each other: the Reset key's own threshold is
    #    not the power key's, and the other way round
    # (the Reset key's own threshold, 1200 ms here, is crossed by this hold:
    # its tool runs once and refuses, as this venue's reset tool always does)
    press(reset_events, 1, KEY_RESTART)
    time.sleep(power_hold_ms / 1000.0 + 0.6)
    out["reset_hold_no_power"] = not asked.exists() and fact("power.state") == "idle"
    press(reset_events, 0, KEY_RESTART)
    out["reset_hold_is_reset"] = reset_runs() == 1
    press(power_events, 1, KEY_POWER)
    time.sleep(0.3)
    press(power_events, 0, KEY_POWER)
    time.sleep(0.3)
    out["power_press_no_reset"] = reset_runs() == 1 and fact("key.presses") == "0"
    collect()
    quiet.stop()
    s.children.remove(quiet)

    # 5. a key down at the start is ignored until it is seen up
    stuck = start("--down-at-start", "--no-poweroff")
    out["stuck_fact"] = wait_until(lambda: fact("power.state") == "stuck", 5)[0]
    time.sleep(3 * power_hold_ms / 1000.0)
    out["stuck_never_fires"] = not asked.exists() and fact("power.state") == "stuck"
    press(power_events, 0, KEY_POWER)
    out["stuck_cleared"] = wait_until(lambda: fact("power.state") == "idle", 4)[0]
    stuck.stop()
    s.children.remove(stuck)

    # 6. the key's driver arrives after the daemon (the supervisor starts
    #    v5keyd before the boot scripts load it): the key is picked up late
    late = base / "late-power-events"
    early = s.start("v5keyd", "--event", reset_events, "--power-event", late,
                    "--state-socket", sock, "--log-socket", base / "no-sink.sock",
                    "--reset-tool", reset_tool, "--hold-ms", 1200, "--no-poweroff",
                    "--power-tool", tool, "--power-hold-ms", power_hold_ms,
                    "--power-wait-ms", 8000)
    time.sleep(0.8)
    out["late_not_yet"] = not late.exists() and early.proc.poll() is None
    os.mkfifo(late)
    out["late_found"] = wait_until(
        lambda: any("for the power key" in m for m in messages()), 6)[0]
    out["late_fact"] = wait_until(lambda: fact("power.state") == "idle", 3)[0]
    press(late, 1, KEY_POWER)
    out["late_hold_shows"] = wait_until(lambda: str(fact("power.state")).startswith("hold:"), 3)[0]
    press(late, 0, KEY_POWER)
    early.stop()
    s.children.remove(early)

    # 7. --no-power: the daemon starts and keeps the Reset key without
    #    looking for a POWER key (the fact stays whatever the bus last held)
    plain = s.start("v5keyd", "--event", reset_events, "--state-socket", sock,
                    "--log-socket", base / "no-sink.sock", "--reset-tool", reset_tool,
                    "--hold-ms", 1200, "--no-reboot", "--no-power")
    time.sleep(0.8)
    out["no_power_runs"] = plain.proc.poll() is None and fact("key.panel") == "idle"
    plain.stop()
    s.children.remove(plain)

    # 8. the command line refuses a threshold at the PMIC's own cut
    ref = s.start("v5keyd", "--event", reset_events, "--power-event", power_events,
                  "--power-tool", tool, "--power-hold-ms", 8000)
    out["ceiling_refused"] = wait_until(lambda: ref.proc.poll() is not None, 5)[0] \
        and ref.proc.poll() == 2
    ref.stop()
    s.children.remove(ref)

    st.stop()
    s.children.remove(st)
    return out


# name -> (scenario, tier). A `deterministic` scenario finishes in about a
# second and asserts nothing about time; a `realtime` one waits for the
# product's own timers - a key held four seconds, a socket idle five - and is
# the contracts tier's (test-discipline.md). The order is the run's order.
SCENARIOS = {
    "state": (scenario_state, "deterministic"),
    "super": (scenario_super, "deterministic"),
    "health": (scenario_health, "deterministic"),
    "health_verdict": (scenario_health_verdict, "deterministic"),
    "logd": (scenario_logd, "deterministic"),
    "cfg": (scenario_cfg, "deterministic"),
    "ctl": (scenario_ctl, "deterministic"),
    "super_stdio": (scenario_super_stdio, "deterministic"),
    "super_workers": (scenario_super_workers, "deterministic"),
    "health_self_attestation": (scenario_health_self_attestation, "deterministic"),
    "health_intake": (scenario_health_intake, "deterministic"),
    "timed": (scenario_timed, "deterministic"),
    "hwmon": (scenario_hwmon, "realtime"),
    "led": (scenario_led, "realtime"),
    "health_generation": (scenario_health_generation, "realtime"),
    "health_liveness": (scenario_health_liveness, "realtime"),
    "health_age_clock": (scenario_health_age_clock, "realtime"),
    "reset_key": (scenario_reset_key, "realtime"),
    "power_key": (scenario_power_key, "realtime"),
    "netd_socket": (scenario_netd_socket, "realtime"),
}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", required=True, type=Path, help="directory with the host binaries")
    ap.add_argument("--report", required=True, type=Path)
    ap.add_argument("--only", default="",
                    help="comma-separated scenario names, for a fast loop")
    ap.add_argument("--tier", default="all", choices=("all", "deterministic", "realtime"),
                    help="run one tier's scenarios (default: all, in the run's order)")
    args = ap.parse_args()
    only = {name.strip() for name in args.only.split(",") if name.strip()}

    report = {"report_version": REPORT_VERSION, "generated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
              "platform": sys.platform, "python": sys.version.split()[0], "scenarios": {}}
    scenario = Scenario(args.bin)
    try:
        for name, (fn, tier) in SCENARIOS.items():
            if args.tier != "all" and tier != args.tier:
                continue
            if only and name not in only:
                continue
            started = now_ms()
            try:
                result = fn(scenario)
                result["elapsed_ms"] = round(now_ms() - started, 1)
                report["scenarios"][name] = result
            except Exception as exc:  # keep going: the unittest reports the detail
                report["scenarios"][name] = {
                    "error": f"{type(exc).__name__}: {exc}",
                    "traceback": traceback.format_exc(),
                    "elapsed_ms": round(now_ms() - started, 1),
                }
            finally:
                # Each scenario must start from an empty process set: the health
                # judgment scans every /proc entry with exact argv equality, so a
                # leftover child from the previous scenario would be a duplicate.
                scenario.cleanup()
    finally:
        scenario.cleanup()
        report["tmp_dir"] = str(scenario.tmp)

    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    failed = [name for name, value in report["scenarios"].items() if "error" in value]
    print("scenarios: %d, failed: %s" % (len(report["scenarios"]), ", ".join(failed) or "none"))
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
