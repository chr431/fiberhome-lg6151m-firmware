#!/usr/bin/env python3
"""stock_web.py - read-only host route discovery and vendor/V5 HTTP UI probe.

Used by `stocktrip.py` (and directly by an operator) to:
1. Discover which IP address the vendor RP0103 firmware answered on (its DHCP
   gateway is read from the host route table, never guessed from `/data/config`).
2. Distinguish V5 (`/api/v1`, `v5-`) from vendor RP0103 (`login.html`, `fhrom`).

Exit codes: 0 ok; 2 CLI usage error; 3 no candidate HTTP UI answered.
"""
from __future__ import annotations

import argparse
import json
import os
import socket
import struct
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

DEFAULT_STOCK_HOST = "192.168.8.1"


# ---------------------------------------------------------------- host routes & discovery
def ipv4(text: str) -> int:
    return struct.unpack("!I", socket.inet_aton(text.strip()))[0]


def mask(prefix: int) -> int:
    return (0xFFFFFFFF << (32 - prefix)) & 0xFFFFFFFF


def route(prefix_text: str) -> tuple[int, int]:
    """Prefix length and network number of '192.168.9.0/24'."""
    net, _, length = prefix_text.strip().partition("/")
    bits = int(length or "32")
    if not 0 <= bits <= 32:
        raise ValueError("not a prefix: %r" % prefix_text)
    return bits, ipv4(net) & mask(bits)


def hex_text(text: str) -> str:
    """A /proc/net/route address: reversed byte-order hex to dotted IPv4."""
    return socket.inet_ntoa(struct.pack("<I", int(text, 16)))


def parse_windows_routes(text: str) -> list:
    """PowerShell's Get-NetRoute JSON into [(prefix_bits, network, next_hop, iface)]."""
    text = text.strip().lstrip("\ufeff")
    try:
        data = json.loads(text) if text else []
    except ValueError:
        return []
    out = []
    for row in (data if isinstance(data, list) else [data]):
        try:
            bits, network = route(str(row["DestinationPrefix"]))
        except (KeyError, ValueError, OSError):
            continue
        hop = str(row.get("NextHop", "0.0.0.0"))  # noqa: S104 - NextHop comparison, not bind
        out.append((bits, network, "" if hop in ("", "0.0.0.0") else hop, str(row.get("InterfaceIndex"))))  # noqa: S104
    return out


def parse_proc_routes(text: str) -> list:
    """Linux /proc/net/route into [(prefix_bits, network, next_hop, iface)]."""
    out = []
    for line in text.splitlines()[1:]:
        cells = line.split()
        if len(cells) < 8:
            continue
        try:
            bits = bin(int(cells[7], 16)).count("1")
            network = ipv4(hex_text(cells[1])) & mask(bits)
            hop = "" if cells[2] == "00000000" else hex_text(cells[2])
        except (ValueError, OSError):
            continue
        out.append((bits, network, hop, cells[0]))
    return out


def routes() -> list:
    """The host's IPv4 route table; empty if neither PowerShell nor /proc/net/route answers."""
    if os.name != "nt":
        try:
            return parse_proc_routes(Path("/proc/net/route").read_text(encoding="ascii", errors="replace"))
        except OSError:
            return []
    script = (
        "Get-NetRoute -AddressFamily IPv4 | Select-Object InterfaceIndex,DestinationPrefix,NextHop "
        "| ConvertTo-Json -Compress"
    )
    try:
        done = subprocess.run(
            ["powershell", "-NoProfile", "-Command", script],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            errors="replace",
            timeout=60,
        )
    except (OSError, subprocess.SubprocessError):
        return []
    return parse_windows_routes(done.stdout)


def interface_to(host: str, table: list) -> str | None:
    """Interface of the most specific route covering `host`."""
    target = ipv4(host)
    best: tuple[int, str] | None = None
    for bits, network, _hop, iface in table:
        if target & mask(bits) == network and (best is None or bits > best[0]):
            best = (bits, iface)
    return best[1] if best else None


def gateways(iface: str | None, table: list) -> list[str]:
    """Next-hop gateways on `iface` (or on all interfaces if `iface` is None)."""
    return [
        hop
        for bits, _network, hop, owner in table
        if bits == 0 and hop and (iface is None or owner == iface)
    ]


def discover_hosts(preferred_host: str = "192.168.9.1", stock_host: str = "",
                   table: list | None = None) -> list[str]:
    """Ordered deduplicated candidate hosts where the device may answer HTTP."""
    table = routes() if table is None else table
    iface = interface_to(preferred_host, table) if preferred_host else None
    cands = []
    if stock_host:
        cands.append(stock_host)
    if preferred_host:
        cands.append(preferred_host)
    if iface:
        cands.extend(gateways(iface, table))
    cands.extend(gateways(None, table))
    cands.append(DEFAULT_STOCK_HOST)
    return list(dict.fromkeys(h for h in cands if h))


# ---------------------------------------------------------------- HTTP inspection
class _HttpOnlyRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if urllib.parse.urlsplit(newurl).scheme not in ("http", "https"):
            raise urllib.error.URLError(f"refusing redirect to disallowed scheme: {newurl!r}")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


_HTTP_OPENER = urllib.request.build_opener(_HttpOnlyRedirectHandler)


def http_answers(url: str, timeout: float = 5.0) -> tuple[int, bytes] | None:
    """(status, first 512 bytes) when HTTP answers there, else None."""
    if urllib.parse.urlsplit(url).scheme not in ("http", "https"):
        return None
    try:
        with _HTTP_OPENER.open(url, timeout=timeout) as resp:  # noqa: S310
            return resp.status, resp.read(512)
    except urllib.error.HTTPError as exc:
        try:
            body = exc.read(512)
        except Exception:
            body = b""
        return exc.code, body
    except Exception:
        return None


def page_names_v5(first: bytes) -> bool | None:
    """True when the HTTP body looks like V5, False for vendor stock, None if ambiguous."""
    text = first.decode("utf-8", "replace").lower()
    if "/api/v1" in text or "v5-" in text:
        return True
    if "luci" in text or "openwrt" in text or "fiberhome" in text or "login.html" in text or "checkbrowser" in text:
        return False
    return None


def probe_host(host: str, timeout: float = 5.0) -> tuple[str | None, int | None]:
    """Return (kind, http_status) where kind is 'v5', 'stock', 'unknown', or None."""
    page = http_answers("http://%s/" % host, timeout=timeout)
    if not page:
        return None, None
    status, body = page
    is_v5 = page_names_v5(body)
    if is_v5 is True:
        return "v5", status
    if is_v5 is False:
        return "stock", status
    # Try stock login.html explicitly if `/` redirected or returned minimal wrapper
    login_page = http_answers("http://%s/login.html" % host, timeout=timeout)
    if login_page and login_page[0] == 200 and page_names_v5(login_page[1]) is False:
        return "stock", login_page[0]
    return "unknown", status


def discover_stock_host(preferred_host: str = "192.168.9.1", stock_host: str = "",
                        timeout: float = 4.0) -> str | None:
    """Find the first candidate IP actively serving vendor RP0103 HTTP."""
    for host in discover_hosts(preferred_host=preferred_host, stock_host=stock_host):
        kind, _ = probe_host(host, timeout=timeout)
        if kind == "stock":
            return host
    return None


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_probe = sub.add_parser("probe", help="check candidate addresses for stock or V5 HTTP")
    p_probe.add_argument("--host", default="192.168.9.1")
    p_probe.add_argument("--stock-host", default="")
    p_probe.add_argument("--timeout", type=float, default=4.0)
    return ap


def main(argv=None) -> int:
    ap = build_parser()
    a = ap.parse_args(argv)
    if a.cmd == "probe":
        found_any = False
        for candidate in discover_hosts(preferred_host=a.host, stock_host=a.stock_host):
            kind, status = probe_host(candidate, timeout=a.timeout)
            if kind is not None:
                found_any = True
                print("%s\thttp=%s\tkind=%s" % (candidate, status, kind))
        if not found_any:
            print("no HTTP response on candidate hosts: %s"
                  % ", ".join(discover_hosts(preferred_host=a.host, stock_host=a.stock_host)))
            return 3
        return 0
    return 2


if __name__ == "__main__":
    sys.exit(main())
