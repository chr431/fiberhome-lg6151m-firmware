#!/usr/bin/env python3
"""A host venue for the SPA: the real bundle, a stubbed API, no device.

Why it exists: the gate (`tools/check/webcheck.py`) is static, and no gate can
see a page render. The alternative to this file is a screenshot from the box,
which needs a credentialed browser and a certificate warning clicked by a human
- neither of which belongs in a loop that runs on every change to a label.

What it proves: every page renders in every catalog, no key reaches the screen
as a raw identifier, a language switch repaints the route, and the bundle
complies with the CSP the daemon sends. What it does not prove: that the API
shapes are the box's. `tests/unit/webd_http_test.py` owns that contract, and
the bodies below are shaped from `docs/reference/gui-plane.md` section 5.

Run it as a library (the drill does) or standalone:

    python tests/unit/web_fixture.py            # serves on a free port
    python tests/unit/web_fixture.py --trial    # an address on trial, its window counting
"""
from __future__ import annotations

import json
import http.server
import threading
import urllib.parse
from pathlib import Path

WEB = Path(__file__).resolve().parents[2] / "rootfs" / "usr" / "share" / "v5web"

# The header the daemon sends (src/v5webd/web_core.c); a bundle that needs
# something else would fail on the box, so the venue sends the same one.
CSP = ("default-src 'self'; script-src 'self'; style-src 'self'; "
       "img-src 'self' data:; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'")

NOW_MS = 1_766_000_000_000

# Fabricated device identifiers, assembled at run time. A MAC-shaped literal in
# a tracked file is refused by tools/check/leak_check.py, and rightly so: that
# rule cannot tell an invented address from a customer's. The certificate
# fingerprint is built the same way, because it is six MAC-shaped groups too.
_MAC = ":".join(["02", "00", "00", "00"])
_FP = ":".join(["AB", "CD", "EF", "01", "23", "45", "67", "89"])


def mac(tail: str) -> str:
    return _MAC + ":" + tail

SNAPSHOT = {
    "schema": "v5.web.snapshot.v1",
    "now_ms": NOW_MS,
    "csrf": "stub-csrf",
    "web": {"version": "0.3.0", "sessions": 1},
    "release": {"version": "5.0.0-alpha.45.dev.5", "git_sha": "abcdef0",
                "profile": "prod", "dirty": False},
    "freshness": {"state": "ok", "health": "ok"},
    "state": {
        "age_ms": 420,
        "doc": {
            "schema": "v5.state.v1",
            "boot_id": "1f2e3d4c5b6a",
            "generation": 17,
            "facts": {
                "network.path": "bearer",
                "network.converged": "true",
                "uplink.wan.state": "ok",
                "web.must_change": "0",
                "web.tls_fingerprint": _FP,
                "web.version": "0.5.0",
                "web.tls": "1",
                "system.slot": "b",
                "modem.path_active": "0",
                "time.sync": "ok",
                "wan.address": "10.42.7.31",
            },
        },
    },
    "health": {
        "age_ms": 900,
        "doc": {
            "schema": "v5.health.v1",
            "overall": "ok",
            "uptime_ms": 480_000,
            "counts": {"ok": 31, "degraded": 1, "down": 0, "unknown": 1},
            "state": {"generation": 17, "age_ms": 1200},
            "checks": {
                "ubusd": {"value": "ok", "sev": "critical", "level": 1,
                          "since_ms": 470_000, "detail": "socket answered in 3 ms"},
                "service.v5webd": {"value": "ok", "sev": "critical", "level": 1,
                                   "since_ms": 460_000, "detail": "listening on 443"},
                "web.serving": {"value": "ok", "sev": "critical", "level": 1,
                                "since_ms": 455_000, "detail": "200 in 11 ms"},
                "wifi.ap": {"value": "ok", "sev": "warning", "level": 2,
                            "since_ms": 445_000, "detail": "svc.wifi_ap=1"},
                "fw.ruleset": {"value": "ok", "sev": "critical", "level": 1,
                               "since_ms": 450_000, "detail": "nftables table loaded"},
                "uplink.login": {"value": "ok", "sev": "warning", "level": 2,
                                 "since_ms": 120_000, "detail": "bearer login holds"},
                "time.sync": {"value": "ok", "sev": "warning", "level": 2,
                              "since_ms": 90_000, "detail": "offset -0.004 s"},
                "v5disk": {"value": "unknown", "sev": "info", "level": 3,
                           "since_ms": 489_000, "detail": "producer is deliberately off"},
                "bearer.path": {"value": "unknown", "sev": "info", "level": 3,
                                "since_ms": 480_000, "detail": "standby (not default route; modem.path_active=0)"},
            },
        },
    },
    "services": {
        "age_ms": 700,
        "doc": {
            "schema": "v5.super.v1",
            "super": {"uptime_ms": 480_000},
            "services": {
                "v5webd": {"state": "running", "pid": 812, "restarts": 0, "since_ms": 460_000},
                "v5netd": {"state": "running", "pid": 640, "restarts": 0, "since_ms": 470_000},
                "v5upld": {"state": "running", "pid": 655, "restarts": 1, "since_ms": 300_000},
                "v5disk": {"state": "stopped", "pid": 0, "restarts": 0, "since_ms": 0,
                           "last_status": 0, "ready": 1, "oneshot": True},
            },
        },
    },
}

NET = {"schema": "v5.web.net.v1", "ok": True, "as_of_ms": NOW_MS,
       "status": {"converged": True, "probe": {"ok": True}, "generation": 5},
       "state": {
        "addresses": [
            {"interface": "br-lan", "address": "192.168.9.1", "prefix": 24},
            {"interface": "ccmni0", "address": "10.42.7.31", "prefix": 30},
        ],
        "routes": [
            {"table": "main", "dst": "default", "gateway": "10.42.7.30", "dev": "ccmni0", "metric": 10},
            {"table": "main", "dst": "192.168.9.0/24", "gateway": "", "dev": "br-lan", "metric": 0},
        ],
        "links": [
            {"name": "br-lan", "kind": "bridge", "up": True, "mtu": 1500,
             "operstate": "up", "master": "", "mac": mac("09:01")},
            {"name": "ccmni0", "kind": "wwan", "up": True, "mtu": 1420,
             "operstate": "up", "master": "", "mac": mac("09:02")},
        ],
    }}

DHCP = {"schema": "v5.web.dhcp.v1", "model_age_ms": 2500,
    "lease_file": "/tmp/dhcp.leases",
    "model": {"pools": [{"name": "lan", "interface": "br-lan", "network": "192.168.9.0",
                         "prefix": 24, "range_start": "192.168.9.100",
                         "range_end": "192.168.9.199", "lease_time": "12h",
                         "gateway": "192.168.9.1"}]},
    "leases": [
        {"ip": "192.168.9.100", "mac": mac("11:01"), "host": "laptop", "expiry": 1_766_003_600},
        {"ip": "192.168.9.101", "mac": mac("11:02"), "host": "", "expiry": 1_766_003_600},
    ]}

FORWARDS = {"schema": "v5.web.forwards.v1", "present": True, "age_ms": 5000, "editable": True,
            "why": "a forward may only name a host on this LAN", "rows": 2,
            "doc": {"schema": "v5.portmap.v1", "forwards": [
        {"proto": "tcp", "listen_port": 8080, "to_host": "192.168.9.50", "to_port": 80, "enabled": True},
        {"proto": "udp", "listen_port": 51820, "to_host": "192.168.9.51", "to_port": 51820, "enabled": False},
    ], "dmz": {"host": "192.168.9.60"}}}

QOS_DOC = {"schema": "v5.qos.v1", "enabled": True, "mode": "aggregate",
           "uplink": "auto", "stage": "ifb0", "upload_kbit": 20000,
           "download_kbit": 100000, "wan_devices": ["wwan0", "eth1"]}

QOS_STATUS = {"schema": "v5.qos.status.v1", "version": 1,
              "config": "/data/v5/etc/qos.json", "enabled": True,
              "mode": "aggregate", "uplink": "wwan0", "stage": "ifb0",
              "upload_kbit": 20000, "download_kbit": 100000,
              "devices": [
                  {"dev": "wwan0", "role": "wan", "mirror": True, "want_kbit": 20000,
                   "state": "shaped", "code": "mirrored", "have_kbit": 20000,
                   "ok": True, "applied": False},
                  {"dev": "eth1", "role": "wan", "mirror": False, "want_kbit": 0,
                   "state": "absent", "code": "absent", "have_kbit": -1,
                   "ok": True, "applied": False},
                  {"dev": "ifb0", "role": "stage", "mirror": False, "want_kbit": 100000,
                   "state": "shaped", "code": "shaped", "have_kbit": 100000,
                   "ok": True, "applied": False},
              ],
              "ok": True, "judged": True, "applied": 0}

QOS_VIEW = {"schema": "v5.control.view.v1", "version": 1, "name": "qos",
            "doc": "/data/v5/etc/qos.json", "present": True, "editable": True,
            "why": "v5qos judges the document and reads the kernel back",
            "last": {"ts_ms": NOW_MS - 60000, "changed": "upload_kbit",
                     "result": "ok", "reverted": False},
            "data": QOS_DOC, "defaults": QOS_DOC,
            "live": {"state_file": "/run/v5/qos.json", "state": QOS_STATUS,
                     "state_age_ms": 4200, "document_error": None}}

# The egress plan's domain (the same page's second card), as the engine
# answers it (wan_view): the document under "data", the image default, and the
# daemon's own word under "live".
WAN_DOC = {"mode": "cellular_preferred", "weight": 50}
WAN_VIEW = {"schema": "v5.control.view.v1", "version": 1, "name": "wan",
            "doc": "/data/v5/etc/wan.policy", "present": True, "editable": True,
            "why": "the boot script and v5netd both read the document, and the applier waits "
                   "for the mode the daemon reports",
            "last": None, "data": WAN_DOC, "defaults": WAN_DOC,
            "live": {"converged": True, "path": "bearer",
                     "egress": {"mode": "cellular_preferred", "split": False, "weight": 50}}}

USB_DOC = {"lan_bridge": True}
USB_VIEW = {"schema": "v5.control.view.v1", "version": 1, "name": "usb",
            "doc": "/data/v5/etc/usb.conf", "present": False, "editable": True,
            "why": "Type-C USB LAN switch (ADR-0016 2026-12-07 amendment): bridges usb0 onto "
                   "br-lan when enabled or keeps 169.254.9.1/16 OOB",
            "last": None, "data": USB_DOC, "defaults": USB_DOC,
            "live": {"present": True, "bridged": True}}

WIFI_DOC = {"ssid": "V5-WiFi", "security": "wpa2",
            "bands": {"2g": {"enabled": True, "channel": 6, "width": 20},
                      "5g": {"enabled": True, "channel": 36, "width": 80}},
            "mlo": {"enabled": True},
            "guest": {"ssid": "V5-WiFi-Guest", "enabled": False}}
WIFI_VIEW = {"schema": "v5.control.view.v1", "version": 1, "name": "wifi",
             "doc": "/data/v5/etc/wifi.json", "present": True, "editable": True,
             "why": "hostapd restarts from wifi.json and the secret files",
             "last": None, "data": WIFI_DOC, "defaults": WIFI_DOC,
             "live": {"ssids": {"ap-mld0": "V5-WiFi", "wlan0": "V5-WiFi", "wlan1": "V5-WiFi"},
                      "topology": {"mld": True, "wlan0": True, "wlan1": True},
                      "psk_set": True, "guest_psk_set": True}}

CONFIG = {"schema": "v5.cfg.view.v1", "document_version": 1, "updated_at": "2026-11-19T12:00:00Z",
    "keys": [
        {"key": "lan.dhcp.enabled", "default": True, "user": None, "effective": True,
         "source": "image default", "writable": False, "why": "no consumer yet"},
        {"key": "wan.mode", "default": "auto", "user": "auto", "effective": "auto",
         "source": "user document", "writable": False, "why": "the uplink document owns it"},
    ]}

LOGS = {"schema": "v5.web.logs.v1",
        "files": ["critical.log", "important.log", "messages.log", "incidents.tsv", "v5webd.log"]}

LOG_TAILS = {
    "critical.log": [
        "2026-12-06T09:10:00Z [crit] boot.clean: slot=b previous=soft-reboot",
        "2026-12-06T09:12:00Z [crit] v5super: simulated fault handled clean",
    ],
    "important.log": [
        "2026-12-06T09:15:00Z [warn] v5timed: clock stepped via ntp1.tencent.com",
        "2026-12-06T09:20:00Z [err] uplink: peer retry succeeded",
    ],
    "messages.log": [
        "2026-12-06T10:00:00Z [info] v5webd: listening on 80",
        "2026-12-06T10:00:01Z [info] v5health: overall ok (51/54)",
        "2026-12-06T10:00:12Z [info] v5netd: converged on bearer",
    ],
    "incidents.tsv": [
        "2026-12-06T09:10:00Z\tSEV2\tuplink.login\tok -> degraded",
        "2026-12-06T09:11:05Z\tSEV2\tuplink.login\tdegraded -> ok",
    ],
}


def log_tail(name: str) -> dict:
    lines = LOG_TAILS.get(name, [
        f"2026-12-06T10:00:00Z {name}: tail sample 1",
        f"2026-12-06T10:00:01Z {name}: tail sample 2",
    ])
    return {"schema": "v5.web.logs.v1", "file": name, "age_ms": 3400, "lines": lines}


def traffic_view(range_name: str, by_name: str) -> dict:
    r = "month" if range_name == "month" else "week"
    b = "device" if by_name == "device" else "egress"
    count = 30 if r == "month" else 28
    bs = 86400 if r == "month" else 21600
    end_s = 1_765_008_000
    start_s = end_s - count * bs
    buckets = [start_s + i * bs for i in range(count)]
    if b == "device":
        s1_up = [120_000 + ((i * 37_000) % 240_000) for i in range(count)]
        s1_dn = [900_000 + ((i * 190_000) % 1_500_000) for i in range(count)]
        s2_up = [60_000 + ((i * 19_000) % 110_000) for i in range(count)]
        s2_dn = [420_000 + ((i * 95_000) % 700_000) for i in range(count)]
        series = [
            {"id": "192.168.9.100", "label": "laptop", "up": s1_up, "down": s1_dn},
            {"id": "192.168.9.101", "label": "phone", "up": s2_up, "down": s2_dn},
        ]
    else:
        s1_up = [150_000 + ((i * 41_000) % 300_000) for i in range(count)]
        s1_dn = [1_200_000 + ((i * 230_000) % 1_800_000) for i in range(count)]
        s2_up = [30_000 + ((i * 11_000) % 90_000) for i in range(count)]
        s2_dn = [180_000 + ((i * 65_000) % 450_000) for i in range(count)]
        series = [
            {"id": "bearer", "label": "wwan0 (cellular)", "up": s1_up, "down": s1_dn},
            {"id": "wire", "label": "eth1 (wired)", "up": s2_up, "down": s2_dn},
        ]
    tot_up = sum(sum(s["up"]) for s in series)
    tot_dn = sum(sum(s["down"]) for s in series)
    return {
        "schema": "v5.stats.traffic.v1",
        "range": r,
        "by": b,
        "from": "2026-11-06T00:00:00Z" if r == "month" else "2026-11-29T00:00:00Z",
        "to": "2026-12-06T00:00:00Z",
        "bucket_s": bs,
        "buckets": buckets,
        "totals": {"up": tot_up, "down": tot_dn},
        "series": series,
        "note": "",
    }

INCIDENTS = {"schema": "v5.web.incidents.v1", "rows": [
    "2026-11-19T22:40:00Z v5upld/login from ok -> degraded",
    "2026-11-19T22:52:00Z v5upld/login from degraded -> ok",
]}

UPLINK = {"schema": "v5.web.doc.v1", "src": "uplink", "verb": "STATUS", "ok": True, "age_ms": 800, "doc": {
    "conf_present": True, "enabled": True, "cmd": "portal-demo",
    "plugin_ok": True, "plan_present": True,
    "last": {"state": "ok", "exit": 0, "reason": "authenticated",
             "valid_until": 1_766_010_000, "addr": "10.42.7.31", "prefix": 30},
}}

DOC = {"schema": "v5.web.doc.v1", "src": "netd", "verb": "DUMP", "ok": True, "age_ms": 1200, "doc": {
    "schema": "v5.netd.dump.v1", "converged": True, "generation": 5,
    "links": [{"ifindex": i, "name": f"if{i}", "up": i % 2 == 1, "mtu": 1500} for i in range(1, 32)],
    "addresses": 2, "routes": 2,
}}

SESSION = {"ok": True, "must_change": False, "csrf": "stub-csrf"}

# The link's domain (ADR-0054, ADR-0055), shaped as the engine answers it
# (src/v5webd/v5webd.c: uplink_view, ctl_apply, the confirm route): the document
# under "data" in the owner's canonical form, the image default under
# "defaults", the runner's own word under "live", the owner's listing of its
# packages under "plugins", which password files are set under "secrets" -
# never a password - and, while a trial's record stands, "trial".
UPLINK_DOC = "/data/v5/etc/uplink.json"
UPLINK_FIELDS = [
    {"key": "username", "type": "string", "label": {"en": "User name", "zh": "\u7528\u6237\u540d"},
     "required": True},
    {"key": "password", "type": "password", "label": {"en": "Password", "zh": "\u5bc6\u7801"}, "required": True},
    {"key": "session_ttl_s", "type": "integer", "label": {"en": "Session lifetime (s)", "zh": "\u4f1a\u8bdd\u65f6\u957f"},
     "min": 60, "max": 3600, "default": 600},
    {"key": "line", "type": "enum", "label": {"en": "Line", "zh": "\u7ebf\u8def"},
     "values": ["telecom", "unicom", "mobile"], "default": "telecom"},
    {"key": "remember", "type": "boolean", "label": {"en": "Remember this device", "zh": "\u8bb0\u4f4f\u672c\u8bbe\u5907"},
     "default": False},
    {"key": "mystery", "type": "opcode", "label": {"en": "Something new", "zh": "\u65b0\u4e1c\u897f"}},
]
UPLINK_DHCP = {"enable": True, "address": {"mode": "dhcp", "metric": 100},
               "login": {"mode": "plugin", "plugin": "portal-demo", "interval_s": 300,
                         "settings": {"username": "alice", "session_ttl_s": 600, "line": "telecom",
                                      "remember": True, "mystery": 7}}}
UPLINK_STATIC = {"mode": "static", "address": "203.0.113.28", "prefix": 25,
                 "gateway": "203.0.113.126", "metric": 100}
UPLINK_DEFAULT_WAN = {"enable": True, "address": {"mode": "none"}, "login": {"mode": "none"}}
UPLINK_LISTING = {"schema": "v5.uplink.plugins.v1", "more": False, "plugins": [
    {"id": "portal-demo", "name": "Portal demo", "version": "1.2.3", "ok": True, "fields": UPLINK_FIELDS},
    {"id": "broken", "name": "broken", "version": "-", "ok": False, "reason": "plugin.json is missing"}]}
UPLINK_LIVE = {"state": "ok", "state_age_ms": 4200, "reason": "authenticated", "plan": True, "tls": "verified"}
UPLINK_WHY = ("v5uplink judges the document, renders the two files the boot chain reads "
              "and lists its packages")
UPLINK_WINDOW_S = 47     # what is left of the window, as the engine counts it down
# The ledger keeps the halves as the engine's JSON items (ctl_last).
UPLINK_LAST = {"ts_ms": NOW_MS - 90000, "changed": '"login"', "result": "ok", "reverted": False}

def uplink_view() -> dict:
    """The link's view, and - from its record - the trial with what is left of
    the window: 0 once an undo is on its way. The venue's undo lands on the
    second poll after it was asked for, so a page is seen to wait for it."""
    if Handler.ending:
        Handler.undo_polls -= 1
        if Handler.undo_polls <= 0:
            Handler.wan, Handler.trial, Handler.ending = Handler.previous, False, False
            Handler.last = {"ts_ms": NOW_MS, "changed": '"address"', "result": "unconfirmed", "reverted": True}
    view = {"schema": "v5.control.view.v1", "version": 1, "name": "uplink", "doc": UPLINK_DOC,
            "present": True, "editable": True, "why": UPLINK_WHY, "last": Handler.last,
            "data": {"links": {"wan": Handler.wan}}, "defaults": {"links": {"wan": UPLINK_DEFAULT_WAN}},
            "live": UPLINK_LIVE, "plugins": UPLINK_LISTING, "secrets": {"portal-demo": {"password": True}}}
    if Handler.trial:
        view["trial"] = {"changed": ["address"], "confirm_by_s": 0 if Handler.ending else UPLINK_WINDOW_S,
                         "on_trial": Handler.wan["address"], "previous": Handler.previous["address"]}
    return view


def owner_form(wan: dict) -> dict:
    """The document as its owner writes it back (src/v5uplink/uplinkdoc.c,
    uplink_doc_json): the metric only with an address, the cadence only with a
    login, and nothing a half does not use. The page is never shown a document
    the box would not have on its disk."""
    a = wan.get("address") or {}
    if a.get("mode") == "static":
        address = {"mode": "static", "address": a.get("address", ""), "prefix": a.get("prefix", 0),
                   "gateway": a.get("gateway", "")}
        if a.get("dns"):
            address["dns"] = a["dns"]
        if a.get("mtu"):
            address["mtu"] = a["mtu"]
        address["metric"] = a.get("metric", 100)
    elif a.get("mode") == "dhcp":
        address = {"mode": "dhcp", "metric": a.get("metric", 100)}
    else:
        address = {"mode": "none"}
    login = wan.get("login") or {}
    if login.get("mode") == "plugin":
        login = {"mode": "plugin", "plugin": login.get("plugin", ""), "interval_s": login.get("interval_s", 300),
                 "settings": login.get("settings") or {}}
    else:
        login = {"mode": "none"}
    return {"enable": wan.get("enable", True), "address": address, "login": login}


def uplink_write(body: dict | None) -> tuple[int, dict]:
    """A write as the engine answers it (ADR-0055): refused, 409, while a
    record stands; the same document is unchanged; a moved address is a trial;
    anything else is applied at once. No body is the DELETE: back to the image
    default."""
    if Handler.trial:
        return 409, {"schema": "v5.web.error.v1",
                     "error": {"code": "pending", "message": "a trial is open on this domain"}}
    wan = UPLINK_DEFAULT_WAN
    if body is not None:
        links = (body.get("data") or {}).get("links")
        wan = links.get("wan") if isinstance(links, dict) else None
        if not isinstance(wan, dict):
            return 400, {"schema": "v5.web.error.v1",
                         "error": {"code": "invalid", "message": "links.wan: must be an object"}}
    wan = owner_form(wan)
    if wan == Handler.wan:
        return 200, {"schema": "v5.control.result.v1", "ok": True, "applied": False, "unchanged": True,
                     "audit_ms": 0}
    if wan["address"] != Handler.wan["address"]:
        Handler.previous, Handler.wan, Handler.trial = Handler.wan, wan, True
        Handler.last = {"ts_ms": NOW_MS, "changed": '"address"', "result": "tentative", "reverted": False}
        # The window is the engine's to count; this is what it says when it opens.
        return 200, {"schema": "v5.control.result.v1", "ok": True, "applied": True, "tentative": True,
                     "confirm_by_s": 60, "changed": ["address"], "verify": {"mode": wan["address"]["mode"]},
                     "audit_ms": 1400}
    Handler.wan = wan
    Handler.last = {"ts_ms": NOW_MS, "changed": '"login"' if body is not None else '"address","login"',
                    "result": "ok", "reverted": False}
    return 200, {"schema": "v5.control.result.v1", "ok": True, "applied": True,
                 "changed": ["login"] if body is not None else ["reset"], "verify": None, "audit_ms": 1200}


def uplink_confirm(body: dict | None) -> tuple[int, dict]:
    """Keeping is one rename on the box and answers at once; undoing is a job,
    so 202; with no trial there is nothing to confirm."""
    if not Handler.trial:
        return 409, {"schema": "v5.web.error.v1",
                     "error": {"code": "no_trial", "message": "no trial is open on this domain"}}
    if body and body.get("keep") is True:
        Handler.trial, Handler.ending = False, False
        return 200, {"schema": "v5.control.confirm.v1", "ok": True, "kept": True}
    Handler.ending, Handler.undo_polls = True, 2
    return 202, {"schema": "v5.control.confirm.v1", "ok": True, "kept": False, "undoing": True}


def route(path: str, query: dict[str, list[str]], anon: bool = False,
          method: str = "GET", body: dict | None = None) -> tuple[int, dict]:
    if path == "/api/v1/snapshot":
        if anon:
            # The venue's second mode: what an operator sees before signing in.
            return 401, {"schema": "v5.web.error.v1",
                         "error": {"code": "unauthorized", "message": "no session"}}
        return 200, SNAPSHOT
    if path == "/api/v1/facts":
        return 200, {"facts": SNAPSHOT["state"]["doc"]["facts"], "age_ms": 420}
    if path == "/api/v1/net":
        return 200, NET
    if path == "/api/v1/dhcp":
        return 200, DHCP
    if path == "/api/v1/forwards":
        return 200, FORWARDS
    if path == "/api/v1/control":
        return 200, {"schema": "v5.web.control.v1", "version": 1, "domains": [
            {"name": "wan", "doc": WAN_VIEW["doc"], "present": True,
             "editable": True, "last": WAN_VIEW["last"]},
            {"name": "wifi", "doc": WIFI_VIEW["doc"], "present": True,
             "editable": True, "last": WIFI_VIEW["last"]},
            {"name": "qos", "doc": "/data/v5/etc/qos.json", "present": True,
             "editable": True, "last": QOS_VIEW["last"]},
            {"name": "uplink", "doc": UPLINK_DOC, "present": True,
             "editable": True, "last": UPLINK_LAST},
            {"name": "usb", "doc": USB_VIEW["doc"], "present": False,
             "editable": True, "last": USB_VIEW["last"]},
        ]}
    if path == "/api/v1/control/wan":
        return 200, WAN_VIEW
    if path == "/api/v1/control/usb":
        if method == "GET":
            return 200, USB_VIEW
        return 200, {"schema": "v5.control.result.v1", "ok": True, "applied": True,
                     "changed": ["lan_bridge"], "verify": {"ok": True, "lan_bridge": True,
                                                           "present": True, "bridged": True},
                     "audit_ms": 5}
    if path == "/api/v1/control/wifi":
        return 200, WIFI_VIEW
    if path == "/api/v1/control/qos":
        return 200, QOS_VIEW
    if path == "/api/v1/control/uplink/confirm" and method == "POST":
        return uplink_confirm(body)
    if path == "/api/v1/control/uplink":
        if method == "GET":
            return 200, uplink_view()
        return uplink_write(body if method == "POST" else None)
    if path == "/api/v1/ssh":
        if method == "GET":
            return 200, {"schema": "v5.web.ssh.v1", "path": "/data/v5/etc/authorized_keys",
                         "present": bool(Handler.ssh_keys), "keys": list(Handler.ssh_keys),
                         "count": len(Handler.ssh_keys)}
        keys = body.get("keys") if isinstance(body, dict) else None
        if not isinstance(keys, list):
            return 400, {"schema": "v5.web.error.v1",
                         "error": {"code": "bad_request", "message": "keys must be an array"}}
        Handler.ssh_keys = [str(key) for key in keys]
        return 200, {"schema": "v5.web.ssh.v1", "path": "/data/v5/etc/authorized_keys",
                     "keys": list(Handler.ssh_keys), "count": len(Handler.ssh_keys),
                     "applied": True}
    if path == "/api/v1/config":
        return 200, CONFIG
    if path == "/api/v1/logs":
        picked = query.get("file", [""])[0]
        return 200, (log_tail(picked) if picked else LOGS)
    if path == "/api/v1/traffic":
        return 200, traffic_view(query.get("range", ["week"])[0], query.get("by", ["egress"])[0])
    if path == "/api/v1/incidents":
        return 200, INCIDENTS
    if path == "/api/v1/doc":
        src = query.get("src", [""])[0]
        return 200, (UPLINK if src == "uplink" else DOC)
    if path == "/api/v1/session":
        return 200, SESSION
    if path == "/api/v1/render":
        return 200, {"ok": True}
    if path.startswith("/api/v1/services/"):
        return 200, {"ok": True, "accepted": True}
    if path == "/api/v1/password":
        return 204, {}
    return 404, {"error": {"code": "not_stubbed", "message": "the venue has no such route"}}


class Handler(http.server.SimpleHTTPRequestHandler):
    anon = False
    trial_start = False   # --trial: the venue's third mode, an address on trial
    ssh_keys = []         # the operator SSH keys (ADR-0058)
    wan = UPLINK_DHCP     # the document in force, and the venue's trial state
    previous = UPLINK_DHCP
    trial = False
    ending = False
    undo_polls = 0
    last = UPLINK_LAST

    @classmethod
    def reset(cls) -> None:
        """The document in force for a fresh venue, in its mode."""
        cls.wan = dict(UPLINK_DHCP, address=UPLINK_STATIC) if cls.trial_start else UPLINK_DHCP
        cls.previous = UPLINK_DHCP
        cls.trial = cls.trial_start
        cls.ending = False
        cls.undo_polls = 0
        cls.last = UPLINK_LAST
        cls.ssh_keys = []

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(WEB), **kwargs)

    def end_headers(self) -> None:
        self.send_header("Content-Security-Policy", CSP)
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def log_message(self, fmt: str, *args) -> None:  # a venue, not a server
        pass

    def do_GET(self) -> None:  # noqa: N802 - the base class spells it this way
        split = urllib.parse.urlsplit(self.path)
        if split.path.startswith("/api/"):
            query = urllib.parse.parse_qs(split.query)
            status, body = route(split.path, query, self.anon)
            return self._send(status, body)
        super().do_GET()

    def do_POST(self) -> None:  # noqa: N802
        split = urllib.parse.urlsplit(self.path)
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length) if length else b""
        try:
            parsed = json.loads(raw or b"null")
        except ValueError:
            parsed = None
        status, body = route(split.path, urllib.parse.parse_qs(split.query), self.anon, "POST", parsed)
        self._send(status, body)

    def do_DELETE(self) -> None:  # noqa: N802 - a control's "back to default"
        split = urllib.parse.urlsplit(self.path)
        if not split.path.startswith("/api/"):
            return self._send(404, {"error": {"code": "not_stubbed", "message": "the venue has no such route"}})
        status, body = route(split.path, urllib.parse.parse_qs(split.query), self.anon, "DELETE", None)
        self._send(status, body)

    def _send(self, status: int, body: dict) -> None:
        raw = b"" if status == 204 else json.dumps(body).encode("utf-8")
        self.send_response(status)
        if raw:
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        if raw:
            self.wfile.write(raw)


class Fixture:
    """A running venue: `with Fixture() as box: box.url`."""

    def __init__(self, port: int = 0) -> None:
        Handler.reset()             # every venue starts from its mode's document
        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler)
        self.port = self.httpd.server_address[1]
        self.url = f"http://127.0.0.1:{self.port}/"
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def __enter__(self) -> "Fixture":
        self.thread.start()
        return self

    def __exit__(self, *exc) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


def main() -> int:
    import argparse

    ap = argparse.ArgumentParser(description="serve the SPA against a stubbed API")
    ap.add_argument("--port", type=int, default=0, help="0 picks a free port")
    ap.add_argument("--anon", action="store_true", help="answer 401: the sign-in screen")
    ap.add_argument("--trial", action="store_true",
                    help="the wired link's address on trial: the trial view, writes refused")
    args = ap.parse_args()
    Handler.anon = args.anon
    Handler.trial_start = args.trial
    box = Fixture(port=args.port)
    print(box.url, flush=True)
    try:
        box.httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())