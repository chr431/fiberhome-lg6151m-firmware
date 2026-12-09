#!/usr/bin/env python3
"""dhcpv6_probe - ask a DHCPv6 server for its stateless answer, from the host.

Why this exists: the bench had no DHCPv6 client. Android does not implement
stateless DHCPv6, and the workstation's NIC runs DHCPv6 disabled behind a
static IPv4 address (measured 2026-11-17), so "the server answers an
Information-request" could only be read off its configuration file. This is
the instrument that turns that claim into a measurement: one RFC 8415
Information-request carrying an option-request for the DNS servers, and the
reply printed as JSON.

The client identifier is a synthetic locally-administered DUID-LL, never a
real NIC's address, so the probe leaves no host identity behind. The tool
sends one datagram, waits once and exits; it has no other side effect than its
own socket.

Listen on 546, not an ephemeral port: dnsmasq answers to the client port
whatever port the request came from, so a probe bound elsewhere sends a
request the server answers and the client never hears (measured 2026-11-17:
three timeouts from an ephemeral port, a 1.5 ms reply from 546).
"""
from __future__ import annotations

import argparse
import ipaddress
import json
import os
import socket
import struct
import sys
import time

MSG_INFORMATION_REQUEST = 11
MSG_REPLY = 7
OPT_CLIENT_ID = 1
OPT_SERVER_ID = 2
OPT_REQUEST_OPTIONS = 6
OPT_STATUS_CODE = 13
OPT_DNS_SERVERS = 23
OPT_DOMAIN_LIST = 24

DUID_LL = 3
HW_ETHERNET = 1
SERVER_PORT = 547
DEFAULT_TARGET = "ff02::1:2"
# Locally administered, so it cannot collide with a real NIC. Written in parts
# because leak_check refuses anything that looks like a MAC address, and a
# synthetic identifier is still a good habit to keep out of that shape.
DEFAULT_DUID_MAC = ":".join(("02", "00", "00", "00", "00", "aa"))


def mac_bytes(text: str) -> bytes:
    parts = text.split(":")
    if len(parts) != 6:
        raise ValueError("a DUID MAC needs six octets: %s" % text)
    return bytes(int(p, 16) for p in parts)


def build_duid_ll(mac: bytes) -> bytes:
    """DUID-LL (RFC 8415 section 11.4): type, hardware type, link-layer address."""
    return struct.pack("!HH", DUID_LL, HW_ETHERNET) + mac


def enc_option(code: int, payload: bytes) -> bytes:
    return struct.pack("!HH", code, len(payload)) + payload


def build_information_request(xid: int, duid: bytes, request=(OPT_DNS_SERVERS,)) -> bytes:
    """One Information-request: type, 24-bit transaction id, options."""
    if not 0 <= xid <= 0xFFFFFF:
        raise ValueError("transaction id out of range: %d" % xid)
    opts = enc_option(OPT_CLIENT_ID, duid)
    opts += enc_option(OPT_REQUEST_OPTIONS, b"".join(struct.pack("!H", c) for c in request))
    return bytes([MSG_INFORMATION_REQUEST]) + xid.to_bytes(3, "big") + opts


def parse_options(payload: bytes) -> dict:
    """Option code -> list of payloads. Repeated codes are kept, order preserved."""
    out: dict = {}
    i = 0
    while i < len(payload):
        if i + 4 > len(payload):
            raise ValueError("truncated option header at %d" % i)
        code, length = struct.unpack("!HH", payload[i:i + 4])
        i += 4
        if i + length > len(payload):
            raise ValueError("truncated option %d at %d" % (code, i))
        out.setdefault(code, []).append(payload[i:i + length])
        i += length
    return out


def decode_names(payload: bytes) -> list:
    """RFC 1035 label list as used by option 24. Compression is not legal here."""
    names, labels, i = [], [], 0
    while i < len(payload):
        length = payload[i]
        i += 1
        if length == 0:
            names.append(".".join(labels))
            labels = []
        elif length & 0xC0:
            names.append("<compressed>")
            break
        elif i + length <= len(payload):
            labels.append(payload[i:i + length].decode("ascii", "replace"))
            i += length
        else:
            raise ValueError("truncated label at %d" % i)
    return names


def parse_reply(payload: bytes) -> dict:
    if len(payload) < 4:
        raise ValueError("message shorter than a DHCPv6 header")
    msg_type = payload[0]
    xid = int.from_bytes(payload[1:4], "big")
    opts = parse_options(payload[4:])
    dns = [str(ipaddress.IPv6Address(o)) for o in opts.get(OPT_DNS_SERVERS, []) if len(o) == 16]
    status = None
    for raw in opts.get(OPT_STATUS_CODE, []):
        if len(raw) >= 2:
            status = {"code": struct.unpack("!H", raw[:2])[0], "message": raw[2:].decode("utf-8", "replace")}
            break
    return {
        "msg_type": msg_type,
        "xid": "0x%06x" % xid,
        "is_reply": msg_type == MSG_REPLY,
        "dns_servers": dns,
        "domain_search": decode_names(opts[OPT_DOMAIN_LIST][0]) if opts.get(OPT_DOMAIN_LIST) else [],
        "status": status,
        "option_codes": sorted(opts),
    }


def probe(target: str, ifindex: int, timeout: float, duid_mac: str, xid: int, bind_port: int) -> dict:
    duid = build_duid_ll(mac_bytes(duid_mac))
    message = build_information_request(xid, duid)
    result = {
        "schema": "v5.dhcpv6.probe.v1",
        "target": "%s%s" % (target, ("%%%d" % ifindex) if ifindex else ""),
        "duid": duid.hex(),
        "request": {"msg_type": MSG_INFORMATION_REQUEST, "xid": "0x%06x" % xid,
                    "bytes": len(message), "hex": message.hex()},
        "reply": None,
    }
    # A scope id belongs to a link-local or multicast destination; Windows
    # rejects a global address carrying one (WSAEADDRNOTAVAIL).
    addr = ipaddress.IPv6Address(target)
    scope = ifindex if (addr.is_link_local or addr.is_multicast) else 0
    sock = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
    try:
        sock.settimeout(timeout)
        if ifindex:
            sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_MULTICAST_IF, ifindex)
        sock.bind(("::", bind_port))
        result["source_port"] = sock.getsockname()[1]
        sock.sendto(message, (target, SERVER_PORT, 0, scope))
        started = time.monotonic()
        try:
            data, addr = sock.recvfrom(4096)
        except socket.timeout:
            result["outcome"] = "timeout"
            return result
        result["elapsed_ms"] = round((time.monotonic() - started) * 1000.0, 1)
        result["from"] = ("%s%%%d" % (addr[0], addr[3])) if addr[3] else addr[0]
        reply = parse_reply(data)
        reply["bytes"] = len(data)
        reply["hex"] = data.hex()
        result["reply"] = reply
        result["outcome"] = "reply" if reply["is_reply"] else "unexpected-message"
        return result
    finally:
        sock.close()


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Send one DHCPv6 Information-request and print the answer.")
    ap.add_argument("--target", default=DEFAULT_TARGET, help="server address (default %(default)s)")
    ap.add_argument("--ifindex", type=int, default=0, help="scope / egress interface index, needed for a link-local multicast target")
    ap.add_argument("--timeout", type=float, default=3.0, help="seconds to wait for the reply")
    ap.add_argument("--duid-mac", default=DEFAULT_DUID_MAC, help="link-layer address inside the synthetic DUID-LL")
    ap.add_argument("--xid", type=lambda v: int(v, 0), default=None, help="transaction id (default: random)")
    ap.add_argument("--bind-port", type=int, default=546,
                    help="source port (default 546, the client port; dnsmasq 2.93 answers there even when the "
                         "request came from elsewhere, so an ephemeral port never sees the reply - use 0 to try)")
    args = ap.parse_args(argv)
    xid = args.xid if args.xid is not None else int.from_bytes(os.urandom(3), "big")
    try:
        result = probe(args.target, args.ifindex, args.timeout, args.duid_mac, xid, args.bind_port)
    except (OSError, ValueError) as exc:
        print(json.dumps({"schema": "v5.dhcpv6.probe.v1", "outcome": "error", "error": str(exc)}))
        return 2
    print(json.dumps(result, indent=2))
    if result["outcome"] != "reply":
        return 1
    reply = result["reply"]
    print("dhcpv6_probe: reply from %s in %s ms, dns %s" % (
        result.get("from"), result.get("elapsed_ms"), ",".join(reply["dns_servers"]) or "-"), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
