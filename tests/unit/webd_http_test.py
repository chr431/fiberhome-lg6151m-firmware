#!/usr/bin/env python3
"""v5webd over real sockets: a venue, a credential, a login, and a fault or two.

Run in the proving venue (tools/test/v5t.py finds it):

    python3 tests/unit/webd_http_test.py /path/to/v5webd [--skip-realtime]

Every assertion is a line; the exit status is the verdict. With
--skip-realtime the one section that waits on the daemon's own timers is left
out: test_v5webd (the loop tier) runs it that way, test_v5webd_contracts runs
the whole suite. The C suite covers
the pure decisions, this one covers what only a socket can show: that a daemon
that cannot provision does not listen, that the image default opens nothing but
the password form, that a session really is dropped on SIGHUP, and that a stale
state file renders stale.

The credential here is written with hashlib, not by the daemon: the record is a
document (docs/reference/gui-plane.md), and a second implementation reading and
writing it is what keeps the shape honest.
"""
from __future__ import annotations

import hashlib
import http.client
import json
import os
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

FAILS = []
CHECKS = 0
# The loop tier runs the suite without its real-time section (2j), which waits
# for the daemon's own five-second touch and a six-second applier.
SKIP_REALTIME = "--skip-realtime" in sys.argv[2:]


def check(cond, name, detail=""):
    global CHECKS
    CHECKS += 1
    if cond:
        print("ok   " + name)
    else:
        print("FAIL " + name + (" :: " + detail if detail else ""))
        FAILS.append(name)


STATE = {
    "schema": "v5.state.v1", "boot_id": "boot-test", "generation": 7,
    "ts": "2026-11-19T05:00:00Z", "ts_ms": 1,
    "facts": {
        "network.converged": "true", "health.overall": "ok", "health.free_bytes": "1024",
        "time.synced": "1", "modem.reg": "home", "uplink.wan.state": "unknown",
        "wifi.psk_hint": "must-not-render",
    },
    "services": {}, "network": {}, "wifi": {}, "modem": {}, "health": {},
}
HEALTH = {
    "schema": "v5.health.v2", "overall": "ok",
    "counts": {"ok": 2, "degraded": 0, "down": 0, "unknown": 1},
    "checks": {
        "service.v5state": {"kind": "process", "level": "L1", "value": "ok", "since_ms": 1,
                            "sev": "SEV1", "verb": "restart:v5state", "detail": "matches=1"},
        "uplink.login": {"kind": "claim", "level": "L3", "value": "unknown", "since_ms": 1,
                         "sev": "SEV3", "verb": "none", "detail": "no operator plugin"},
    },
}



V5QOS_STUB = """#!/bin/sh
# v5qos stand-in: records every call and answers the two documents the control
# tests send. The daemon's contract is what is judged here - stage, judge,
# install, one pass, read the verdict back - not tc's.
echo "$*" >> "$V5QOS_LOG"
doc=""
img=""
state=""
prev=""
for a in "$@"; do
  case "$prev" in
    --config) img="$a" ;;
    --user-config) doc="$a" ;;
    --state-file) state="$a" ;;
  esac
  prev="$a"
done
case "$1" in
  check)
    if grep -q '"bogus"' "$img" 2>/dev/null; then
      echo '{"schema":"v5.qos.check.v1","version":1,"ok":false,"error":"bogus is not a v5.qos.v1 key"}'
      exit 2
    fi
    ;;
  apply)
    if [ -z "$doc" ] || [ ! -f "$doc" ]; then doc="$img"; fi
    if grep -q '"enabled"[[:space:]]*:[[:space:]]*false' "$doc" 2>/dev/null; then
      body='{"schema":"v5.qos.status.v1","version":1,"config":"'$doc'","enabled":false,"mode":"aggregate","uplink":"wwan0","stage":"ifb0","upload_kbit":0,"download_kbit":0,"devices":[{"dev":"wwan0","role":"wan","mirror":false,"want_kbit":0,"state":"absent","code":"absent","have_kbit":-1,"ok":true,"applied":false},{"dev":"ifb0","role":"stage","mirror":false,"want_kbit":0,"state":"absent","code":"absent","have_kbit":-1,"ok":true,"applied":false}],"ok":true,"judged":true,"applied":0}'
      if [ -n "$state" ]; then printf '%s\n' "$body" > "$state"; fi
      echo "$body"
      exit 0
    fi
    if grep -q '"applyfail"' "$doc" 2>/dev/null; then
      body='{"schema":"v5.qos.status.v1","version":1,"config":"'$doc'","enabled":true,"mode":"aggregate","uplink":"wwan0","stage":"ifb0","upload_kbit":20000,"download_kbit":100000,"devices":[{"dev":"ifb0","role":"stage","mirror":false,"want_kbit":100000,"state":"no-device","code":"no-device","have_kbit":-1,"ok":false,"applied":false}],"ok":false,"judged":true,"applied":0}'
      if [ -n "$state" ]; then echo "$body" > "$state"; fi
      echo "$body"
      exit 1
    fi
    body='{"schema":"v5.qos.status.v1","version":1,"config":"'$doc'","enabled":true,"mode":"aggregate","uplink":"wwan0","stage":"ifb0","upload_kbit":20000,"download_kbit":100000,"devices":[{"dev":"wwan0","role":"wan","mirror":true,"want_kbit":20000,"state":"shaped","code":"mirrored","have_kbit":20000,"ok":true,"applied":true},{"dev":"ifb0","role":"stage","mirror":false,"want_kbit":100000,"state":"shaped","code":"shaped","have_kbit":100000,"ok":true,"applied":true}],"ok":true,"judged":true,"applied":0}'
    if [ -n "$state" ]; then echo "$body" > "$state"; fi
    echo "$body"
    ;;
esac
exit 0
"""

V5NFT_STUB = r"""#!/bin/sh
# v5nft stand-in: records every call and refuses one document shape. The
# daemon's own contract is what is judged here - stage, judge, install,
# apply - not nft's.
echo "$*" >> "$V5NFT_LOG"
case "$1" in
  check)
    if grep -q '8\.8\.8\.8' "$3" 2>/dev/null; then
      echo "portmap: forwards[0]: to_host 8.8.8.8 is outside every lan zone subnet" >&2
      exit 2
    fi
    ;;
  apply)
    if grep -q 'applyfail' "$3" 2>/dev/null; then
      echo "v5nft: nft: table v5: apply refused" >&2
      exit 1
    fi
    ;;
  status)
    # The control plane's verification reads this: the table exists and the
    # running ruleset matches the model (ADR-0030).
    echo '{"schema":"v5.nft.status.v1","nft_present":true,"table_present":true,"applied":true,"diff":{"converged":true,"rules_added":0,"rules_missing":0,"chains_missing":0,"chains_extra":0,"policy_changed":0}}'
    ;;
esac
exit 0
"""

def write_venue(root: Path) -> None:
    (root / "www").mkdir(parents=True, exist_ok=True)
    (root / "www" / "index.html").write_text(
        '<!doctype html><script type="module" src="/app.js"></script>\n', encoding="utf-8")
    (root / "www" / "app.js").write_text("export const x = 1;\n", encoding="utf-8")
    (root / "logs").mkdir()
    (root / "cfg").mkdir()
    (root / "svc").mkdir()
    (root / "state.json").write_text(json.dumps(STATE), encoding="utf-8")
    (root / "health.json").write_text(json.dumps(HEALTH), encoding="utf-8")
    (root / "cfg" / "v5.json").write_text(json.dumps({
        "schema": "v5.cfg.v1", "version": 4, "updated_at": "2026-11-19T00:00:00Z",
        "data": {"lan": {"ip": "192.168.9.1"}}}), encoding="utf-8")
    (root / "cfg" / "defaults.json").write_text(json.dumps({
        "schema": "v5.cfg.v1", "version": 1,
        "data": {"lan": {"ip": "192.168.9.1"}, "wan": {"mode": "dhcp"}}}), encoding="utf-8")
    (root / "cfg" / "schema.json").write_text(json.dumps({
        "schema": "v5.cfg.schema.v1",
        "keys": {"lan.ip": {"type": "string", "format": "ipv4"},
                 "wan.mode": {"type": "string", "enum": ["dhcp", "static"]}}}), encoding="utf-8")
    (root / "svc" / "v5state.svc").write_text("name = v5state\nexec = /usr/sbin/v5state\n",
                                              encoding="utf-8")
    (root / "svc" / "dnsmasq.svc").write_text("name = dnsmasq\nexec = /usr/sbin/dnsmasq\n",
                                              encoding="utf-8")
    (root / "logs" / "v5.log").write_text('{"level":"info","msg":"hello"}\n' * 5, encoding="utf-8")
    (root / "qos-default.json").write_text(json.dumps({
        "schema": "v5.qos.v1", "enabled": False, "mode": "aggregate",
        "uplink": "auto", "stage": "ifb0", "upload_kbit": 0, "download_kbit": 0,
        "wan_devices": ["wwan0", "eth1"]}), encoding="utf-8")
    (root / "v5-release").write_text(json.dumps({
        "schema": "v5.release-identity.v1", "version": "5.0.0-alpha.45.dev.5",
        "git_sha": "abcdef0", "profile": "prod", "dirty": False}), encoding="utf-8")
    (root / "wifi_psk").write_text("fixture-passphrase", encoding="utf-8")
    (root / "wifi_guest_psk").write_text("", encoding="utf-8")
    tool = root / "v5nft"
    tool.write_text(V5NFT_STUB, encoding="utf-8", newline="\n")
    tool.chmod(0o755)
    qos = root / "v5qos"
    qos.write_text(V5QOS_STUB, encoding="utf-8", newline="\n")
    qos.chmod(0o755)


def write_cred(path: Path, password: str, must_change: int = 0,
               iterations: int = 20000) -> None:
    """Write a v5.gui.credential.v1 record with a standard PBKDF2-HMAC-SHA256."""
    salt = os.urandom(16)
    digest = hashlib.pbkdf2_hmac("sha256", password.encode(), salt, iterations, 32)
    path.write_text(json.dumps({
        "schema": "v5.gui.credential.v1", "user": "admin",
        "algo": "pbkdf2-hmac-sha256", "iterations": iterations,
        "salt": salt.hex(), "hash": digest.hex(),
        "must_change": must_change, "changed_ms": int(time.time() * 1000),
    }) + "\n", encoding="utf-8")
    path.chmod(0o600)


def verifies(record: dict, password: str) -> bool:
    salt = bytes.fromhex(record["salt"])
    digest = hashlib.pbkdf2_hmac("sha256", password.encode(), salt, record["iterations"], 32)
    return digest.hex() == record["hash"]


def pick_port() -> int:
    """Bind an ephemeral port, learn it, release it. The daemon then takes it
    explicitly: parsing a port out of a pipe is a second protocol to debug."""
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def base_args(binary: str, root: Path, cred: Path, extra_sock: str, port: int,
             http_port: int = 0, tls: str = "on", state_sock: str = "") -> list[str]:
    """The daemon's argv. `tls` is the mode under test (ADR-0039: the image's
    default is off, and this suite names the mode it means rather than relying
    on a default that has changed once already)."""
    args = [
        binary, "--listen", "127.0.0.1:%d" % port, "--tls", tls,
        "--http-port", str(http_port) if http_port else "off", "--www", str(root / "www"),
        "--passwd", str(cred), "--cert", str(root / "gui.crt"),
        "--key", str(root / "gui.key"), "--state-dir", str(root), "--socket", extra_sock,
        "--log-dir", str(root / "logs"), "--config", str(root / "cfg" / "v5.json"),
        "--defaults", str(root / "cfg" / "defaults.json"),
        "--schema", str(root / "cfg" / "schema.json"), "--manifest-dir", str(root / "svc"),
        "--uplink-conf", str(root / "uplink.conf"), "--plugins-dir", str(root / "plugins"),
        "--lease-file", str(root / "leases"), "--portmap", str(root / "portmap.json"),
        "--dhcp-model", str(root / "dhcp.json"),
        "--v5nft", str(root / "v5nft"),
        "--qos-model", str(root / "qos-default.json"),
        "--qos-user", str(root / "qos.json"),
        "--qos-state", str(root / "qos.state"),
        "--v5qos", str(root / "v5qos"),
        "--release", str(root / "v5-release"),
        "--wifi-psk", str(root / "wifi_psk"),
        "--wifi-guest-psk", str(root / "wifi_guest_psk"),
    ]
    if state_sock:
        # The venue plays the state bus, so the facts the daemon publishes are
        # readable here and not only on a box (ADR-0039 leans on web.transport).
        args += ["--state-socket", state_sock]
    return args


def wait_for_port(port: int, proc: subprocess.Popen, timeout: float = 8.0) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            raise RuntimeError("daemon exited; stderr=" + (proc.stderr.read() if proc.stderr else ""))
        try:
            s = socket.create_connection(("127.0.0.1", port), 0.3)
            s.close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("listener never accepted; stderr=" + (proc.stderr.read() if proc.stderr else ""))


class Client:
    def __init__(self, port: int, tls: bool = True):
        self.port = port
        self.tls = tls
        self.cookie = None
        self.csrf = None

    def request(self, method, path, body=None, cookie=None, csrf=None, host=None, timeout=5):
        # Every TLS check rides the listener a browser reaches, with the
        # certificate replaced by an unverified context - judging the
        # certificate is its own test, not something every request should
        # repeat. tls=False is the other plane (ADR-0039), where there is
        # nothing to judge and the session cookie carries no Secure.
        if self.tls:
            conn = http.client.HTTPSConnection("127.0.0.1", self.port, timeout=timeout,
                                               context=ssl._create_unverified_context())
        else:
            conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        headers = {}
        if host:
            headers["Host"] = host
        who = cookie if cookie is not None else self.cookie
        if who:
            headers["Cookie"] = "v5s=" + who
        token = csrf if csrf is not None else self.csrf
        if token:
            headers["X-V5-CSRF"] = token
        if body is not None:
            headers["Content-Type"] = "application/json"
            body = json.dumps(body)
        conn.request(method, path, body=body, headers=headers)
        res = conn.getresponse()
        raw = res.read()
        headers_out = {k.lower(): v for k, v in res.getheaders()}
        conn.close()
        try:
            data = json.loads(raw) if raw else None
        except ValueError:
            data = raw.decode("utf-8", "replace")
        return res.status, data, headers_out


def main() -> int:
    binary = sys.argv[1] if len(sys.argv) > 1 else "/tmp/v5webd"
    root = Path(tempfile.mkdtemp(prefix="v5webd-test-"))
    try:
        write_venue(root)
        # The stub records its calls through the daemon's inherited environment;
        # the venue owns the file, the daemon never learns it exists.
        os.environ["V5NFT_LOG"] = str(root / "v5nft.calls")
        os.environ["V5QOS_LOG"] = str(root / "v5qos.calls")
        pw = "socket-test-secret"
        cred = root / "gui.passwd"
        write_cred(cred, pw)

        # 1. deny by default: a credential that cannot be provisioned means no
        #    listener at all, so an unauthenticated surface is not reachable.
        (root / "blocker").write_text("not a directory\n", encoding="utf-8")
        missing = root / "blocker" / "gui.passwd"
        sock2 = str(root / "unprov.sock")
        unprov_port = pick_port()
        unprov_http = pick_port()
        unprov = subprocess.Popen(base_args(binary, root, missing, sock2, unprov_port,
                                            http_port=unprov_http),
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(0.8)
        bound = True
        try:
            socket.create_connection(("127.0.0.1", unprov_port), 0.3).close()
        except OSError:
            bound = False
        http_bound = True
        try:
            socket.create_connection(("127.0.0.1", unprov_http), 0.3).close()
        except OSError:
            http_bound = False
        if unprov.poll() is None:
            unprov.send_signal(signal.SIGTERM)
            try:
                out, err = unprov.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                unprov.kill()
                out, err = "", ""
        else:
            out, err = unprov.stdout.read(), unprov.stderr.read()
        check(bound is False, "a daemon that cannot provision does not bind TCP",
              (out or "") + (err or ""))
        check(http_bound is False, "nor the redirect port: deny-by-default covers both",
              (out or "") + (err or ""))
        check(Path(sock2).exists() is False, "unprovisioned daemon unlinks its control socket on stop")

        # 1b. first run: an absent record is written from the image default and
        #     carries the change request, so the box is usable out of the box.
        fresh = root / "fresh.passwd"
        fresh_port = pick_port()
        fresh_proc = subprocess.Popen(base_args(binary, root, fresh, str(root / "fresh.sock"),
                                                fresh_port),
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        wait_for_port(fresh_port, fresh_proc)
        record = json.loads(fresh.read_text(encoding="utf-8"))
        check(record["schema"] == "v5.gui.credential.v1" and record["must_change"] == 1,
              "an absent record is provisioned as pending", str(record.get("schema")))
        check(record["algo"] == "pbkdf2-hmac-sha256" and record["iterations"] == 100000,
              "the provisioned record carries the decided KDF cost (A24: 100k = 1.47 s)")
        check(oct(fresh.stat().st_mode & 0o777) == "0o600", "the provisioned record is 0600")
        fresh_proc.send_signal(signal.SIGTERM)
        fresh_proc.wait(timeout=5)

        # 2. provisioned daemon
        sock = str(root / "webd.sock")
        port = pick_port()
        http_port = pick_port()
        proc = subprocess.Popen(base_args(binary, root, cred, sock, port, http_port=http_port),
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        wait_for_port(port, proc)
        wait_for_port(http_port, proc)
        c = Client(port)

        # 2a. The plane is TLS, and the certificate is the one it minted for
        #     itself: a pinned client verifies the name, the window and the suite.
        check((root / "gui.crt").is_file(), "the daemon minted its own certificate")
        check(oct((root / "gui.key").stat().st_mode & 0o777) == "0o600",
              "the private key is 0600")
        ctx = ssl.create_default_context(cafile=str(root / "gui.crt"))
        with socket.create_connection(("127.0.0.1", port), 5) as raw:
            with ctx.wrap_socket(raw, server_hostname="192.168.9.1") as tls:
                version = tls.version() or ""
                check(version in ("TLSv1.2", "TLSv1.3"),
                      "the handshake is TLS 1.2 or newer", version)
                suite = (tls.cipher() or ("",))[0]
                # TLS 1.3 spells it TLS_AES_256_GCM_SHA384, TLS 1.2
                # ECDHE-ECDSA-AES256-GCM-SHA384: the AEAD part is "GCM".
                check("GCM" in suite or "CHACHA20" in suite,
                      "the negotiated suite is AEAD", suite)
                peer = tls.getpeercert()
                ips = [v for k, v in peer.get("subjectAltName", ()) if k == "IP Address"]
                check("192.168.9.1" in ips and "127.0.0.1" in ips,
                      "the certificate covers the LAN address and the loopback", str(ips))
                check(peer.get("notAfter") == "Jan  1 00:00:00 2040 GMT",
                      "the validity window is fixed, not clock-dependent",
                      str(peer.get("notAfter")))

        # 2b. A client that speaks cleartext to this port gets no HTTP at all.
        with socket.create_connection(("127.0.0.1", port), 5) as raw:
            raw.sendall(b"GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
            raw.settimeout(3)
            try:
                reply = raw.recv(64)
            except OSError:
                reply = b""
        check(not reply.startswith(b"HTTP/"),
              "cleartext on the TLS port is refused, not answered", repr(reply[:24]))

        # 2c. The other way round (ADR-0029): the cleartext port answers exactly
        #     one thing - a 308 to this listener - and never a body.
        def plain(method, path, host=None):
            conn = http.client.HTTPConnection("127.0.0.1", http_port, timeout=5)
            conn.request(method, path, headers={"Host": host} if host else {})
            res = conn.getresponse()
            raw_body = res.read()
            hs = {k.lower(): v for k, v in res.getheaders()}
            conn.close()
            return res.status, raw_body, hs

        st, body, hs = plain("GET", "/")
        check(st == 308, "the cleartext port answers 308", str(st))
        check(hs.get("location") == "https://127.0.0.1:%d/" % port,
              "the 308 names the TLS listener", str(hs.get("location")))
        check(body == b"" and hs.get("content-length") == "0",
              "the 308 carries no body", repr(body[:40]))
        check("strict-transport-security" not in hs,
              "a cleartext answer carries no HSTS (a user agent ignores it there)")

        st, body, hs = plain("GET", "/healthz")
        check(st == 308 and body == b"", "healthz on the cleartext port redirects, it does not answer")
        st, body, hs = plain("POST", "/api/v1/session")
        check(st == 405 and hs.get("allow") == "GET, HEAD", "a POST there is 405 with Allow", str(st))
        st, body, hs = plain("GET", "/", host="evil.example")
        check(st == 421 and "location" not in hs, "a foreign Host there is 421", str(st))
        st, body, hs = plain("GET", "/", host="[fd00:9::1]")
        check(st == 308 and hs.get("location") == "https://[fd00:9::1]:%d/" % port,
              "an IPv6 literal Host is redirected with its brackets", str(hs.get("location")))
        st, body, hs = plain("GET", "/?q=1", host="127.0.0.1")
        check(hs.get("location", "").endswith("/?q=1"), "the query survives the redirect",
              str(hs.get("location")))

        st, data, hdrs = c.request("GET", "/")
        check(st == 200 and "text/html" in hdrs.get("content-type", ""), "index.html is served")
        check("frame-ancestors 'none'" in hdrs.get("content-security-policy", ""), "CSP is on the document")
        check(hdrs.get("x-content-type-options") == "nosniff", "nosniff is on the document")
        check(hdrs.get("strict-transport-security", "").startswith("max-age="),
              "a document answer carries HSTS")

        st, data, _ = c.request("GET", "/healthz")
        check(st == 200 and data.get("alive") is True and "facts" not in data,
              "healthz answers liveness and nothing else")

        st, data, _ = c.request("GET", "/api/v1/snapshot")
        check(st == 401 and data["error"]["code"] == "auth_required",
              "snapshot without a session is 401")

        st, data, _ = c.request("GET", "/api/v1/session")
        check(st == 401, "GET session without a session is 401")

        st, data, _ = c.request("POST", "/api/v1/session", {"password": "not-the-password"})
        check(st == 401 and data["error"]["code"] == "auth_failed", "a wrong password is 401")

        st, data, _ = c.request("POST", "/api/v1/session", {"token": "d" * 64})
        check(st == 400 and data["error"]["code"] == "bad_request",
              "the retired token field is not a credential any more", str(data))

        st, data, hdrs = c.request("POST", "/api/v1/session", {"password": pw})
        check(st == 200, "the right password logs in", str(data))
        check(data.get("must_change") is False and data.get("user") == "admin",
              "the sign-in answer names the account and its state", str(data))
        cookie = hdrs.get("set-cookie", "")
        check("HttpOnly" in cookie and "SameSite=Strict" in cookie,
              "the cookie is HttpOnly and SameSite=Strict")
        check("Secure" in cookie, "the cookie is Secure: it cannot ride a cleartext hop")
        c.cookie = cookie.split("v5s=")[1].split(";")[0]
        c.csrf = (data or {}).get("csrf")
        check(len(c.csrf or "") == 32, "login returns a csrf token")

        st, data, _ = c.request("GET", "/api/v1/snapshot")
        check(st == 200 and data["schema"] == "v5.web.snapshot.v1", "snapshot with a session is 200")
        check(data["state"]["doc"]["generation"] == 7, "snapshot carries the state generation")
        check(data["freshness"]["state"] == "ok", "a fresh state file reads ok")
        check(data["csrf"] == c.csrf, "snapshot repeats the csrf token for the page")
        rel = data.get("release") or {}
        check(rel.get("version") == "5.0.0-alpha.45.dev.5" and rel.get("git_sha") == "abcdef0"
              and rel.get("profile") == "prod" and rel.get("dirty") is False,
              "snapshot exposes firmware release identity", str(rel))

        st, wdata, _ = c.request("GET", "/api/v1/control/wifi")
        wlive = (wdata or {}).get("live") or {}
        check(st == 200 and wlive.get("psk_set") is True and wlive.get("guest_psk_set") is False,
              "control/wifi reports psk_set true for non-empty secret and false for empty file",
              str(wlive))

        st, data, _ = c.request("GET", "/api/v1/facts")
        check(st == 200 and "wifi.psk_hint" not in data["facts"],
              "a secret-shaped fact key never reaches the browser")
        check("network.converged" in data["facts"], "ordinary facts are rendered")

        st, data, _ = c.request("GET", "/api/v1/doc?src=state")
        check(st == 200 and data["ok"] is True and data["doc"]["schema"] == "v5.state.v1",
              "the raw document view passes the producer's JSON through")

        st, data, _ = c.request("GET", "/api/v1/config")
        check(st == 200 and data["consumed_by_daemon"] is False,
              "the settings view says nobody consumes the user document yet")
        check(all(k["writable"] is False for k in data["keys"]), "no key claims to be writable")

        st, data, _ = c.request("POST", "/api/v1/config", {"path": "lan.ip", "value": "1.2.3.4"})
        check(st == 409 and data["error"]["code"] == "not_consumed",
              "a settings write is refused with its reason")

        st, data, _ = c.request("GET", "/api/v1/logs")
        check(st == 200 and "v5.log" in data["files"], "the log page lists the log directory")
        st, data, _ = c.request("GET", "/api/v1/logs?file=../../etc/passwd")
        check(st == 404, "a log path outside the whitelist is 404")
        st, data, _ = c.request("GET", "/api/v1/logs?file=v5.log&n=3")
        check(st == 200 and len(data["lines"]) == 3, "a log tail is bounded and served")

        st, data, _ = c.request("POST", "/api/v1/render", {"generation": 7, "t_client_ms": 123})
        check(st == 204, "the render beacon is accepted")
        lag = (root / "logs" / "lag_audit.tsv").read_text(encoding="utf-8").splitlines()
        check(len(lag) == 1 and lag[0].split("\t")[1] == "7", "the lag ledger keeps the generation")

        st, data, _ = c.request("POST", "/api/v1/services/v5state/restart", csrf="")
        check(st == 403, "a mutation without the csrf header is 403")
        st, data, _ = c.request("POST", "/api/v1/services/v5state/stop")
        check(st == 403 and data["error"]["code"] == "core_unit",
              "the GUI refuses to stop the plane's own supervisor path")
        st, data, _ = c.request("POST", "/api/v1/services/nosuch/restart")
        check(st == 404, "an unknown unit is 404")
        st, data, _ = c.request("POST", "/api/v1/services/dnsmasq/restart")
        check(st == 502, "a unit with no supervisor answers 502, not a fake ok")

        st, data, _ = c.request("GET", "/", host="evil.example")
        check(st == 421, "a foreign Host header is refused (DNS rebinding")
        st, data, _ = c.request("GET", "/../etc/passwd")
        check(st == 400, "a traversal path is refused before it reaches the filesystem", str(st))
        st, data, _ = c.request("PUT", "/api/v1/snapshot")
        check(st == 405, "an unsupported method is 405")

        # stale and unknown rendering
        old = time.time() - 30
        os.utime(root / "state.json", (old, old))
        st, data, _ = c.request("GET", "/api/v1/snapshot")
        check(data["freshness"]["state"] == "stale", "an old state file reads stale, not ok")
        (root / "state.json").unlink()
        st, data, _ = c.request("GET", "/api/v1/snapshot")
        check(data["freshness"]["state"] == "unknown" and data["state"]["doc"] is None,
              "a missing state file reads unknown, never green")

        # SIGHUP reloads the credential and drops sessions
        proc.send_signal(signal.SIGHUP)
        time.sleep(0.3)
        st, data, _ = c.request("GET", "/api/v1/snapshot")
        check(st == 401, "SIGHUP drops every session")

        # the image default: a session that may only set a password. The record
        # is replaced behind the daemon's back, which is what an operator's
        # --reset-password does over SSH.
        later = "Admiral-Buttercup-9"
        write_cred(cred, "first-run-secret", must_change=1)
        c.cookie = None
        c.csrf = None
        st, data, hdrs = c.request("POST", "/api/v1/session", {"password": "first-run-secret"})
        check(st == 200 and data.get("must_change") is True,
              "a pending record signs in and says so", str(data))
        c.cookie = hdrs.get("set-cookie", "v5s=").split("v5s=")[1].split(";")[0]
        c.csrf = (data or {}).get("csrf")
        st, data, _ = c.request("GET", "/api/v1/snapshot")
        check(st == 403 and data["error"]["code"] == "password_change_required",
              "the image default reads no device fact", str(data))
        st, data, _ = c.request("GET", "/api/v1/session")
        check(st == 200 and data.get("must_change") is True and len(data.get("csrf") or "") == 32,
              "the pending session can still ask for its own csrf", str(data))
        st, data, _ = c.request("POST", "/api/v1/password",
                                {"current": "wrong-current-one", "new": later})
        check(st == 403 and data["error"]["code"] == "wrong_password",
              "a wrong current password refuses the change", str(data))
        st, data, _ = c.request("POST", "/api/v1/password",
                                {"current": "first-run-secret", "new": "short"})
        check(st == 400 and data["error"]["code"] == "weak_password",
              "a weak new password is refused", str(data))
        st, data, _ = c.request("POST", "/api/v1/password",
                                {"current": "first-run-secret", "new": later})
        check(st == 204, "the change is accepted", str(data))
        saved = json.loads(cred.read_text(encoding="utf-8"))
        check(saved["must_change"] == 0, "the stored record no longer asks for a change")
        check(verifies(saved, later), "a second implementation verifies the stored hash")
        check(not verifies(saved, "first-run-secret"), "the image default no longer verifies")
        st, data, _ = c.request("GET", "/api/v1/snapshot")
        check(st == 200, "the same session reads data once the password is set", str(data))

        # 2h. Forwards: the one page that writes. The daemon stages the
        #     operator's document, has v5nft judge it, installs it 0600, and
        #     applies it in the same call - "saved" and "in force" are one
        #     answer, and a refusal changes nothing.
        st, data, _ = c.request("GET", "/api/v1/forwards")
        check(st == 200 and data.get("editable") is True, "the forwards overlay is editable",
              str(data))
        check(data.get("present") is False, "a fresh venue carries no overlay")

        good = {"schema": "v5.portmap.v1",
                "forwards": [{"proto": "tcp", "listen_port": 8081,
                              "to_host": "192.168.9.50", "to_port": 80, "name": "nas"}]}
        st, data, _ = c.request("POST", "/api/v1/forwards", good)
        check(st == 200 and data.get("applied") is True, "a valid overlay is applied", str(data))
        saved = root / "portmap.json"
        check(saved.is_file() and oct(saved.stat().st_mode & 0o777) == "0o600",
              "the overlay lands 0600")
        check(json.loads(saved.read_text(encoding="utf-8"))["forwards"][0]["listen_port"] == 8081,
              "the installed overlay is the document that was sent")
        calls = (root / "v5nft.calls").read_text(encoding="utf-8").splitlines()
        check(any(c.startswith("check ") and ".stage" in c for c in calls),
              "the staged document is judged before it is installed", str(calls[-3:]))
        check(any(c.startswith("apply ") and str(saved) in c for c in calls),
              "the same call then applies the installed overlay", str(calls[-3:]))
        check(calls[-1].startswith("status ") and str(saved) in calls[-1],
              "and then reads the running ruleset back (ADR-0030's verify)", str(calls[-1:]))

        bad = {"schema": "v5.portmap.v1",
               "forwards": [{"proto": "tcp", "listen_port": 9000, "to_host": "8.8.8.8"}]}
        st, data, _ = c.request("POST", "/api/v1/forwards", bad)
        check(st == 400 and data["error"]["code"] == "invalid",
              "a refused document is 400 invalid", str(data))
        check("outside every lan zone" in data["error"]["message"],
              "the refusal quotes the validator's own words", str(data))
        check(json.loads(saved.read_text(encoding="utf-8"))["forwards"][0]["to_host"]
              == "192.168.9.50", "a refusal leaves the installed overlay alone")
        check(not (root / "portmap.json.stage").exists(), "the staged file is removed on refusal")

        st, data, _ = c.request("POST", "/api/v1/forwards", good, csrf="")
        check(st == 403 and data["error"]["code"] == "csrf",
              "the overlay needs the csrf token", str(data))

        st, data, _ = c.request("POST", "/api/v1/forwards", {"schema": "x" * 40000})
        check(st == 413, "an oversized document is refused before it reaches the disk", str(st))

        fail = {"schema": "v5.portmap.v1", "applyfail": True,
                "forwards": [{"proto": "tcp", "listen_port": 8082,
                              "to_host": "192.168.9.51"}]}
        st, data, _ = c.request("POST", "/api/v1/forwards", fail)
        check(st == 502 and data.get("ok") is False and data.get("reverted") is True,
              "an apply that fails is 502 reverted, not 500 (ADR-0030)", str(data))
        check("apply refused" in data.get("reason", ""),
              "the failure carries the applier's own words", str(data))
        check(json.loads(saved.read_text(encoding="utf-8"))["forwards"][0]["listen_port"] == 8081,
              "a failed apply puts the previous document back, applied again")


        # 2i. QoS: the sixth control domain, and the first whose live read is a
        #     file the owner writes (/run/v5/qos.json) rather than a fact - a
        #     fact value is 192 B and a per-device verdict is not.
        st, data, _ = c.request("GET", "/api/v1/control")
        names = [d.get("name") for d in (data or {}).get("domains", [])]
        check(st == 200 and "qos" in names, "the control list offers the qos domain", str(names))
        st, data, _ = c.request("GET", "/api/v1/control/qos")
        check(st == 200 and (data.get("data") or {}).get("schema") == "v5.qos.v1",
              "the qos view starts from the image's document", str(data))
        check((data.get("live") or {}).get("state") is None,
              "a box that has not run a pass has no verdict, not a fake one", str(data.get("live")))
        qosdoc = {"schema": "v5.qos.v1", "enabled": True, "mode": "aggregate",
                  "uplink": "auto", "stage": "ifb0", "upload_kbit": 20000,
                  "download_kbit": 100000, "wan_devices": ["wwan0", "eth1"]}
        st, data, _ = c.request("POST", "/api/v1/control/qos",
                                {"schema": "v5.control.v1", "version": 1, "data": qosdoc})
        check(st == 200 and data.get("applied") is True, "a valid qos document applies", str(data))
        saved = root / "qos.json"
        check(saved.is_file() and oct(saved.stat().st_mode & 0o777) == "0o600",
              "the operator's shaping document lands 0600")
        check(json.loads(saved.read_text(encoding="utf-8"))["upload_kbit"] == 20000,
              "the installed document is the one that was sent")
        calls = (root / "v5qos.calls").read_text(encoding="utf-8").splitlines()
        check(any(c.startswith("check ") and ".stage" in c for c in calls),
              "the staged document is judged by v5qos before it is installed", str(calls[-3:]))
        check(any(c.startswith("apply ") and str(saved) in c for c in calls),
              "the owner applies one pass against the installed document", str(calls[-3:]))
        devs = [(d.get("dev"), d.get("state")) for d in (data.get("verify") or {}).get("devices", [])]
        check(("wwan0", "shaped") in devs and ("ifb0", "shaped") in devs,
              "the answer carries the owner's read-back", str(devs))
        st, data, _ = c.request("GET", "/api/v1/control/qos")
        live = (data.get("live") or {})
        check(live.get("state_age_ms", -1) >= 0 and (live.get("state") or {}).get("ok") is True,
              "the view reads the daemon's own file, with its age", str(live))
        badq = dict(qosdoc, bogus=True)
        st, data, _ = c.request("POST", "/api/v1/control/qos",
                                {"schema": "v5.control.v1", "version": 1, "data": badq})
        check(st == 400 and data["error"]["code"] == "invalid"
              and "bogus" in data["error"]["message"],
              "a refused document is 400 with the owner's words", str(data))
        failq = dict(qosdoc, applyfail=True)
        st, data, _ = c.request("POST", "/api/v1/control/qos",
                                {"schema": "v5.control.v1", "version": 1, "data": failq})
        check(st == 502 and data.get("ok") is False and data.get("reverted") is True,
              "a pass the kernel does not match is 502 reverted", str(data))
        check("ifb0" in data.get("reason", "") and "no-device" in data.get("reason", ""),
              "the revert names the device and its verdict", str(data))
        st, data, _ = c.request("POST", "/api/v1/control/qos",
                                {"schema": "v5.control.v1", "version": 1, "data": qosdoc}, csrf="")
        check(st == 403 and data["error"]["code"] == "csrf",
              "the shaping document needs the csrf token", str(data))
        st, data, _ = c.request("DELETE", "/api/v1/control/qos")
        check(st == 200 and data.get("applied") is True and not (root / "qos.json").exists(),
              "a reset removes the operator's copy and applies the default", str(data))
        st, data, _ = c.request("POST", "/api/v1/session", {"password": "first-run-secret"})
        check(st == 401, "the retired default cannot sign in again", str(data))

        # 2j waits for the product's own timers - a five-second touch, a six-second
        # applier - so the loop tier runs the suite without it (--skip-realtime)
        # and the contracts tier runs the whole suite (test-discipline R3).
        def realtime_part() -> None:
            # 2j. ADR-0034: a slow applier is a forked job, and the loop keeps
            #     serving while it runs. The audit's A22 shape - one control POST
            #     pinning every connection - must be gone: a session read
            #     completes during the apply, a second write to the same domain
            #     is refused with a named status, and the parked POST still gets
            #     the same one-answer contract when the engine lands.
            slow = root / "v5nft-slow"
            slow.write_text("#!/bin/sh\ncase \"$1\" in apply) sleep 6;; esac\n"
                            + V5NFT_STUB.split("\n", 1)[1], encoding="utf-8", newline="\n")
            slow.chmod(0o755)
            slow_root = root / "slow"
            slow_root.mkdir()
            slow_cred = slow_root / "gui.passwd"
            write_cred(slow_cred, pw)
            slow_port = pick_port()
            slow_args = base_args(binary, root, slow_cred, str(root / "slow.sock"), slow_port)
            for i in range(len(slow_args) - 1):
                if slow_args[i] == "--v5nft":
                    slow_args[i + 1] = str(slow)
                elif slow_args[i] == "--portmap":
                    slow_args[i + 1] = str(slow_root / "portmap.json")
            slow_args += ["--serve-touch", str(slow_root / "web.serve")]
            slowp = subprocess.Popen(slow_args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                     text=True)
            wait_for_port(slow_port, slowp)
            # the serve-liveness file: created at start, advanced by the loop
            serve_file = slow_root / "web.serve"
            check(serve_file.exists(), "the serve-liveness file exists once the loop turns")
            mtime0 = serve_file.stat().st_mtime if serve_file.exists() else 0
            time.sleep(6.5)  # v5t: clock-ok the serve loop's own five-second touch, being watched
            mtime1 = serve_file.stat().st_mtime if serve_file.exists() else 0
            check(mtime1 > mtime0, "and the poll loop keeps touching it (web.serve, ADR-0034)",
                  "%.3f -> %.3f" % (mtime0, mtime1))
            sc = Client(slow_port)
            st, data, hdrs = sc.request("POST", "/api/v1/session", {"password": pw})
            sc.cookie = hdrs.get("set-cookie", "v5s=").split("v5s=")[1].split(";")[0]
            sc.csrf = (data or {}).get("csrf")

            import threading
            parked = {}

            def write_overlay():
                try:
                    parked["res"] = sc.request("POST", "/api/v1/forwards", good, timeout=30)
                except Exception as exc:  # reported below as a missing answer
                    parked["err"] = str(exc)

            # Monotonic clock: the wall clock can step (NTP) mid-window and has
            # measured a 6 s stub sleep as 5.6 s, which is unprovable, not fast.
            t0 = time.monotonic()
            th = threading.Thread(target=write_overlay)
            th.start()
            time.sleep(1.0)  # the job is now inside the slow apply
            t1 = time.monotonic()
            st, data, _ = sc.request("GET", "/api/v1/session")
            served_during = time.monotonic() - t1
            check(st == 200, "a session read completes while the engine applies (ADR-0034)",
                  str(st))
            check(served_during < 2.0,
                  "and it is served in under 2 s, not behind the applier",
                  "%.2f s" % served_during)
            st, data, _ = sc.request("POST", "/api/v1/forwards", good)
            check(st == 409 and (data or {}).get("error", {}).get("code") == "busy",
                  "a second write to a busy domain is 409 busy, not a queue", str(data))
            th.join(timeout=30)
            res = parked.get("res")
            check(res is not None, "the parked write answered", str(parked.get("err")))
            if res is not None:
                st, data, _ = res
                check(st == 200 and data.get("applied") is True,
                      "the parked write lands with the same one-answer contract", str(data))
            check(time.monotonic() - t0 >= 6.0, "the answer really waited for the engine",
                  "%.1f s" % (time.monotonic() - t0))
            slowp.send_signal(signal.SIGTERM)
            try:
                slowp.wait(timeout=5)
            except subprocess.TimeoutExpired:
                slowp.kill()

        if not SKIP_REALTIME:
            realtime_part()

        # 2k. ADR-0039: the image's default plane is cleartext, and TLS is the
        #     opt-in mode. The same daemon, started the way the image starts it
        #     (no --tls), serves the whole app on its port: no certificate is
        #     minted or watched, no HSTS is promised, the session cookie keeps
        #     HttpOnly and SameSite and loses Secure, and the fact the dev tools
        #     read says http - because a guard that infers the mode from a
        #     failed TLS open would call a served plane "broken".
        plain_root = root / "plain"
        plain_root.mkdir()
        plain_cred = plain_root / "gui.passwd"
        write_cred(plain_cred, pw)
        state_path = str(plain_root / "state.sock")
        state_lines: list[str] = []
        state_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        state_srv.bind(state_path)
        state_srv.listen(16)
        state_srv.settimeout(0.2)
        state_done = threading.Event()

        def state_serve() -> None:
            # The venue's state bus: one SET line per connection, answered OK.
            while not state_done.is_set():
                try:
                    conn, _ = state_srv.accept()
                except OSError:
                    continue
                with conn:
                    conn.settimeout(1.0)
                    try:
                        data = conn.recv(512)
                    except OSError:
                        data = b""
                    for line in (data or b"").splitlines():
                        state_lines.append(line.decode("utf-8", "replace"))
                    try:
                        conn.sendall(b"OK\\n")
                    except OSError:
                        pass

        threading.Thread(target=state_serve, daemon=True).start()

        plain_port = pick_port()
        plain_args = base_args(binary, root, plain_cred, str(plain_root / "webd.sock"),
                               plain_port, tls="off", state_sock=state_path)
        for i in range(len(plain_args) - 1):
            if plain_args[i] == "--cert":
                plain_args[i + 1] = str(plain_root / "gui.crt")
            elif plain_args[i] == "--key":
                plain_args[i + 1] = str(plain_root / "gui.key")
        plain_args += ["--serve-touch", str(plain_root / "web.serve")]
        plainp = subprocess.Popen(plain_args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True)
        wait_for_port(plain_port, plainp)
        check(not (plain_root / "gui.crt").exists() and not (plain_root / "gui.key").exists(),
              "the cleartext plane mints no certificate and keeps no key")

        pc = Client(plain_port, tls=False)
        st, data, hdrs = pc.request("GET", "/")
        check(st == 200 and "text/html" in hdrs.get("content-type", ""),
              "the default plane serves the bundle over cleartext", str(st))
        check("strict-transport-security" not in hdrs,
              "a cleartext answer promises no HSTS")
        check("frame-ancestors 'none'" in hdrs.get("content-security-policy", ""),
              "CSP still rides the cleartext answer")
        st, data, _ = pc.request("GET", "/healthz")
        check(st == 200 and data.get("alive") is True, "healthz answers on the cleartext plane")
        st, data, hdrs = pc.request("POST", "/api/v1/session", {"password": pw})
        check(st == 200, "sign-in works over cleartext", str(data))
        cookie = hdrs.get("set-cookie", "")
        check("HttpOnly" in cookie and "SameSite=Strict" in cookie,
              "the cleartext cookie keeps HttpOnly and SameSite=Strict", cookie)
        check("Secure" not in cookie,
              "and drops Secure, which would strand it on a cleartext hop", cookie)
        if "v5s=" in cookie:
            pc.cookie = cookie.split("v5s=")[1].split(";")[0]
        pc.csrf = (data or {}).get("csrf")
        st, data, _ = pc.request("GET", "/api/v1/snapshot")
        check(st == 200 and data["schema"] == "v5.web.snapshot.v1",
              "and the session reads the snapshot on the cleartext plane", str(st))

        deadline = time.time() + 3.0
        while time.time() < deadline and not any(
                "SET web.transport=http" in l for l in state_lines):
            time.sleep(0.1)
        check(any("SET web.transport=http" in l for l in state_lines),
              "the daemon publishes web.transport=http", str(state_lines[-4:]))
        check(any("SET web.redirect=0" in l for l in state_lines),
              "and no redirect port claims 80 in this mode", str(state_lines[-4:]))

        # The other half of the contract: a redirect port in cleartext mode is
        # refused outright. Ignoring it would leave an operator believing 80
        # redirects while 80 is the plane.
        st_args = base_args(binary, root, plain_cred, str(plain_root / "bad.sock"),
                            pick_port(), http_port=pick_port(), tls="off")
        bad = subprocess.run(st_args, capture_output=True, text=True, timeout=30)
        check(bad.returncode == 2 and "--tls on" in (bad.stderr or ""),
              "a redirect port without --tls on is refused, not ignored",
              (bad.stderr or "").strip()[:160])

        state_done.set()
        state_srv.close()
        plainp.send_signal(signal.SIGTERM)
        try:
            plainp.wait(timeout=5)
        except subprocess.TimeoutExpired:
            plainp.kill()

        # graceful shutdown unlinks the control socket
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        check(not Path(sock).exists(), "a clean stop unlinks the control socket")
        return 0 if not FAILS else 1
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
