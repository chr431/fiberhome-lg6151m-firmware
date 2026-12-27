#!/usr/bin/env python3
"""Enforce V6 security baseline rules (ADR-0064 and ADR-0068).

Checks:
1. No baked shadow file carries a root password hash (ADR-0064 decision 4),
   and default config/uci-defaults keep root password unset/locked until
   first-boot setup runs.
2. Default uhttpd/lg6151m security config keeps forced HTTPS disabled
   (force_https='0', no listen_https, redirect_https='0'); any config enabling
   force_https='1' must specify cert and key paths; HSTS max-age=600 (ADR-0068).
3. No hard-coded public DNS resolver literals (223.5.5.5, 119.29.29.29,
   8.8.8.8, 8.8.4.4, 1.1.1.1, 1.0.0.1, 9.9.9.9, 114.114.114.114) appear in
   openwrt/feed/.
4. Dropbear keeps PasswordAuth=off and RootPasswordAuth=off; USB OOB zone
   admits only SSH (22/tcp) and ICMP (no 80/443/53), and WAN admits no 80/443/22/53.
5. Cleartext HTTP login notice is present in both the first-boot setup CGI and
   the LuCI login plugin; session cookies / HSTS are never emitted constantly for HTTP.
6. When openwrt/feed/luci-app-lg6151m ACL exists, refuse any unauthenticated
   section or any method outside ADR-0064 decision 6's 16 allowlisted methods.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT  # noqa: E402

PUBLIC_RESOLVERS = (
    "223.5.5.5",
    "119.29.29.29",
    "8.8.8.8",
    "8.8.4.4",
    "1.1.1.1",
    "1.0.0.1",
    "9.9.9.9",
    "114.114.114.114",
)
PUBLIC_RESOLVER_RE = re.compile(
    r"(?<![0-9.])(?:" + "|".join(re.escape(ip) for ip in PUBLIC_RESOLVERS) + r")(?![0-9.])"
)

ALLOWED_READ_METHODS = {
    "slot_status",
    "thermal_fan",
    "modem_status",
    "upgrade_status",
    "modem_cells",
    "modem_config_get",
    "sms_list",
    "usb_status",
    "offload_status",
    "speedtest_client_info",
}
ALLOWED_WRITE_METHODS = {
    "slot_commit",
    "slot_rollback",
    "modem_redial",
    "modem_config_set",
    "modem_reattach",
    "sms_send",
    "sms_delete",
    "usb_mode_set",
    "offload_set",
    "speedtest_start",
    "speedtest_stop",
}

SECURE_CONTEXT_API_RE = re.compile(
    r"\b(?:"
    r"navigator\.clipboard|crypto\.subtle|navigator\.serviceWorker|navigator\.credentials"
    r"|window\.Notification|new\s+Notification|navigator\.geolocation|navigator\.mediaDevices"
    r"|navigator\.bluetooth|navigator\.usb|navigator\.hid|navigator\.serial"
    r"|showOpenFilePicker|showSaveFilePicker|isSecureContext"
    r")\b"
)

SCAN_EXTS = {".sh", ".uc", ".js", ".lua", ".json", ".conf", ".init", ".defaults", ""}


def _strip_comments(text: str, suffix: str) -> str:
    if suffix in {".uc", ".js"}:
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        return "\n".join(re.sub(r"//.*", "", ln) for ln in text.splitlines())
    return "\n".join(
        "" if ln.lstrip().startswith("#") else ln
        for ln in text.splitlines()
    )


def check_feed_public_dns(feed_dir: Path, root: Path) -> list[str]:
    findings: list[str] = []
    if not feed_dir.is_dir():
        return findings
    for p in sorted(feed_dir.rglob("*")):
        if not p.is_file():
            continue
        if p.suffix.lower() in {".png", ".svg", ".css", ".po", ".md"}:
            continue
        try:
            raw = p.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        cleaned = _strip_comments(raw, p.suffix.lower())
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            m = PUBLIC_RESOLVER_RE.search(line)
            if m:
                rel = p.relative_to(root).as_posix()
                findings.append(f"{rel}:{lineno}: forbidden public resolver literal '{m.group(0)}' (ADR-0064 decision 7)")
    return findings


def check_baked_shadow_and_defaults(feed_dir: Path, root: Path) -> list[str]:
    findings: list[str] = []
    for p in sorted(feed_dir.rglob("shadow")):
        if not p.is_file():
            continue
        for lineno, line in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            parts = line.split(":")
            if parts[0] == "root" and len(parts) >= 2:
                pw = parts[1]
                if pw and not pw.startswith(("!", "*")):
                    rel = p.relative_to(root).as_posix()
                    findings.append(f"{rel}:{lineno}: root ships with non-empty password hash (ADR-0064 decision 4)")

    base_files = feed_dir / "lg6151m-base-files" / "files"
    if base_files.is_dir():
        defaults = base_files / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        if not defaults.is_file():
            findings.append("openwrt/feed/lg6151m-base-files: missing 10-lg6151m-defaults")
        else:
            text = defaults.read_text(encoding="utf-8", errors="replace")
            if "PasswordAuth='off'" not in text or "RootPasswordAuth='off'" not in text:
                findings.append("10-lg6151m-defaults: dropbear must set PasswordAuth='off' and RootPasswordAuth='off'")
            for radio in ("radio0", "radio1"):
                if f"set wireless.{radio}.disabled='1'" not in text:
                    findings.append(f"10-lg6151m-defaults: {radio} must be disabled before first-boot claim")
            for match in re.finditer(r"set wireless\.[A-Za-z0-9_]+\.key='([^']*)'", text):
                value = match.group(1)
                if value and "$" not in value:
                    findings.append("10-lg6151m-defaults: hard-coded Wi-Fi passphrase (use a per-device random key)")
            if "del uhttpd.main.listen_https" not in text or "uhttpd.main.redirect_https='0'" not in text:
                findings.append("10-lg6151m-defaults: default uhttpd must disable listen_https and redirect_https='0'")
            if "firewall.zone_usb" not in text or "firewall.allow_usb_ssh" not in text:
                findings.append("10-lg6151m-defaults: missing restricted USB OOB firewall zone")
            if re.search(r"firewall\.allow_usb.*\.(?:dest_port).*(?:'80'|'443'|'53')", text):
                findings.append("10-lg6151m-defaults: USB OOB zone must not admit HTTP/HTTPS/DNS (ADR-0064 decision 5)")
            if re.search(r"firewall\..*wan.*(?:dest_port).*(?:'80'|'443'|'22'|'53')", text, re.I):
                findings.append("10-lg6151m-defaults: WAN must not admit management ports 80/443/22/53")

        firstboot_init = base_files / "etc" / "init.d" / "lg6151m_firstboot"
        if not firstboot_init.is_file():
            findings.append("openwrt/feed/lg6151m-base-files: missing early lg6151m_firstboot init")
        else:
            init_text = firstboot_init.read_text(encoding="utf-8", errors="replace")
            start = re.search(r"^START=(\d+)\s*$", init_text, re.M)
            if not start or int(start.group(1)) >= 20:
                findings.append("lg6151m_firstboot: must start before S20network (START < 20)")

        uci_cfg = base_files / "etc" / "config" / "lg6151m"
        if not uci_cfg.is_file():
            findings.append("openwrt/feed/lg6151m-base-files: missing etc/config/lg6151m")
        else:
            cfg_text = uci_cfg.read_text(encoding="utf-8", errors="replace")
            m_force = re.search(r"option\s+force_https\s+'([^']*)'", cfg_text)
            if not m_force or m_force.group(1) != "0":
                findings.append("etc/config/lg6151m: default force_https must be '0' (ADR-0064 decision 1)")
            if "option hsts_max_age '600'" not in cfg_text:
                findings.append("etc/config/lg6151m: hsts_max_age must be '600' (ADR-0068)")

        # Reject any forced-HTTPS config file in feed that enables TLS without cert/key.
        for cfg in sorted(feed_dir.rglob("*")):
            if not cfg.is_file() or cfg.suffix in {".py", ".md"}:
                continue
            ctext = cfg.read_text(encoding="utf-8", errors="replace")
            if re.search(r"option\s+force_https\s+'1'", ctext):
                has_cert = bool(re.search(r"option\s+cert\s+'[^']+'", ctext))
                has_key = bool(re.search(r"option\s+key\s+'[^']+'", ctext))
                if not (has_cert and has_key):
                    rel = cfg.relative_to(root).as_posix()
                    findings.append(f"{rel}: forced-HTTPS enabled without certificate and key")
            if cfg.name == "uhttpd" or cfg.name.startswith("uhttpd."):
                if re.search(r"^\s*list\s+listen_https\b", ctext, re.M):
                    rel = cfg.relative_to(root).as_posix()
                    findings.append(f"{rel}: default uhttpd config must not enable listen_https")

        # Verify cleartext notice & transport-dependent cookie/HSTS rules.
        firstboot_cgi = base_files / "www" / "cgi-bin" / "lg6151m-firstboot"
        login_plugin = base_files / "usr" / "share" / "ucode" / "luci" / "plugins" / "auth" / "login" / "00000000000000000000000000006151.uc"
        for label, path in (("lg6151m-firstboot", firstboot_cgi), ("login notice plugin", login_plugin)):
            if not path.is_file():
                findings.append(f"openwrt/feed/lg6151m-base-files: missing {label}")
            else:
                txt = path.read_text(encoding="utf-8", errors="replace")
                if "unencrypted" not in txt.lower() or "https" not in txt.lower():
                    findings.append(f"{label}: missing cleartext HTTP notice (ADR-0064 decision 9)")

        if login_plugin.is_file():
            lp_txt = login_plugin.read_text(encoding="utf-8", errors="replace")
            if "Strict-Transport-Security" in lp_txt:
                if "is_https" not in lp_txt or "max-age=600" not in lp_txt:
                    findings.append("login notice plugin: HSTS must be gated on HTTPS and use max-age=600")

        # Refuse constant Secure cookie or un-gated HSTS in any LuCI/base-files source.
        for code in sorted(feed_dir.rglob("*")):
            if not code.is_file() or code.suffix not in {".uc", ".js", ".lua"}:
                continue
            ctxt = code.read_text(encoding="utf-8", errors="replace")
            if "Set-Cookie" in ctxt and re.search(r";\s*Secure\b", ctxt, re.I) and "HTTPS" not in ctxt:
                rel = code.relative_to(root).as_posix()
                findings.append(f"{rel}: constant Secure session cookie breaks HTTP default (ADR-0064 decision 8)")
            if "Strict-Transport-Security" in ctxt:
                if code.name == "redirect308.uc":
                    rel = code.relative_to(root).as_posix()
                    findings.append(f"{rel}: cleartext port-80 redirect must not emit Strict-Transport-Security (RFC 6797)")
                elif "HTTPS" not in ctxt:
                    rel = code.relative_to(root).as_posix()
                    findings.append(f"{rel}: Strict-Transport-Security emitted without HTTPS guard (ADR-0064 decision 8)")

    return findings


def check_luci_acl(feed_dir: Path, root: Path) -> list[str]:
    findings: list[str] = []
    acl_path = feed_dir / "luci-app-lg6151m" / "root" / "usr" / "share" / "rpcd" / "acl.d" / "luci-app-lg6151m.json"
    if not acl_path.is_file():
        return findings
    rel = acl_path.relative_to(root).as_posix()
    try:
        data = json.loads(acl_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        return [f"{rel}: invalid JSON: {exc}"]

    if "unauthenticated" in data:
        findings.append(f"{rel}: 'unauthenticated' ACL section is forbidden (ADR-0064 decision 6)")

    for role, cfg in data.items():
        if not isinstance(cfg, dict):
            continue
        if role == "unauthenticated":
            findings.append(f"{rel}: unauthenticated role forbidden")
        for access_kind, allowed_set in (("read", ALLOWED_READ_METHODS), ("write", ALLOWED_WRITE_METHODS)):
            section = cfg.get(access_kind, {})
            if not isinstance(section, dict):
                continue
            ubus = section.get("ubus", {})
            if not isinstance(ubus, dict):
                continue
            for obj, methods in ubus.items():
                if obj != "luci.lg6151m":
                    continue
                if not isinstance(methods, list):
                    findings.append(f"{rel}: {role}.{access_kind}.ubus['luci.lg6151m'] must be a list")
                    continue
                extra = sorted(set(methods) - allowed_set)
                if extra:
                    findings.append(
                        f"{rel}: {role}.{access_kind} exposes disallowed luci.lg6151m methods: {', '.join(extra)}"
                    )
    return findings


def check_luci_views_no_secure_context_api(feed_dir: Path, root: Path) -> list[str]:
    findings: list[str] = []
    htdocs = feed_dir / "luci-app-lg6151m" / "htdocs"
    if not htdocs.is_dir():
        return findings
    for p in sorted(htdocs.rglob("*.js")):
        rel = p.relative_to(root).as_posix()
        cleaned = _strip_comments(p.read_text(encoding="utf-8", errors="replace"), ".js")
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            m = SECURE_CONTEXT_API_RE.search(line)
            if m:
                findings.append(f"{rel}:{lineno}: secure-context-only Web API '{m.group(0)}' breaks HTTP default (ADR-0064 decision 8)")
    return findings


def check_tree(root: Path) -> list[str]:
    feed_dir = root / "openwrt" / "feed"
    findings: list[str] = []
    findings.extend(check_feed_public_dns(feed_dir, root))
    findings.extend(check_baked_shadow_and_defaults(feed_dir, root))
    findings.extend(check_luci_acl(feed_dir, root))
    findings.extend(check_luci_views_no_secure_context_api(feed_dir, root))
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    findings = check_tree(args.root)
    if findings:
        for item in findings[:30]:
            sys.stderr.write(f"v6_security_check: FAIL: {item}\n")
        if len(findings) > 30:
            sys.stderr.write(f"v6_security_check: ... and {len(findings) - 30} more\n")
        return 1
    print("v6_security_check: OK (ADR-0064 baseline, no public DNS literals, ACL/TLS/cookie rules)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
