#!/usr/bin/env python3
"""boot_audit.py - judge one boot, at a bar the caller names.

The drill used to own this judgement: five checks and a 600 s window, because
the plane's last rows owe their dwell and a short window failed healthy boxes.
That window is right for an acceptance run and wrong for an iteration - on an
image-level change the question is "did my image land and come up", not "is
every row of a 33-row plane green". So the five checks live here once, and the
caller says how much of them it needs:

| bar | passes when | waits | default deadline |
|---|---|---|---|
| `identity` | the four checks that say the flash landed | nothing: one health read for the record | 20 s |
| `down` | identity, and no row is `down` | `--settle-s` after the plane's first answer; a row that is `unknown` or `degraded` is named, not failed | 120 s |
| `health` | identity, and every row that is not exempted is `ok` | the plane's verdict; a row that stays `down` for `--hold-s` fails at once instead of at the deadline | 600 s |

The `health` bar judges the **rows**, not `overall`, and that is what makes
`--skip-rows` mean anything: `overall` is the plane's own summary and an exempted
row keeps dragging it down, so a bar written against `overall` could never pass on
a venue that cannot satisfy a row tonight. With no exemptions the two agree -
`overall` is derived from the rows - and the plane's own word is still printed in
the report so nobody has to infer it.

The third row is the "judge failed sooner" rule: a row that is down at t+40 s
and still down at t+70 s is not converging, and waiting out the rest of a
600 s window costs ten minutes to learn what the plane already said. The hold
is what keeps a flapping row (a unit that is being restarted by the verb the
operator just pressed) from failing a good boot.

The rows come from the plane's own document: "overall unknown" once hid a lost
roster slot (2026-11-18), and an unanswered SNTP reply looked like a bad flash.
Naming the rows turns a plane miss into a triage instead of a puzzle.

`--skip-rows` exists for a venue that cannot satisfy a row tonight (the wired
EAP is refused after midnight, so `uplink.login` and `uplink.wire` never turn
green): the names are printed in the report and in the verdict line, so a pass
with an exemption can never be mistaken for a clean one.

Exit codes: 0 ok; 1 identity mismatch or a held-down row; 3 the plane did not
meet the bar inside its window (a tail to re-judge, not a bad flash); 2 usage.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import subprocess
import sys
import threading
import time

try:
    import sshopts
except ImportError:  # imported as tools.devkit.boot_audit (host tests)
    from . import sshopts

ROOT = pathlib.Path(__file__).resolve().parents[2]
HOST = sshopts.HOST
KEY = sshopts.KEY

AUDIT_IDENTITY = (
    "release.version",
    "release.dirty",
    "p25.sha256",
    "p26.prefix_sha256",
    "p38.sha256",
    "p39.prefix_sha256",
)
# Checks whose miss means "this box is not right", not "this box has not finished
# telling me yet". A row the plane holds at 'down' is the first kind; the same
# row at 'unknown' is the second, which is why the health bar carries both.
AUDIT_SEVERE = ("health.down_rows", "health.held_down", "health.plane")
DEADLINES = {"identity": 20.0, "down": 120.0, "health": 600.0}

# A poll loop must not be able to spin: the cadence is a sleep, and a caller
# that stubs the sleep out (a test) would otherwise run the window as fast as
# the interpreter can print. 600 s at the default cadence is 300 polls; this is
# two orders of magnitude above that and costs nothing.
SPIN_CAP = 10000


def image_version(path):
    """The version an image carries, from its name: rootfs-5.0.0-alpha.31.dev.1.squashfs.

    Acceptance used to compare the box's /etc/v5-release with VERSION, which is
    the *released* version: every intermediate image (AGENTS.md 5 - a
    `<stage>.<N>.dev.<M>` name) therefore failed the check by construction, and a
    drill that always fails one row is a drill nobody reads. The image name is
    the truth about what was flashed; VERSION stays the fallback for a hand-named
    file.
    """
    m = re.match(r"^rootfs-(.+)\.squashfs$", pathlib.Path(path).name)
    if m:
        return m.group(1)
    return (ROOT / "VERSION").read_text(encoding="utf-8").strip()


def sh(cmd, log, timeout=None):
    print("  $ " + " ".join(str(c) for c in cmd), flush=True)
    log.write("$ " + " ".join(str(c) for c in cmd) + "\n")
    log.flush()
    # utf-8 with replacement: the box and the WSL bundle builder both answer in
    # UTF-8, and this workstation's locale is not - a decode error here used to
    # kill the reader thread and lose the child's output entirely.
    p = subprocess.run([str(c) for c in cmd], capture_output=True, timeout=timeout,
                       cwd=str(ROOT), encoding="utf-8", errors="replace")
    for stream in (p.stdout, p.stderr):
        if stream:
            log.write(stream)
    log.flush()
    if p.returncode != 0:
        tail = (p.stderr or p.stdout).strip()[-300:]
        print("  ! exit %d: %s" % (p.returncode, tail), flush=True)
    return p


def ssh(cmd, log, timeout=30.0, host=None):
    target = host or HOST
    return sh(["ssh"] + sshopts.options(8) + ["-i", str(KEY), "root@" + target, cmd], log, timeout)


def sha256_file(path):
    h = hashlib.sha256()
    with pathlib.Path(path).open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def health_snapshot(log, tries=4, host=None):
    """The plane's own verdict, from the file its writer publishes.

    The writer replaces the file in place, so a read can land on a partial JSON
    body. That is not a verdict, and treating it as one failed a drill whose box
    was healthy (measured 2026-11-18: 29/29 ok a minute later). Retry before
    answering "?".
    """
    for attempt in range(tries):
        p = ssh("cat /run/v5/health.json 2>/dev/null || echo NONE", log, 20, host=host) if host else ssh("cat /run/v5/health.json 2>/dev/null || echo NONE", log, 20)
        m = re.search(r"\{.*\}", p.stdout, re.S)
        doc = None
        if m:
            try:
                doc = json.loads(m.group(0))
            except json.JSONDecodeError:
                doc = None
        if doc is not None and doc.get("overall"):
            return str(doc["overall"]), doc
        if attempt + 1 < tries:
            time.sleep(2)
    return "?", {}


def row_problems(doc, skip=()):
    """Rows that are not ok, as 'id=value (detail)' - the plane's own words."""
    rows = (doc or {}).get("checks") or {}
    out = []
    for rid in sorted(rows):
        value = rows[rid].get("value")
        if value in ("ok", None) or rid in skip:
            continue
        out.append("%s=%s (%s)" % (rid, value, rows[rid].get("detail", "")))
    return out


def down_rows(doc, skip=()):
    rows = (doc or {}).get("checks") or {}
    return sorted(rid for rid in rows
                  if rid not in skip and rows[rid].get("value") == "down")


def judge(checks, severe=AUDIT_SEVERE):
    """'ok', 'plane-pending', or 'failed'.

    The checks answer two different questions: the identity checks (version,
    dirty, both partition hashes) say whether the flash landed, the plane checks
    say whether the box came up healthy. A plane-only miss is a tail to
    re-judge; an identity miss, or a row the plane itself holds at `down`, is a
    real failure. Folding them into one verdict failed sessions whose flash was
    perfect and whose plane was still converging (measured 2026-11-18: 10 s
    after one boot, 266 s after the next, same images).
    """
    bad = [c for c in checks if c[1] != c[2]]
    if not bad:
        return "ok"
    if any(c[0] in severe for c in bad):
        return "failed"
    if not any(c[0] in AUDIT_IDENTITY for c in bad):
        return "plane-pending"
    return "failed"


def slot_partitions(cmdline: str) -> tuple[str, str]:
    """Return (boot_part, rootfs_part) from /proc/cmdline (default slot A)."""
    tokens = set((cmdline or "").split())
    if "bootslot=b" in tokens:
        return ("p38", "p39")
    return ("p25", "p26")


def identity_checks(rootfs, boot, log, host=None):
    checks = []
    cmd = "cat /etc/v5-release 2>/dev/null; printf '\\nV5_CMDLINE='; cat /proc/cmdline 2>/dev/null"
    p = ssh(cmd, log, 20, host=host) if host else ssh(cmd, log, 20)
    ident = {}
    cmdline = ""
    rel_text = p.stdout
    if "V5_CMDLINE=" in p.stdout:
        rel_text, _, cmdline = p.stdout.partition("V5_CMDLINE=")
    m = re.search(r"\{.*\}", rel_text, re.S)
    if m:
        try:
            ident = json.loads(m.group(0))
        except json.JSONDecodeError:
            ident = {}
    boot_part, root_part = slot_partitions(cmdline)
    checks.append(("release.version", image_version(rootfs), str(ident.get("version", "?"))))
    checks.append(("release.dirty", "False", str(ident.get("dirty", "?"))))
    # The partition hashes are the provenance claim; the local file is the truth.
    hash_cmd = ("sha256sum /dev/mmcblk0%s | cut -c1-64; "
                "head -c %d /dev/mmcblk0%s | sha256sum | cut -c1-64"
                % (boot_part, pathlib.Path(rootfs).stat().st_size, root_part))
    p = ssh(hash_cmd, log, 180, host=host) if host else ssh(hash_cmd, log, 180)
    hashes = [l.strip() for l in p.stdout.splitlines()
              if re.fullmatch(r"[0-9a-f]{64}", l.strip())]
    checks.append(("%s.sha256" % boot_part, sha256_file(boot), hashes[0] if hashes else "?"))
    checks.append(("%s.prefix_sha256" % root_part, sha256_file(rootfs), hashes[1] if len(hashes) > 1 else "?"))
    return checks


def audit(rootfs, boot, log, bar="health", deadline_s=None, settle_s=60.0,
          hold_s=30.0, skip_rows=(), poll_s=2.0, host=None):
    """The five checks at the caller's bar. Returns a dict; never exits."""
    if bar not in DEADLINES:
        raise ValueError("unknown bar: " + bar)
    skip = frozenset(skip_rows)
    started = time.time()
    deadline = started + (deadline_s if deadline_s is not None else DEADLINES[bar])
    # The identity checks are two hashes and one release read on the box; the
    # settle is a wait for the plane to publish. They do not depend on each
    # other, so the settle starts first and the hashes run beside it: the audit
    # costs the longer of the two, not their sum (measured 2026-11-20: 87 s,
    # of which 60 s was the settle and ~20 s the identity work).
    ident: dict = {}

    def _identity() -> None:
        try:
            ident["checks"] = identity_checks(rootfs, boot, log, host=host) if host else identity_checks(rootfs, boot, log)
        except BaseException as exc:   # re-raised in the caller's thread
            ident["error"] = exc

    ident_thread = threading.Thread(target=_identity, daemon=True)
    ident_thread.start()
    checks: list = []
    overall, doc = "?", {}
    problems = []
    held = []
    if bar != "identity":
        health_started = time.time()
        down_since = {}
        spins = 0
        while True:
            overall, doc = health_snapshot(log, host=host) if host else health_snapshot(log)
            now = time.time()
            problems = row_problems(doc, skip)
            downs = down_rows(doc, skip)
            for rid in downs:
                down_since.setdefault(rid, now)
            for rid in list(down_since):
                if rid not in downs:
                    del down_since[rid]
            held = sorted(r for r, t0 in down_since.items() if now - t0 >= hold_s)
            # A plane that is not publishing is not a pass: with no health.json
            # every row list is empty, so "no down rows" was true and a dead
            # plane booted green (2026-11-25, dev.8: v5health in backoff, the
            # audit said "ok, counts {}"). Wait out the settle window, then
            # fail on the missing plane itself.
            missing = doc is None or not doc.get("checks")
            if missing:
                if now - health_started >= settle_s:
                    break
            # The bar is the rows, not `overall`: see the module docstring.
            elif bar == "health":
                if not problems or held:
                    break
            else:
                if not problems or held or now - health_started >= settle_s:
                    break
            if now >= deadline or spins >= SPIN_CAP:
                break
            spins += 1
            print("  health %s %s; waiting" % (overall, doc.get("counts", {})), flush=True)
            time.sleep(poll_s)
        if doc is None or not doc.get("checks"):
            checks.append(("health.plane", "present", "absent"))
        if held:
            print("  held down for %ds: %s" % (int(hold_s), ", ".join(held)), flush=True)
        if bar == "health":
            bad = [p.split("=")[0] for p in problems]
            checks.append(("health.rows", "none", ",".join(bad) or "none"))
            # A row the plane holds at 'down' is a failure, not a convergence:
            # it is only a check when it happens, so a clean boot has no such row.
            if held:
                checks.append(("health.held_down", "none", ",".join(held)))
        else:
            checks.append(("health.down_rows", "none", ",".join(held or down_rows(doc, skip)) or "none"))
    else:
        overall, doc = health_snapshot(log, host=host) if host else health_snapshot(log)
        problems = row_problems(doc, skip)
    ident_thread.join()
    if "error" in ident:
        raise ident["error"]
    if "checks" not in ident:
        raise RuntimeError("the identity checks did not answer")
    checks = ident["checks"] + checks
    verdict = judge(checks)
    return {
        "bar": bar,
        "checks": checks,
        "verdict": verdict,
        "overall": overall,
        "counts": (doc or {}).get("counts", {}),
        "rows": problems,
        "skipped": sorted(skip),
        "elapsed_s": round(time.time() - started, 1),
    }


def report(result, log):
    print("", flush=True)
    for name, want, got in result["checks"]:
        mark = "ok  " if want == got else "MISS"
        print("  %s %-20s wanted %-32s got %s" % (mark, name, want, got), flush=True)
    for row in result["rows"]:
        print("  row  " + row, flush=True)
    if result["skipped"]:
        print("  exempted rows: " + ", ".join(result["skipped"]), flush=True)
    print("  verdict %s (%s bar, %s s, counts %s)"
          % (result["verdict"], result["bar"], result["elapsed_s"], result["counts"]),
          flush=True)
    log.write(json.dumps(result, indent=2, sort_keys=True) + "\n")
    log.flush()


V6_PROBE_CMD = (
    "printf '===RELEASE===\\n'; cat /etc/lg6151m-release 2>/dev/null || true; "
    "printf '\\n===BOOT_ID===\\n'; cat /proc/sys/kernel/random/boot_id 2>/dev/null || true; "
    "printf '\\n===CMDLINE===\\n'; cat /proc/cmdline 2>/dev/null || true; "
    "printf '\\n===UPGRADE_STATUS===\\n'; lg6151m-upgrade status 2>&1 || true; "
    "printf '\\n===UBUS_SERVICES===\\n'; ubus call service list 2>/dev/null || echo '{}'; "
    "printf '\\n===LEDS===\\n'; ls -1 /sys/class/leds 2>/dev/null | wc -l; "
    "printf '\\n===WWAN0===\\n'; ip -4 addr show wwan0 2>/dev/null || true; "
    "printf '\\n===LUCI===\\n'; (wget -qO- http://127.0.0.1/ >/dev/null 2>&1 || pidof uhttpd >/dev/null 2>&1) && echo LUCI_OK || echo LUCI_DOWN; "
    "printf '\\n===PORTS===\\n'; netstat -tulnp 2>/dev/null || true; "
    "printf '\\n===WATCHDOG===\\n'; for f in identity state timeout; do printf '%s=%s\\n' \"$f\" \"$(cat /sys/class/watchdog/watchdog0/$f 2>/dev/null || true)\"; done; ubus call system watchdog 2>/dev/null || echo '{}'; "
    "printf '\\n===HWMON===\\n'; cat /run/lg6151m/lg6151m-hwmon.state 2>/dev/null || true; "
    "printf '\\n===TIME===\\n'; lg6151m-time status 2>/dev/null || true; "
    "printf '\\n===WANPROBE===\\n'; cat /run/lg6151m/wanprobe.state 2>/dev/null || true; "
    "printf '\\n===HEALTH===\\n'; lg6151m-health json --publish 2>/dev/null || true"
)


V6_ALLOWED_PORTS = {22, 53, 67, 68, 80, 443, 546, 547}
V6_EPHEMERAL_UDP_PROGS = ("/dnsmasq", "/odhcp6c", "/udhcpc", "/ntpd")


def _check_v6_ports(ports_txt: str, wwan_txt: str) -> list[str]:
    bad: list[str] = []
    if not ports_txt.strip():
        return bad
    wwan_ip = ""
    m_ip = re.search(r"inet\s+([0-9.]+)/", wwan_txt)
    if m_ip:
        wwan_ip = m_ip.group(1)
    for line in ports_txt.splitlines():
        s = line.strip()
        if not s.startswith(("tcp", "udp")):
            continue
        cols = s.split()
        if len(cols) < 4:
            continue
        local = cols[3]
        port_s = local.rsplit(":", 1)[-1]
        if not port_s.isdigit():
            continue
        port = int(port_s)
        if s.startswith("udp") and port >= 32768 and cols[-1].endswith(V6_EPHEMERAL_UDP_PROGS):
            continue
        if port not in V6_ALLOWED_PORTS:
            bad.append(f"unexpected:{local}")
        elif port == 53 and (local.startswith("169.254.") or (wwan_ip and local.startswith(wwan_ip + ":"))):
            bad.append(f"dns_exposed:{local}")
    return sorted(set(bad))


def _v6_sections(stdout: str) -> dict[str, str]:
    sections: dict[str, str] = {}
    cur = None
    buf: list[str] = []
    for line in (stdout or "").splitlines():
        m = re.fullmatch(r"===([A-Z0-9_]+)===", line.strip())
        if m:
            if cur is not None:
                sections[cur] = "\n".join(buf).strip()
            cur = m.group(1)
            buf = []
        elif cur is not None:
            buf.append(line)
    if cur is not None:
        sections[cur] = "\n".join(buf).strip()
    return sections


def _parse_v6_release_version(text: str) -> str:
    m = re.search(r'"version"\s*:\s*"([^"]+)"', text)
    if m:
        return m.group(1).strip()
    for line in text.splitlines():
        if line.startswith("version="):
            return line.split("=", 1)[1].strip().strip('"')
    return "?"


def parse_v6_snapshot(stdout: str, expected_version: str, skip_rows=()):
    """Parse V6 probe stdout into (checks, rows, boot_id, slot)."""
    skip = frozenset(skip_rows)
    sec = _v6_sections(stdout)
    rel_ver = _parse_v6_release_version(sec.get("RELEASE", ""))
    boot_id = (sec.get("BOOT_ID", "").splitlines() or ["?"])[0].strip() or "?"
    cmdline = sec.get("CMDLINE", "")
    slot = "b" if ("bootslot=b" in cmdline or "root=/dev/mmcblk0p39" in cmdline) else "a"

    upg = sec.get("UPGRADE_STATUS", "")
    upg_ok = "ok" if (upg and "FAIL:" not in upg) else "fail"
    committed = "state=committed" in upg

    crashed: list[str] = []
    try:
        svcs = json.loads(sec.get("UBUS_SERVICES", "{}") or "{}")
    except json.JSONDecodeError:
        svcs = {}
    if isinstance(svcs, dict):
        for name, info in sorted(svcs.items()):
            if not name.startswith("lg6151m") or not isinstance(info, dict):
                continue
            if committed and name == "lg6151m_trial":
                continue
            insts = info.get("instances") or {}
            if isinstance(insts, dict) and insts:
                if not any(isinstance(v, dict) and v.get("running") is True for v in insts.values()):
                    crashed.append(name)

    try:
        led_cnt = int((sec.get("LEDS", "0").splitlines() or ["0"])[0].strip())
    except ValueError:
        led_cnt = 0

    wwan_txt = sec.get("WWAN0", "")
    wwan_up = "up" if ("inet " in wwan_txt or "state UP" in wwan_txt) else "down"
    luci_ok = "ok" if "LUCI_OK" in sec.get("LUCI", "") else "down"

    checks = [
        ("release.version", expected_version, rel_ver),
        ("upgrade.status", "ok", upg_ok),
        ("procd.lg6151m", "none", ",".join(crashed) or "none"),
        ("hw.leds", "present", "present" if led_cnt > 0 else "absent"),
    ]
    rows: list[str] = []
    if crashed:
        rows.append("procd.lg6151m=down (%s)" % ",".join(crashed))
    if led_cnt <= 0:
        rows.append("hw.leds=absent (0 leds)")
    if "modem.wwan" not in skip:
        checks.append(("modem.wwan", "up", wwan_up))
        if wwan_up != "up":
            rows.append("modem.wwan=down (no IPv4 address)")
    if "luci.http" not in skip:
        checks.append(("luci.http", "ok", luci_ok))
        if luci_ok != "ok":
            rows.append("luci.http=down (uhttpd unreachable)")
    if "port.surface" not in skip and "PORTS" in sec:
        bad_ports = _check_v6_ports(sec.get("PORTS", ""), wwan_txt)
        checks.append(("port.surface", "ok", "ok" if not bad_ports else ",".join(bad_ports)))
        if bad_ports:
            rows.append("port.surface=exposed (%s)" % ",".join(bad_ports))
    if "hw.watchdog" not in skip and "WATCHDOG" in sec:
        wdt_sec = sec.get("WATCHDOG", "")
        wdt_state = ""
        for ln in wdt_sec.splitlines():
            if ln.startswith("state="):
                wdt_state = ln.split("=", 1)[1].strip()
                break
        json_start = wdt_sec.find("{")
        wdt_ubus = {}
        if json_start >= 0:
            try:
                wdt_ubus = json.loads(wdt_sec[json_start:])
            except json.JSONDecodeError:
                wdt_ubus = {}
        ubus_status = str(wdt_ubus.get("status", "")).strip()
        if wdt_state == "active" and ubus_status == "running":
            wdt_val = "ok"
        elif not wdt_state:
            wdt_val = "absent"
        elif wdt_state != "active":
            wdt_val = "inactive(%s)" % wdt_state
        else:
            wdt_val = "stopped(%s)" % (ubus_status or "unknown")
        checks.append(("hw.watchdog", "ok", wdt_val))
        if wdt_val != "ok":
            rows.append("hw.watchdog=%s" % wdt_val)
    if "hw.thermal" not in skip and "HWMON" in sec:
        hwmon_sec = sec.get("HWMON", "")
        kv = {}
        for ln in hwmon_sec.splitlines():
            if "=" in ln:
                k, v = ln.split("=", 1)
                kv[k.strip()] = v.strip()
        temp_ok = kv.get("hw.temp_ok", "")
        try:
            zones = int(kv.get("hw.zones", "0"))
        except ValueError:
            zones = 0
        therm_ok = (temp_ok == "1" and zones >= 1)
        therm_val = "ok" if therm_ok else (
            "absent" if not kv else "temp_ok=%s,zones=%d" % (temp_ok or "?", zones)
        )
        checks.append(("hw.thermal", "ok", therm_val))
        if not therm_ok:
            rows.append("hw.thermal=%s" % therm_val)
    if "time.ntp" not in skip and "TIME" in sec and sec.get("TIME", "").strip():
        time_kv = {}
        for ln in sec.get("TIME", "").splitlines():
            if "=" in ln:
                k, v = ln.split("=", 1)
                time_kv[k.strip()] = v.strip()
        ntpd_running = time_kv.get("ntpd_running", "")
        enable_server = time_kv.get("enable_server", "")
        t_state = time_kv.get("state", "")
        if ntpd_running != "1":
            time_val = "ntpd_down"
        elif enable_server != "0":
            time_val = "server_exposed"
        elif t_state not in ("synced", "unsync"):
            time_val = "invalid_state(%s)" % (t_state or "?")
        else:
            time_val = "ok"
        checks.append(("time.ntp", "ok", time_val))
        if time_val != "ok":
            rows.append("time.ntp=%s" % time_val)
    if "net.wanprobe" not in skip and "WANPROBE" in sec and sec.get("WANPROBE", "").strip():
        wp_kv = {}
        for ln in sec.get("WANPROBE", "").splitlines():
            if "=" in ln:
                k, v = ln.split("=", 1)
                wp_kv[k.strip()] = v.strip()
        p_state = wp_kv.get("primary_state", "")
        uplink = wp_kv.get("active_uplink", "")
        if p_state not in ("down", "healthy", "demoted"):
            wp_val = "invalid_state(%s)" % (p_state or "?")
        elif uplink not in ("wan", "wwan", "none"):
            wp_val = "invalid_uplink(%s)" % (uplink or "?")
        else:
            wp_val = "ok"
        checks.append(("net.wanprobe", "ok", wp_val))
        if wp_val != "ok":
            rows.append("net.wanprobe=%s" % wp_val)
    if "service.health" not in skip and "HEALTH" in sec and sec.get("HEALTH", "").strip():
        h_raw = sec.get("HEALTH", "").strip()
        h_doc = {}
        try:
            h_doc = json.loads(h_raw)
        except json.JSONDecodeError:
            h_doc = {}
        if not isinstance(h_doc, dict) or h_doc.get("schema") != "lg6151m.health.v1":
            h_val = "invalid_json"
        else:
            overall = str(h_doc.get("overall", "")).strip()
            if overall in ("ok", "degraded"):
                h_val = "ok"
            else:
                h_val = "down(%s)" % (overall or "?")
        checks.append(("service.health", "ok", h_val))
        if h_val != "ok":
            rows.append("service.health=%s" % h_val)
    return checks, rows, boot_id, slot


def audit_v6(expected_version, log, *, rootfs=None, boot=None, bar="down",
             deadline_s=None, settle_s=45.0, poll_s=5.0, skip_rows=(), host=None):
    """Audit a V6 OpenWrt boot over SSH. Returns the standard audit result dict."""
    if bar not in DEADLINES:
        raise ValueError("unknown bar: " + bar)
    started = time.time()
    skip = frozenset(skip_rows)
    v6_severe = ("release.version", "procd.lg6151m", "upgrade.status",
                 "p25.sha256", "p26.prefix_sha256",
                 "p38.sha256", "p39.prefix_sha256")
    while True:
        p = ssh(V6_PROBE_CMD, log, 30, host=host) if host else ssh(V6_PROBE_CMD, log, 30)
        checks, rows, boot_id, slot = parse_v6_snapshot(p.stdout, expected_version, skip)
        prelim_verdict = judge(checks, severe=v6_severe)
        hard_fail = any(n in ("release.version", "upgrade.status") and w != g for n, w, g in checks)
        if bar == "identity" or prelim_verdict == "ok" or hard_fail or (time.time() - started) >= settle_s:
            break
        time.sleep(poll_s)

    if rootfs and boot:
        boot_part, root_part = ("p38", "p39") if slot == "b" else ("p25", "p26")
        hash_cmd = (
            "sha256sum /dev/mmcblk0%s | cut -c1-64; "
            "head -c %d /dev/mmcblk0%s | sha256sum | cut -c1-64"
            % (boot_part, pathlib.Path(rootfs).stat().st_size, root_part)
        )
        hp = ssh(hash_cmd, log, 180, host=host) if host else ssh(hash_cmd, log, 180)
        hashes = [ln.strip() for ln in hp.stdout.splitlines()
                  if re.fullmatch(r"[0-9a-f]{64}", ln.strip())]
        checks.append(("%s.sha256" % boot_part, sha256_file(boot), hashes[0] if hashes else "?"))
        checks.append(("%s.prefix_sha256" % root_part, sha256_file(rootfs),
                       hashes[1] if len(hashes) > 1 else "?"))

    verdict = judge(checks, severe=v6_severe)
    ok_cnt = sum(1 for _n, w, g in checks if w == g)
    bad_cnt = len(checks) - ok_cnt
    return {
        "bar": bar,
        "checks": checks,
        "verdict": verdict,
        "overall": "ok" if bad_cnt == 0 else "down",
        "counts": {"ok": ok_cnt, "down": bad_cnt},
        "rows": rows,
        "skipped": sorted(skip),
        "elapsed_s": round(time.time() - started, 1),
        "boot_id": boot_id,
        "slot": slot,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--v6", action="store_true", help="audit a V6 OpenWrt box")
    ap.add_argument("--version", default="", help="expected V6 version (defaults to VERSION)")
    ap.add_argument("--rootfs", default="", help="the active slot rootfs image the box should be running")
    ap.add_argument("--boot", default="", help="the active slot boot image on the box")
    ap.add_argument("--host", default="", help="device host IP/hostname (default from sshopts / LG_HOST; use 169.254.9.1 over usb0)")
    ap.add_argument("--bar", choices=sorted(DEADLINES), default="health")
    ap.add_argument("--deadline", type=float, default=None,
                    help="override the bar's window (seconds)")
    ap.add_argument("--settle-s", type=float, default=60.0,
                    help="the 'down' bar: how long the plane gets to judge every row")
    ap.add_argument("--hold-s", type=float, default=30.0,
                    help="how long a down row must stay down to fail the boot")
    ap.add_argument("--skip-rows", default="",
                    help="comma-separated row ids a venue cannot satisfy tonight")
    ap.add_argument("--json", default="", help="write the result object here")
    ap.add_argument("--log", default="", help="write the transcript here (default stderr-log)")
    args = ap.parse_args(argv)
    if not args.v6 and (not args.rootfs or not args.boot):
        ap.error("--rootfs and --boot are required unless --v6 is set")
    log = open(args.log, "a", encoding="utf-8") if args.log else sys.stdout
    skip = [s for s in args.skip_rows.split(",") if s]
    if args.v6:
        ver = args.version or (ROOT / "VERSION").read_text(encoding="utf-8").strip()
        result = audit_v6(
            ver, log,
            rootfs=args.rootfs or None,
            boot=args.boot or None,
            bar=args.bar,
            deadline_s=args.deadline,
            settle_s=args.settle_s,
            skip_rows=skip,
            host=args.host or None,
        )
    else:
        result = audit(args.rootfs, args.boot, log, bar=args.bar, deadline_s=args.deadline,
                       settle_s=args.settle_s, hold_s=args.hold_s,
                       skip_rows=skip,
                       host=args.host or None) if args.host else \
            audit(args.rootfs, args.boot, log, bar=args.bar, deadline_s=args.deadline,
                  settle_s=args.settle_s, hold_s=args.hold_s,
                  skip_rows=skip)
    report(result, log)
    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n",
                                           encoding="utf-8")
    if log is not sys.stdout:
        log.close()
    return {"ok": 0, "plane-pending": 3, "failed": 1}[result["verdict"]]


if __name__ == "__main__":
    sys.exit(main())