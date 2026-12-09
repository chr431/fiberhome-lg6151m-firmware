#!/usr/bin/env python3
"""The engine's `uplink` domain over real sockets (ADR-0054, ADR-0055).

Run in the proving venue (tools/test/v5t.py finds it):

    python3 tests/unit/webd_uplink_test.py /path/to/v5webd /path/to/v5uplink

The daemon is the real one and so is the link document's owner, v5uplink,
which judges the document, renders the two files the boot chain reads, names
its default and lists its packages. What the venue plays is the box around
them: the supervisor's socket (a RESTART that writes what the runner would),
v5netd's socket (the addresses it reports), and the boot script's address path
(a script that makes v5netd "report" what the rendered files say, unless the
case says otherwise).

What is judged, each on what lands on the disk or on the socket:

- the view before any document: the image default, the packages, no trial;
- a first apply writes the baseline from the older files and is no trial;
- a document that omits its defaults is the same network as one that says
  them: the stored form is the owner's, so no trial opens for nothing;
- the owner's refusals are the engine's 400s, in the owner's words;
- a password goes to its file and never into the document; the view says only
  that it is set;
- an address change is a trial: `tentative`, a pending record, a 409 on other
  writes, a confirm that keeps, a window that undoes, `keep: false`, and a
  password changed on trial back after the undo;
- DELETE is a trial when it moves the address, and no trial when it does not;
- a verify that disagrees restores the previous document before the answer;
- the socket's CONFIRM line;
- a record found at an engine's start: a pending one is undone, and an undone
  or a confirmed one is recorded once.

Every assertion is a line; the exit status is the verdict. The window is a
venue's (under a second): the real one is 60 s and is this page's number.
"""
from __future__ import annotations

import json
import os
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import webd_http_test as base  # noqa: E402  (the venue, the credential, the client)

FAILS = []
CHECKS = 0


def check(cond, name, detail=""):
    global CHECKS
    CHECKS += 1
    if cond:
        print("ok   " + name)
    else:
        print("FAIL " + name + (" :: " + str(detail)[:400] if detail else ""))
        FAILS.append(name)


ROOT = Path(__file__).resolve().parents[2]
WINDOW_MS = 700            # a venue's trial window
START_WINDOW_MS = 60000    # the daemon that must still hold a trial when it stops
WAIT_MS = 1500             # how long an apply waits for the runner's word
# With UPLINK_TEST_SLOW_S=N the suite ends with ADR-0034's contract for the
# jobs a trial brings: the address path is made to take N seconds, past the
# 15 s web.serve's health check allows, and the loop is judged while it runs.
SLOW_S = int(os.environ.get("UPLINK_TEST_SLOW_S", "0"))

GOOD = {"schema": "v5.uplink.plugin.v1", "id": "good", "name": "Good plugin", "version": "1.2.3",
        "entry": "main.lua", "capabilities": {"http": True},
        "fields": [{"key": "username", "type": "string", "label": {"en": "User name"}, "required": True},
                   {"key": "password", "type": "password", "label": {"en": "Password"}, "required": True}]}
DEFAULT_WAN = {"enable": True, "address": {"mode": "none"}, "login": {"mode": "none"}}
HOOK = {"mode": "hook", "cmd": "net-plan", "interval_s": 600}
PLUGIN = {"mode": "plugin", "plugin": "good", "interval_s": 300, "settings": {"username": "alice"}}
PLAIN = {"mode": "plugin", "plugin": "plain", "interval_s": 300, "settings": {"username": "alice"}}
STATIC = {"mode": "static", "address": "198.51.100.10", "prefix": 24, "gateway": "198.51.100.1"}
OTHER = {"mode": "static", "address": "203.0.113.28", "prefix": 25, "gateway": "203.0.113.126"}

# The boot script's address path, as a venue plays it: it records how it was
# called, and - unless the case says otherwise - makes v5netd report exactly
# what the rendered wan.env says, which is what the real path installs.
S36 = r"""#!/bin/sh
printf '%s\n' "$*" >> "$UPLINK_TEST_S36LOG"
if [ -f "$UPLINK_TEST_FAIL" ]; then
    echo "wan: FAIL the address path failed"
    exit 1
fi
if [ -f "$UPLINK_TEST_SLOW" ]; then
    sleep "$(cat "$UPLINK_TEST_SLOW")"
fi
[ -f "$UPLINK_TEST_KEEP" ] && exit 0
. "$UPLINK_TEST_ETC/wan.env" 2>/dev/null || true
if [ "${WAN_ENABLE:-1}" != 0 ] && [ "$WAN_MODE" = static ]; then
    printf '{"schema":"v5.net.state.v1","links":[],"addresses":[{"interface":"eth1","address":"%s","prefix":%s,"family":"ipv4","permanent":true}],"routes":[]}\n' \
        "${WAN_ADDR%/*}" "${WAN_ADDR#*/}" > "$UPLINK_TEST_NETD"
else
    printf '{"schema":"v5.net.state.v1","links":[],"addresses":[],"routes":[]}\n' > "$UPLINK_TEST_NETD"
fi
exit 0
"""


class LineSocket(threading.Thread):
    """A unix socket that answers one line per connection, as the box's daemons
    do: v5netd's `OK <len>` and a body, the supervisor's one line."""

    def __init__(self, path: Path, handler):
        super().__init__(daemon=True)
        self.path, self.handler, self.ready = str(path), handler, threading.Event()
        self.srv = None

    def run(self):
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(self.path)
        srv.listen(16)
        self.srv = srv
        self.ready.set()
        while True:
            try:
                conn, _ = srv.accept()
            except OSError:
                return
            try:
                conn.settimeout(5)
                buf = b""
                while not buf.endswith(b"\n"):
                    piece = conn.recv(4096)
                    if not piece:
                        break
                    buf += piece
                reply = self.handler(buf.decode("utf-8", "replace").strip())
                if reply:
                    conn.sendall(reply)
            except OSError:
                pass
            finally:
                conn.close()

    def stop(self):
        if self.srv is not None:
            try:
                self.srv.close()
            except OSError:
                pass


def main() -> int:
    webd, uplink = sys.argv[1], sys.argv[2]
    root = Path(tempfile.mkdtemp(prefix="v5webd-uplink-"))
    try:
        base.write_venue(root)
        etc, secrets, run = root / "etc", root / "secrets", root / "run"
        for p in (etc, secrets, run, root / "plugins" / "good"):
            p.mkdir(parents=True)
        (root / "plugins" / "good" / "plugin.json").write_text(json.dumps(GOOD), encoding="utf-8")
        (root / "plugins" / "good" / "main.lua").write_text("return nil\n", encoding="utf-8")
        (root / "plugins" / "plain").mkdir()
        plain = dict(GOOD, id="plain", name="Plain plugin", fields=[GOOD["fields"][0]])
        (root / "plugins" / "plain" / "plugin.json").write_text(json.dumps(plain), encoding="utf-8")
        (root / "plugins" / "plain" / "main.lua").write_text("return nil\n", encoding="utf-8")
        (root / "plugins" / "net-plan").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        (root / "plugins" / "net-plan").chmod(0o755)
        s36 = root / "s36.sh"
        s36.write_text(S36, encoding="utf-8", newline="\n")
        s36.chmod(0o755)
        # The older files: a wan.env and an uplink.conf, and no document.
        (etc / "wan.env").write_text("WAN_MODE=dhcp\nWAN_METRIC=100\n", encoding="utf-8")
        (etc / "uplink.conf").write_text("UPLINK_ENABLE=1\nUPLINK_INTERVAL=120\nAUTHD_CMD=net-plan\n",
                                         encoding="utf-8")
        doc, prev, pending = etc / "uplink.json", etc / "uplink.json.prev", etc / "uplink.json.pending"
        good_dir = secrets / "uplink" / "wan" / "good"
        pw_file, pw_prev = good_dir / "password", good_dir / "password.prev"
        state, plan = run / "wan.state", run / "wan.plan.json"
        audit = root / "logs" / "control.tsv"
        s36log, superlog, netd_json = root / "s36.log", root / "super.log", root / "netd.json"
        os.environ.update({
            "UPLINK_TEST_S36LOG": str(s36log), "UPLINK_TEST_FAIL": str(root / "s36.fail"),
            "UPLINK_TEST_KEEP": str(root / "s36.keep"), "UPLINK_TEST_ETC": str(etc),
            "UPLINK_TEST_NETD": str(netd_json), "UPLINK_TEST_SLOW": str(root / "s36.slow"),
        })
        (root / "s36.fail").unlink(missing_ok=True)
        (root / "s36.keep").unlink(missing_ok=True)
        (root / "s36.slow").unlink(missing_ok=True)
        netd_json.write_text('{"schema":"v5.net.state.v1","links":[],"addresses":[],"routes":[]}',
                             encoding="utf-8")
        super_mode = root / "super.mode"
        super_mode.write_text("ok", encoding="utf-8")
        super_pw_seen = []

        def netd_handler(line):
            if line == "DUMP":
                body = netd_json.read_bytes()
                return b"OK %d\n" % len(body) + body
            if line == "STATUS":
                body = json.dumps({"converged": True, "probe": {"path": "bearer"}, "egress": None}).encode()
                return b"OK %d\n" % len(body) + body
            return b"ERR command\n"

        def super_handler(line):
            with open(superlog, "a", encoding="utf-8") as fh:
                fh.write(line + "\n")
            if line.startswith("RESTART "):
                super_pw_seen.append(pw_file.read_text(encoding="utf-8") if pw_file.is_file() else None)
                mode = super_mode.read_text(encoding="utf-8").strip()
                if mode == "absent":
                    plan.unlink(missing_ok=True)
                if mode in ("ok", "absent"):
                    # What a run leaves: the word, why it ran, its reason, the
                    # certificate's word - and, for a login, its plan.
                    state.write_text(json.dumps({
                        "schema": "v5.uplink.state.v1", "state": mode, "why": "manual",
                        "reason": "restart-" + mode, "tls": "verified" if mode == "ok" else "-",
                    }), encoding="utf-8")
                    if mode == "ok":
                        plan.write_text('{"schema":"v5.net.uplink.v1","addresses":[],"routes":[]}',
                                        encoding="utf-8")
            return b"OK\n"

        super_srv = LineSocket(root / "super.sock", super_handler)
        netd_srv = LineSocket(root / "netd.sock", netd_handler)
        super_srv.start()
        netd_srv.start()
        super_srv.ready.wait(5)
        netd_srv.ready.wait(5)

        def args(sock: str, port: int, window_ms: int) -> list:
            return base.base_args(webd, root, root / "gui.passwd", sock, port, tls="off") + [
                "--uplink-doc", str(doc), "--uplink-secrets", str(secrets),
                "--uplink-run-dir", str(run), "--uplink-tool", uplink, "--s36wan", str(s36),
                "--super-socket", str(root / "super.sock"), "--netd-socket", str(root / "netd.sock"),
                "--trial-window-ms", str(window_ms), "--uplink-wait-ms", str(WAIT_MS),
                "--control-audit", str(audit), "--serve-touch", str(root / "webd.serve"),
            ]

        pw = "socket-test-secret"
        base.write_cred(root / "gui.passwd", pw)

        def until(cond, timeout=6.0):
            end = time.time() + timeout
            while time.time() < end:
                try:
                    if cond():
                        return True
                except (OSError, ValueError):
                    pass                # a file between two renames is no answer yet
                time.sleep(0.02)
            try:
                return bool(cond())
            except (OSError, ValueError):
                return False

        def rows():
            if not audit.exists():
                return []
            out = []
            for line in audit.read_text(encoding="utf-8").splitlines():
                f = line.split("\t")
                if len(f) == 5 and f[1] == "uplink":
                    out.append((f[2], f[3], f[4]))
            return out

        def result_rows(word):
            return [r for r in rows() if r[1] == word]

        def count_rows(word):
            return len(result_rows(word))

        def restarts():
            return len([l for l in superlog.read_text(encoding="utf-8").splitlines()
                        if l.startswith("RESTART ")]) if superlog.exists() else 0

        def s36_calls():
            return len(s36log.read_text(encoding="utf-8").splitlines()) if s36log.exists() else 0

        def read_json(path: Path):
            return json.loads(path.read_text(encoding="utf-8"))

        def realtime_part() -> None:
            """ADR-0034's contract for the jobs a trial brings (ADR-0055): an
            apply that opens a trial, the undo its closed window forks, and the
            undo an engine forks at its start are each one forked job, and the
            loop keeps serving while it runs - a session read in under 2 s, and
            the liveness file touched - though the address path takes longer
            than the 15 s web.serve's health check allows."""
            nonlocal proc
            seconds = SLOW_S
            serve, slow = root / "webd.serve", root / "s36.slow"
            control = "/api/v1/control/uplink"

            def what_the_daemon_is_doing() -> str:
                """The daemon and its children, as the kernel sees them: what a
                blocked loop looks like is the point of this section."""
                out = []
                for pid in [str(proc.pid)] + subprocess.run(
                        ["pgrep", "-P", str(proc.pid)], capture_output=True, text=True).stdout.split():
                    try:
                        wchan = Path("/proc", pid, "wchan").read_text(encoding="utf-8").strip()
                        cmd = Path("/proc", pid, "cmdline").read_bytes().replace(b"\0", b" ").decode()
                        try:
                            syscall = Path("/proc", pid, "syscall").read_text(encoding="utf-8").strip()
                        except OSError:
                            syscall = "-"
                        out.append("pid %s: %s [%s; syscall %s]" % (pid, cmd[:90], wchan, syscall[:60]))
                    except OSError:
                        pass
                return "; ".join(out)

            def served(name: str, cl=None) -> None:
                t = time.monotonic()
                try:
                    st, _, _ = (cl or c).request("GET", "/api/v1/session")
                except Exception as exc:  # a read that never came back
                    check(False, name, "%s; the daemon: %s" % (exc, what_the_daemon_is_doing()))
                    return
                took = time.monotonic() - t
                check(st == 200 and took < 2.0, name, "%s in %.2f s" % (st, took))

            def not_stale(name: str) -> None:
                age = time.time() - serve.stat().st_mtime
                check(age < 12.0, name, "the liveness file is %.1f s old" % age)

            def touched(name: str, m0: float) -> None:
                m1 = serve.stat().st_mtime
                check(m1 - m0 >= seconds - 7.0, name,
                      "%.1f s of touches, from %.3f to %.3f" % (m1 - m0, m0, m1))

            slow.write_text(str(seconds), encoding="utf-8")

            # 1. an apply that opens a trial, with the address path slow.
            n_started = count_rows("started")
            m0 = serve.stat().st_mtime
            held = {}

            def apply_slow():
                try:
                    held["res"] = c.request("POST", control, {
                        "schema": "v5.control.v1", "version": 1,
                        "data": {"links": {"wan": wan(address=OTHER, login=PLAIN)}}}, timeout=seconds + 30)
                except Exception as exc:  # reported below as a missing answer
                    held["err"] = str(exc)

            t0 = time.monotonic()
            th = threading.Thread(target=apply_slow)
            th.start()
            check(until(lambda: count_rows("started") > n_started, timeout=5),
                  "the trial's apply is a forked job")
            time.sleep(max(0.0, t0 + seconds / 2 - time.monotonic()))
            served("a session read is served in under 2 s while a trial is applied")
            not_stale("and the loop is touching the liveness file")
            th.join(timeout=seconds + 30)
            res = held.get("res")
            check(res is not None and res[0] == 200 and res[1].get("tentative") is True,
                  "the slow apply answers tentative", str(res or held.get("err")))
            check(time.monotonic() - t0 >= seconds, "and it really waited for the address path")
            touched("the loop touched the liveness file throughout the apply", m0)

            # 2. the undo the closed window forks, with the address path slow.
            n_unconf, n_started = count_rows("unconfirmed"), count_rows("started")
            check(until(lambda: count_rows("started") > n_started, timeout=8),
                  "the closed window forks the undo while the engine serves")
            m0, t0 = serve.stat().st_mtime, time.monotonic()
            time.sleep(max(0.0, seconds / 2))
            served("a session read is served in under 2 s while the undo runs")
            not_stale("and the loop is still touching the liveness file")
            check(until(lambda: not pending.exists() and count_rows("unconfirmed") > n_unconf,
                        timeout=seconds + 20), "the undo lands: the record goes and the row is written")
            check(time.monotonic() - t0 >= seconds * 0.8, "and it really waited for the address path")
            check(read_json(doc)["links"]["wan"]["address"]["address"] == "198.51.100.10",
                  "with the previous document in force")
            touched("the loop touched the liveness file throughout the undo", m0)

            # 3. an engine that starts on a record, with the address path slow.
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
            # What a cut inside a trial leaves: the previous document as .prev,
            # the trial's in force, and the record - and no window anywhere.
            shutil.copyfile(doc, prev)
            doc.write_text(json.dumps({"schema": "v5.uplink.doc.v1",
                                       "links": {"wan": wan(address=OTHER, login=PLAIN)}}),
                           encoding="utf-8")
            pending.write_text(json.dumps({"schema": "v5.control.pending.v1", "domain": "uplink",
                                           "changed": ["address"], "secrets": [], "secrets_added": []}),
                               encoding="utf-8")
            sock_c, port_c = str(root / "webd-c.sock"), base.pick_port()
            n_unconf, n_started = count_rows("unconfirmed"), count_rows("started")
            proc = subprocess.Popen(args(sock_c, port_c, START_WINDOW_MS), stdout=subprocess.DEVNULL,
                                    stderr=subprocess.PIPE, text=True)
            base.wait_for_port(port_c, proc)
            m0, t0 = serve.stat().st_mtime, time.monotonic()
            check(until(lambda: count_rows("started") > n_started, timeout=5),
                  "the engine forks the undo at its start")
            fresh = base.Client(port_c, tls=False)
            t = time.monotonic()
            st, data, hdrs = fresh.request("POST", "/api/v1/session", {"password": pw})
            took = time.monotonic() - t
            check(st == 200 and took < 2.0,
                  "a session opens in under 2 s while the start's undo runs", "%s in %.2f s" % (st, took))
            fresh.cookie = hdrs.get("set-cookie", "v5s=").split("v5s=")[1].split(";")[0]
            fresh.csrf = (data or {}).get("csrf")
            time.sleep(max(0.0, t0 + seconds / 2 - time.monotonic()))
            t = time.monotonic()
            st, v, _ = fresh.request("GET", control)
            took = time.monotonic() - t
            check(st == 200 and took < 2.0,
                  "and the domain's view is served in under 2 s", "%s in %.2f s" % (st, took))
            # A record with no window is an undo in flight: the view says so by
            # what is left to confirm, which is nothing.
            check(isinstance(v, dict) and v.get("trial", {}).get("confirm_by_s") == 0,
                  "and the view says the record has nothing left to confirm", str(v)[:300])
            not_stale("and the loop is touching the liveness file")
            check(until(lambda: not pending.exists() and count_rows("unconfirmed") > n_unconf,
                        timeout=seconds + 20), "the start's undo lands: the record goes and the row is written")
            check(read_json(doc)["links"]["wan"]["address"]["address"] == "198.51.100.10",
                  "with the previous document in force")
            touched("the loop touched the liveness file throughout the start's undo", m0)
            slow.unlink()

        sock_a = str(root / "webd.sock")
        port_a = base.pick_port()
        proc = subprocess.Popen(args(sock_a, port_a, WINDOW_MS), stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE, text=True)
        try:
            base.wait_for_port(port_a, proc)
            c = base.Client(port_a, tls=False)
            st, data, hdrs = c.request("POST", "/api/v1/session", {"password": pw})
            check(st == 200, "the session opens", str(data))
            c.cookie = hdrs.get("set-cookie", "v5s=").split("v5s=")[1].split(";")[0]
            c.csrf = (data or {}).get("csrf")

            def post(links, cl=None):
                cl = cl or c
                return cl.request("POST", "/api/v1/control/uplink",
                                  {"schema": "v5.control.v1", "version": 1, "data": {"links": links}})

            def confirm(keep, cl=None):
                return (cl or c).request("POST", "/api/v1/control/uplink/confirm", {"keep": keep})

            def view(cl=None):
                return (cl or c).request("GET", "/api/v1/control/uplink")

            def wan(**parts):
                return dict(DEFAULT_WAN, **parts)

            # --- the view before any document ---------------------------------
            st, v, _ = view()
            check(st == 200 and v.get("present") is False, "no document yet: present is false", str(v)[:200])
            check(v["data"]["links"]["wan"] == DEFAULT_WAN, "and the view shows the image default", str(v.get("data")))
            check(v["defaults"]["links"]["wan"] == DEFAULT_WAN, "with it as the defaults", str(v.get("defaults")))
            pk = {p["id"]: p for p in v["plugins"]["plugins"]}
            check(pk["good"]["ok"] is True and pk["good"]["fields"] == GOOD["fields"],
                  "the owner's listing names the package and its fields", str(v.get("plugins")))
            check("net-plan" not in pk, "and the old path's program is not a package", str(list(pk)))
            check("trial" not in v, "and no trial is open")
            check(not doc.exists(), "a view writes nothing: the baseline waits for the first apply")

            # --- the baseline, and a login change that is no trial -------------
            st, r, _ = post({"wan": wan(address={"mode": "dhcp"}, login=PLAIN)})
            check(st == 200 and r.get("applied") is True and not r.get("tentative"),
                  "a login change is applied, and is no trial", str(r))
            check(r.get("changed") == ["login"] and r.get("verify", {}).get("state") == "ok",
                  "changed names the login half, and the runner's word is fresh", str(r))
            check(doc.is_file() and oct(stat.S_IMODE(doc.stat().st_mode)) == "0o600", "the document is in place, 0600")
            d = read_json(doc)
            check(d["schema"] == "v5.uplink.doc.v1" and d["links"]["wan"]["address"] == {"mode": "dhcp", "metric": 100},
                  "a document that omitted its defaults is stored as its owner writes it", str(d))
            check(d["links"]["wan"]["login"]["mode"] == "plugin" and
                  d["links"]["wan"]["login"]["plugin"] == "plain" and
                  d["links"]["wan"]["login"]["interval_s"] == 300,
                  "with the package the page chose", str(d))
            check(not prev.exists() and not pending.exists(), "no trial: no previous document is kept, no record")
            uplog = (root / "logs" / "uplink.log").read_text(encoding="utf-8")
            check("why=adopted" in uplog, "the baseline was adopted from the older files, in one row of its own", uplog[-200:])
            env = (etc / "uplink.env").read_text(encoding="utf-8")
            check("UPLINK_PLUGIN=plain" in env and "UPLINK_INTERVAL=300" in env,
                  "the login file is rendered from the package the page chose", env)
            check("WAN_MODE=dhcp" in (etc / "wan.env").read_text(encoding="utf-8"),
                  "and so is the address file")
            check(s36_calls() == 0, "the address path does not run for a login change", str(s36_calls()))
            check(restarts() == 1 and superlog.read_text(encoding="utf-8").strip() == "RESTART v5uplink",
                  "the runner is restarted, once, by name", superlog.read_text(encoding="utf-8"))
            _, v, _ = view()
            live = dict(v.get("live") or {})
            check(isinstance(live.pop("state_age_ms", None), int) and
                  live == {"state": "ok", "reason": "restart-ok", "plan": True, "tls": "verified"},
                  "the view's live member is the runner's own word: the state, its reason, the plan, the certificate",
                  str(v.get("live")))
            check(rows()[-1] == ("\"login\"", "ok", "0"), "the ledger's row says ok for the login half", str(rows()))

            # --- the same document again ---------------------------------------
            st, r, _ = post({"wan": wan(address={"mode": "dhcp"}, login=PLAIN)})
            check(st == 200 and r.get("applied") is False and r.get("unchanged") is True,
                  "the same document again changes nothing", str(r))
            check(restarts() == 1 and s36_calls() == 0, "and restarts nothing")

            # --- the owner's refusal is the engine's 400 -----------------------
            before = doc.read_text(encoding="utf-8")
            st, r, _ = post({"wan": wan(address={"mode": "dhcp"},
                                        login=dict(PLUGIN, settings={"username": "alice", "nope": 1}))})
            check(st == 400 and r["error"]["code"] == "invalid" and 'settings has "nope"' in r["error"]["message"],
                  "a settings key the manifest does not declare is the owner's refusal", str(r))
            st, r, _ = post({"wan": wan(address={"mode": "nonsense"})})
            check(st == 400 and "address.mode" in r["error"]["message"],
                  "and so is a document against its own rules", str(r))
            check(doc.read_text(encoding="utf-8") == before, "a refusal leaves the document alone")

            # --- a password: a file, never a word of the document --------------
            st, r, _ = post({"wan": wan(address={"mode": "dhcp"},
                                        login=dict(PLUGIN, settings={"username": "alice", "password": "first-secret"}))})
            check(st == 200 and r.get("applied") is True and r.get("changed") == ["login"],
                  "a plugin login with a password is applied", str(r))
            check("first-secret" not in doc.read_text(encoding="utf-8") and
                  read_json(doc)["links"]["wan"]["login"]["settings"] == {"username": "alice"},
                  "and the password is in no word of the document", doc.read_text(encoding="utf-8"))
            check(pw_file.read_text(encoding="utf-8") == "first-secret" and
                  oct(stat.S_IMODE(pw_file.stat().st_mode)) == "0o600",
                  "it is in its file under the secrets root, 0600")
            check(not pw_prev.exists(), "a file made new has no previous copy")
            st, v, _ = view()
            check(v["secrets"]["good"]["password"] is True and "first-secret" not in json.dumps(v),
                  "and the view says only that it is set", str(v.get("secrets")))

            # --- a password is the login half's: the runner reads it at once ----
            # The document's bytes are the same - a password is never a word of
            # it - and still the half moved: without a restart the runner kept
            # its cadence, and a password saved in the page was first read at
            # the next run, up to a cadence later (alpha.43.dev.9, 2026-12-05).
            n_rest = restarts()
            st, r, _ = post({"wan": wan(address={"mode": "dhcp"},
                                        login=dict(PLUGIN, settings={"username": "alice", "password": "first-secret"}))})
            check(st == 200 and r.get("applied") is True and not r.get("tentative") and
                  r.get("changed") == ["login"],
                  "the same document with a password is a change of the login half, and no trial", str(r))
            check(restarts() == n_rest + 1 and s36_calls() == 0,
                  "the runner is restarted, so the login runs at once with what was sent",
                  superlog.read_text(encoding="utf-8"))
            check(rows()[-1] == ("\"login\"", "ok", "0"), "and the ledger's row says so", str(rows()))
            saved = pw_file.read_text(encoding="utf-8")
            pw_file.unlink()
            st, r, _ = post({"wan": wan(address={"mode": "dhcp"}, login=dict(PLUGIN, settings={"username": "bob"}))})
            check(st == 400 and 'is required and is not set' in r["error"]["message"],
                  "a required password neither sent nor on the disk is refused by the owner", str(r))
            pw_file.write_text(saved, encoding="utf-8")

            # --- an address change is a trial ----------------------------------
            st, r, _ = post({"wan": wan(address=STATIC, login=PLUGIN)})
            check(st == 200 and r.get("applied") is True and r.get("tentative") is True and
                  1 <= r.get("confirm_by_s", 0) <= 60,
                  "an address change answers tentative, with a window", str(r))
            check(r.get("changed") == ["address"] and r.get("verify", {}).get("mode") == "static" and
                  r.get("verify", {}).get("addresses") == ["198.51.100.10/24"],
                  "changed names the address half; v5netd's word is the verify", str(r))
            check(pending.is_file() and read_json(pending).get("changed") == ["address"] and
                  read_json(pending).get("secrets") == [] and read_json(pending).get("secrets_added") == [],
                  "the pending record says what is on trial", pending.read_text(encoding="utf-8") if pending.exists() else "")
            check(prev.is_file() and read_json(prev)["links"]["wan"]["address"]["mode"] == "dhcp",
                  "and the previous document is kept beside it")
            check(s36_calls() == 1 and "--no-boot-undo" in s36log.read_text(encoding="utf-8"),
                  "the address path ran once, told not to undo a trial", s36log.read_text(encoding="utf-8"))
            on_device = read_json(netd_json).get("addresses") == [
                {"interface": "eth1", "address": "198.51.100.10", "prefix": 24, "family": "ipv4", "permanent": True}]
            check(restarts() == 3 and on_device,
                  "the address is on the device; a login that did not change is not restarted",
                  netd_json.read_text(encoding="utf-8"))
            st, v, _ = view()
            t = v.get("trial")
            check(t is not None and t.get("changed") == ["address"] and 1 <= t.get("confirm_by_s", 0) <= 60,
                  "the view carries the trial and what is left of the window", str(t))
            check(t is not None and t.get("on_trial") == dict(STATIC, metric=100) and
                  t.get("previous") == {"mode": "dhcp", "metric": 100},
                  "with the address on trial and the one it returns to", str(t))
            st, r, _ = post({"wan": wan(address=OTHER, login=PLUGIN)})
            check(st == 409 and r["error"]["code"] == "pending", "a POST during the trial is 409 pending", str(r))
            st, r, _ = c.request("DELETE", "/api/v1/control/uplink")
            check(st == 409 and r["error"]["code"] == "pending", "and so is a DELETE", str(r))
            check(rows()[-1] == ("\"address\"", "tentative", "0"), "the ledger's row says tentative", str(rows()))
            st, r, _ = confirm(True)
            check(st == 200 and r.get("kept") is True, "the confirm keeps the trial", str(r))
            check(until(lambda: not (etc / "uplink.json.pending.confirmed").exists() and not prev.exists()),
                  "the record is renamed, recorded and gone, and the previous document goes")
            check(read_json(doc)["links"]["wan"]["address"]["address"] == "198.51.100.10",
                  "and the trial's document is the one in force")
            check("trial" not in view()[1], "no trial is open any more")
            check(rows()[-1] == ("\"address\"", "confirmed", "0") and count_rows("confirmed") == 1,
                  "the ledger's row says confirmed, once", str(rows()))

            # --- the window closes: the trial is undone ------------------------
            n_unconf, n_s36, n_rest = count_rows("unconfirmed"), s36_calls(), restarts()
            st, r, _ = post({"wan": wan(address=OTHER,
                                        login=dict(PLUGIN, settings={"username": "alice", "password": "second-secret"}))})
            check(st == 200 and r.get("tentative") is True, "another address, and a password, open a trial", str(r))
            check(r.get("changed") == ["address", "login"],
                  "and names both halves: the address, and the login half the password moved", str(r))
            check(pw_file.read_text(encoding="utf-8") == "second-secret" and
                  pw_prev.read_text(encoding="utf-8") == "first-secret",
                  "the password's previous value is kept beside its file")
            rec = read_json(pending)
            check(rec.get("secrets") == ["uplink/wan/good/password"] and rec.get("secrets_added") == [],
                  "and the record names the secret the trial wrote", str(rec))
            check(until(lambda: not pending.exists() and count_rows("unconfirmed") > n_unconf),
                  "the closed window forks the undo, and the record goes")
            check(read_json(doc)["links"]["wan"]["address"]["address"] == "198.51.100.10" and not prev.exists(),
                  "the previous document is back, and its copy gone")
            check(pw_file.read_text(encoding="utf-8") == "first-secret" and not pw_prev.exists(),
                  "a password changed on trial is back, and its copy gone")
            check(s36_calls() == n_s36 + 2 and on_device,
                  "the previous address was applied again by the address path",
                  netd_json.read_text(encoding="utf-8"))
            check("WAN_ADDR=198.51.100.10/24" in (etc / "wan.env").read_text(encoding="utf-8"),
                  "and the files are rendered from the previous document")
            check(restarts() == n_rest + 2,
                  "the trial's apply and its undo each restart the runner, so each password is read at once",
                  superlog.read_text(encoding="utf-8"))
            check(rows()[-1] == ("\"address\",\"login\"", "unconfirmed", "1") and "trial" not in view()[1],
                  "the ledger's row says unconfirmed, for both halves, and no trial is open", str(rows()))

            # --- keep: false undoes at once -------------------------------------
            n_unconf, n_s36 = count_rows("unconfirmed"), s36_calls()
            st, r, _ = post({"wan": wan(address=OTHER, login=PLUGIN)})
            check(st == 200 and r.get("tentative") is True, "a trial again", str(r))
            st, r, _ = confirm(False)
            check(st == 202 and r.get("undoing") is True, "keep false answers at once: undoing", str(r))
            check(until(lambda: not pending.exists() and count_rows("unconfirmed") > n_unconf and
                        read_json(doc)["links"]["wan"]["address"]["address"] == "198.51.100.10"),
                  "and the undo job restores the previous document")
            check(s36_calls() == n_s36 + 2, "running the address path again", s36log.read_text(encoding="utf-8"))
            st, r, _ = confirm(True)
            check(st == 409 and r["error"]["code"] == "no_trial", "a confirm with no trial open is 409", str(r))
            st, r, _ = c.request("POST", "/api/v1/control/uplink/confirm", {"keep": "yes"})
            check(st == 400, "and a body that is not keep true or false is 400", str(r))

            # --- the socket's CONFIRM line --------------------------------------
            st, r, _ = post({"wan": wan(address=OTHER, login=PLUGIN)})
            check(st == 200 and r.get("tentative") is True, "a trial for the socket", str(r))

            n_conf = count_rows("confirmed")
            # The control socket answers one line per connection.
            def ctl_line(text: str) -> bytes:
                cs = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                cs.settimeout(5)
                cs.connect(sock_a)
                cs.sendall(text.encode("utf-8") + b"\n")
                out = cs.recv(256)
                cs.close()
                return out

            check(ctl_line("CONFIRM uplink") == b"OK\n", "CONFIRM on the control socket keeps it: OK")
            check(ctl_line("CONFIRM uplink").startswith(b"ERR no trial"),
                  "and again, with no trial: ERR")
            check(ctl_line("CONFIRM wifi").startswith(b"ERR domain"),
                  "a domain that has no trials is ERR domain")
            check(until(lambda: not (etc / "uplink.json.pending.confirmed").exists() and not prev.exists()
                        and count_rows("confirmed") > n_conf),
                  "the record is renamed by the line, recorded by a job, and the previous document goes",
                  (sorted(p.name for p in etc.iterdir()), rows()))

            # --- DELETE: a trial when it moves the address ----------------------
            n_conf, n_s36 = count_rows("confirmed"), s36_calls()
            super_mode.write_text("absent", encoding="utf-8")
            st, r, _ = c.request("DELETE", "/api/v1/control/uplink")
            check(st == 200 and r.get("tentative") is True and r.get("changed") == ["address", "login"],
                  "DELETE from a static address is a trial", str(r))
            check(prev.is_file() and read_json(prev)["links"]["wan"]["address"]["address"] == "203.0.113.28",
                  "with the operator's document as the previous one")
            check(s36_calls() == n_s36 + 1 and state.read_text(encoding="utf-8").find("absent") >= 0 and
                  not plan.exists(), "the address path ran, and the runner's word is absent", str(plan))
            st, r, _ = confirm(True)
            check(st == 200 and r.get("kept") is True, "kept", str(r))
            check(until(lambda: read_json(doc)["links"]["wan"] == DEFAULT_WAN and not prev.exists()),
                  "the image default is the document in force", str(rows()[-4:]))
            super_mode.write_text("ok", encoding="utf-8")
            n_unconf = count_rows("unconfirmed")
            st, r, _ = c.request("DELETE", "/api/v1/control/uplink")
            check(st == 200 and r.get("unchanged") is True and "tentative" not in r,
                  "DELETE of the default is no trial and no apply", str(r))
            check(count_rows("unconfirmed") == n_unconf and "trial" not in view()[1], "nothing opened")

            # --- a verify that disagrees restores -------------------------------
            (root / "s36.keep").write_text("1", encoding="utf-8")
            st, r, _ = post({"wan": wan(address=STATIC)})
            check(st == 502 and r.get("reverted") is True and "is not on" in r.get("reason", ""),
                  "an address v5netd does not report reverts, with the reason", str(r))
            check(read_json(doc)["links"]["wan"] == DEFAULT_WAN and not pending.exists() and not prev.exists(),
                  "the previous document is back, and no record is left")
            check(rows()[-1][1:] == ("reverted", "1"), "the ledger's row says reverted", str(rows()))
            (root / "s36.keep").unlink()
            (root / "s36.fail").write_text("1", encoding="utf-8")
            st, r, _ = post({"wan": wan(address=OTHER)})
            check(st == 502 and r.get("applied") is not True and "address path" in r.get("reason", ""),
                  "an address path that does not finish is not applied, with the reason", str(r))
            check(read_json(doc)["links"]["wan"] == DEFAULT_WAN and not pending.exists(),
                  "the previous document is back, and no trial opened")
            check(rows()[-1][1:] == ("error", "0"),
                  "while the path fails for the previous document too, the row is error with nothing reverted",
                  str(rows()[-1]))
            (root / "s36.fail").unlink()

            # DHCP with no lease: applied, and the answer says so.
            st, r, _ = post({"wan": wan(address={"mode": "dhcp"})})
            check(st == 200 and r.get("tentative") is True and r.get("verify", {}).get("lease") is False,
                  "DHCP with no lease is applied as a trial, and the answer says lease false", str(r))
            confirm(True)
            check(until(lambda: not (etc / "uplink.json.pending.confirmed").exists() and not prev.exists()),
                  "kept")
            (root / "s36.keep").write_text("1", encoding="utf-8")
            # The address is already on the device, as a lease or an earlier
            # apply left it: the address path is not asked to move it.
            netd_json.write_text(json.dumps({"schema": "v5.net.state.v1", "links": [], "addresses": [
                {"interface": "eth1", "address": "198.51.100.10", "prefix": 24, "family": "ipv4"}],
                "routes": []}), encoding="utf-8")
            st, r, _ = post({"wan": wan(address=STATIC, login=PLUGIN)})
            check(st == 200 and r.get("tentative") is True, "a static address, on trial", str(r))
            confirm(True)
            check(until(lambda: not (etc / "uplink.json.pending.confirmed").exists() and not prev.exists()),
                  "kept")
            st, r, _ = post({"wan": wan(address={"mode": "dhcp"}, login=PLUGIN)})
            check(st == 502 and "still on" in r.get("reason", ""),
                  "DHCP while the old static address is still on the device reverts", str(r))
            (root / "s36.keep").unlink()

            # The runner's word: none, or the wrong one.
            super_mode.write_text("silent", encoding="utf-8")
            st, r, _ = post({"wan": wan(address=STATIC, login=PLAIN)})
            check(st == 502 and "no state" in r.get("reason", ""),
                  "a restart the runner answers with nothing reverts", str(r))

            # A failed apply that changed a secret restores the previous secret BEFORE restarting v5uplink.
            super_mode.write_text("ok", encoding="utf-8")
            st, r, _ = post({"wan": wan(address=STATIC,
                                        login=dict(PLUGIN, settings={"username": "alice", "password": "old-secret-before"}))})
            check(st == 200 and not r.get("tentative"), "saved initial plugin secret", str(r))
            super_pw_seen.clear()
            super_mode.write_text("silent", encoding="utf-8")
            st, r, _ = post({"wan": wan(address=STATIC,
                                        login=dict(PLUGIN, settings={"username": "alice", "password": "new-secret-failed"}))})
            check(st == 502, "silent runner during login change reverts", str(r))
            check(len(super_pw_seen) == 2 and super_pw_seen[0] == "new-secret-failed" and
                  super_pw_seen[1] == "old-secret-before",
                  "revert restores the secret before restarting v5uplink", str(super_pw_seen))

            # enable: false with a saved static address verifies as unaddressed, not 502.
            super_mode.write_text("absent", encoding="utf-8")
            st, r, _ = post({"wan": {"enable": False, "address": STATIC, "login": {"mode": "none"}}})
            check(st == 200 and r.get("tentative") is True and r.get("verify", {}).get("mode") == "none",
                  "enable:false with static address verifies unaddressed", str(r))
            confirm(True)
            check(until(lambda: not (etc / "uplink.json.pending.confirmed").exists() and not prev.exists()),
                  "kept enable:false")
            # Restore STATIC + PLUGIN before the subsequent test.
            super_mode.write_text("ok", encoding="utf-8")
            st, r, _ = post({"wan": wan(address=STATIC, login=PLUGIN)})
            check(st == 200 and r.get("tentative") is True, "restored static+plugin doc", str(r))
            confirm(True)
            check(until(lambda: not (etc / "uplink.json.pending.confirmed").exists() and not prev.exists()),
                  "kept static+plugin doc")
            super_mode.write_text("ok", encoding="utf-8")
            st, r, _ = post({"wan": wan(address=STATIC, login={"mode": "none"})})
            check(st == 502 and "no login" in r.get("reason", ""),
                  "and a link with no login whose runner reports a login reverts", str(r))
            st, v, _ = view()
            check("trial" not in v and not pending.exists(), "a revert leaves no trial behind")

            # --- an undo with no previous document deletes nothing ---------------
            n_unconf, before_doc = count_rows("unconfirmed"), doc.read_text(encoding="utf-8")
            pending.write_text(json.dumps({"schema": "v5.control.pending.v1", "domain": "uplink",
                                           "changed": ["address"], "secrets": [], "secrets_added": []}),
                               encoding="utf-8")
            check(until(lambda: not pending.exists() and count_rows("unconfirmed") > n_unconf),
                  "a record nobody holds a window for is undone by a job")
            check(doc.read_text(encoding="utf-8") == before_doc and not prev.exists(),
                  "with no previous document beside it nothing is deleted, and what is in place is applied again")
            check(rows()[-1] == ('"address"', "unconfirmed", "0"),
                  "and the row says so: unconfirmed, with nothing reverted", str(rows()[-1]))

            if SLOW_S > 0:
                realtime_part()
        finally:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
            derr = proc.stderr.read()
            if FAILS:
                print("the daemon said: " + derr[-3000:])

        # --- a record at an engine's start --------------------------------------
        # A daemon with a real window opens a trial and stops inside it.
        sock_b = str(root / "webd-b.sock")
        port_b = base.pick_port()
        proc = subprocess.Popen(args(sock_b, port_b, START_WINDOW_MS), stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE, text=True)
        try:
            base.wait_for_port(port_b, proc)
            cb = base.Client(port_b, tls=False)
            st, data, hdrs = cb.request("POST", "/api/v1/session", {"password": pw})
            cb.cookie = hdrs.get("set-cookie", "v5s=").split("v5s=")[1].split(";")[0]
            cb.csrf = (data or {}).get("csrf")
            super_mode.write_text("absent", encoding="utf-8")
            st, r, _ = post({"wan": wan(address=OTHER)}, cl=cb)
            check(st == 200 and r.get("tentative") is True and r.get("changed") == ["address", "login"],
                  "a trial opens under a real window", str(r))
        finally:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        check(pending.is_file() and prev.is_file(), "and the daemon stopped inside it: the record stays")
        n_unconf, n_s36 = count_rows("unconfirmed"), s36_calls()
        super_mode.write_text("ok", encoding="utf-8")
        proc = subprocess.Popen(args(sock_b, port_b, WINDOW_MS), stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE, text=True)
        try:
            base.wait_for_port(port_b, proc)
            check(until(lambda: not pending.exists() and not prev.exists() and
                        read_json(doc)["links"]["wan"]["address"]["address"] == "198.51.100.10" and
                        read_json(doc)["links"]["wan"]["login"].get("plugin") == "good" and
                        count_rows("unconfirmed") > n_unconf, timeout=10),
                  "an engine that starts on a pending record undoes it, and records unconfirmed",
                  (read_json(doc) if doc.exists() else None, sorted(p.name for p in etc.iterdir()),
                   rows()[-3:]))
            check(s36_calls() == n_s36 + 1 and
                  rows()[-1] == ("\"address\",\"login\"", "unconfirmed", "1"),
                  "by the address path and the restart, with the record's own list in the row", str(rows()[-1]))
            n_unconf, n_conf = count_rows("unconfirmed"), count_rows("confirmed")
            # What the boot verb leaves: the file work done, the record renamed.
            pending.write_text(json.dumps({"schema": "v5.control.pending.v1", "domain": "uplink",
                                           "changed": ["address"], "secrets": [], "secrets_added": [],
                                           "no_previous": True}), encoding="utf-8")
            pending.rename(str(pending) + ".undone")
            (etc / "uplink.json.pending.confirmed").write_text(
                json.dumps({"schema": "v5.control.pending.v1", "domain": "uplink", "changed": ["login"],
                            "secrets": ["uplink/wan/good/password"], "secrets_added": []}), encoding="utf-8")
            good_dir.mkdir(parents=True, exist_ok=True)
            pw_prev.write_text("stale", encoding="utf-8")
            check(until(lambda: count_rows("unconfirmed") == n_unconf + 1 and count_rows("confirmed") == n_conf + 1,
                        timeout=10), "an undone and a confirmed record are each recorded once, by a job", str(rows()[-4:]))
            check(rows()[-2] == ("\"address\"", "unconfirmed", "0") and rows()[-1] == ("\"login\"", "confirmed", "0"),
                  "the undone one as unconfirmed with nothing reverted, the kept one as confirmed", str(rows()[-2:]))
            check(not pw_prev.exists() and not (etc / "uplink.json.pending.confirmed").exists() and
                  not (etc / "uplink.json.pending.undone").exists(),
                  "the records go, and with the confirmed one every previous copy")
            time.sleep(0.5)
            check(count_rows("unconfirmed") == n_unconf + 1 and count_rows("confirmed") == n_conf + 1,
                  "and neither is recorded twice")
        finally:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        super_srv.stop()
        netd_srv.stop()
        print("test_webd_uplink: %d checks, %d failures" % (CHECKS, len(FAILS)))
        return 0 if not FAILS else 1
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
