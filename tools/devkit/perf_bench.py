#!/usr/bin/env python3
"""Automated multi-dimension performance benchmark and A/B comparator for LG6151M.

Keeps the host's primary wireless link untouched:
- Router control uses SSH over wired LAN via tools/devkit/sshopts.py.
- Phone control uses USB ADB so control traffic stays isolated from Wi-Fi.
- All Wi-Fi, WAN NAT, 5G wwan0, and fallback client probes run on the phone
  or on the directly connected LAN subnet.
- Zero persistent rootfs writes: temporary iperf3 binary lives only in router
  /tmp and phone /data/local/tmp and is cleaned up in finally blocks.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import shutil
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools" / "devkit"))
import sshopts  # noqa: E402

DEFAULT_STATIC_IPERF3 = REPO / "_local" / "tools" / "iperf3-aarch64-static"
SSH_LOCK = threading.Lock()

INTERESTING_IRQS = (
    "mt7996e",
    "15100000.ethernet",
    "DPMAIF_AP",
    "MED_RX_IRQ",
    "CCIF_AP_DATA",
    "11230000.mmc",
    "pwm-fan",
)


def log(msg: str) -> None:
    ts = time.strftime("%H:%M:%S")
    print(f"[{ts}] {msg}", flush=True)


def run_cmd(
    argv: list[str],
    *,
    input_bytes: bytes | None = None,
    timeout: float = 120.0,
    env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(
        argv,
        input=input_bytes,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=timeout,
        env=env,
        check=False,
    )


def default_adb_path() -> str:
    return os.environ.get("LG_ADB") or shutil.which("adb") or "adb"


def discover_pc_lan_ip(router_host: str) -> str:
    env_ip = os.environ.get("LG_PC_LAN_IP", "").strip()
    if env_ip:
        return env_ip
    import socket

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.connect((router_host, 22))
        return str(sock.getsockname()[0])
    except OSError:
        return ""
    finally:
        sock.close()


def parse_proc_stat(text: str) -> dict[str, list[int]]:
    res: dict[str, list[int]] = {}
    for line in text.splitlines():
        if re.match(r"^cpu\d*\s", line):
            parts = line.split()
            res[parts[0]] = [int(x) for x in parts[1:9]]
    return res


def diff_proc_stat(
    before: dict[str, list[int]], after: dict[str, list[int]]
) -> dict[str, dict[str, float]]:
    out: dict[str, dict[str, float]] = {}
    for cpu, b in before.items():
        a = after.get(cpu)
        if not a or len(b) < 7 or len(a) < 7:
            continue
        d = [max(0, a[i] - b[i]) for i in range(min(len(a), len(b)))]
        total = sum(d)
        if total <= 0:
            continue
        idle = d[3] + d[4]
        out[cpu] = {
            "busy_pct": round(100.0 * (total - idle) / total, 2),
            "user_pct": round(100.0 * (d[0] + d[1]) / total, 2),
            "sys_pct": round(100.0 * d[2] / total, 2),
            "irq_pct": round(100.0 * d[5] / total, 2),
            "softirq_pct": round(100.0 * d[6] / total, 2),
            "idle_pct": round(100.0 * idle / total, 2),
        }
    return out


def parse_proc_interrupts(text: str) -> dict[str, list[int]]:
    res: dict[str, list[int]] = {}
    for line in text.splitlines():
        if not re.match(r"^\s*\d+:", line):
            continue
        matched = None
        for tag in INTERESTING_IRQS:
            if tag in line:
                matched = tag
                break
        if not matched:
            continue
        parts = line.split()
        irq_num = parts[0].rstrip(":")
        counts: list[int] = []
        for tok in parts[1:]:
            if re.match(r"^\d+$", tok):
                counts.append(int(tok))
            else:
                break
        if counts:
            res[f"{irq_num}:{matched}"] = counts
    return res


def diff_proc_interrupts(
    before: dict[str, list[int]], after: dict[str, list[int]]
) -> dict[str, list[int]]:
    out: dict[str, list[int]] = {}
    for k, a in after.items():
        b = before.get(k, [0] * len(a))
        d = [max(0, a[i] - b[i]) for i in range(min(len(a), len(b)))]
        if sum(d) > 0:
            out[k] = d
    return out


def percentile(sorted_vals: list[float], p: float) -> float:
    if not sorted_vals:
        return 0.0
    k = (len(sorted_vals) - 1) * p / 100.0
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return round(sorted_vals[int(k)], 3)
    return round(sorted_vals[f] * (c - k) + sorted_vals[c] * (k - f), 3)


def parse_ping_output(text: str) -> dict[str, Any]:
    rtts = [float(m.group(1)) for m in re.finditer(r"time=([0-9.]+)\s*ms", text)]
    tx = rx = 0
    loss_pct = 100.0
    m = re.search(
        r"(\d+)\s+packets transmitted,\s+(\d+)\s+received.*?([0-9.]+)%\s+packet loss",
        text,
    )
    if m:
        tx = int(m.group(1))
        rx = int(m.group(2))
        loss_pct = float(m.group(3))
    rtts_sorted = sorted(rtts)
    summary: dict[str, Any] = {
        "tx": tx,
        "rx": rx,
        "loss_pct": loss_pct,
        "count": len(rtts),
    }
    if rtts_sorted:
        diffs = [abs(rtts[i] - rtts[i - 1]) for i in range(1, len(rtts))]
        summary.update(
            {
                "min_ms": round(rtts_sorted[0], 3),
                "p50_ms": percentile(rtts_sorted, 50),
                "avg_ms": round(statistics.mean(rtts_sorted), 3),
                "p95_ms": percentile(rtts_sorted, 95),
                "p99_ms": percentile(rtts_sorted, 99),
                "max_ms": round(rtts_sorted[-1], 3),
                "jitter_ms": round(statistics.mean(diffs), 3) if diffs else 0.0,
            }
        )
    return summary


def parse_iperf3_json(text: str, udp: bool = False) -> dict[str, Any]:
    start = text.find("{")
    end = text.rfind("}")
    if start < 0 or end < 0:
        return {"error": f"No JSON in iperf3 output: {text[:300]}"}
    try:
        data = json.loads(text[start : end + 1])
    except json.JSONDecodeError as exc:
        return {"error": f"JSON parse error: {exc}; raw={text[:300]}"}
    if "error" in data:
        return {"error": data["error"]}
    end_sec = data.get("end", {})
    if udp:
        su = end_sec.get("sum", {})
        return {
            "mbps": round(su.get("bits_per_second", 0.0) / 1e6, 2),
            "jitter_ms": round(su.get("jitter_ms", 0.0), 3),
            "lost_packets": su.get("lost_packets", 0),
            "packets": su.get("packets", 0),
            "lost_percent": round(su.get("lost_percent", 0.0), 3),
        }
    sent = end_sec.get("sum_sent", {})
    recv = end_sec.get("sum_received", {})
    return {
        "sent_mbps": round(sent.get("bits_per_second", 0.0) / 1e6, 2),
        "recv_mbps": round(recv.get("bits_per_second", 0.0) / 1e6, 2),
        "retransmits": sent.get("retransmits", 0),
        "host_cpu_pct": round(
            end_sec.get("cpu_utilization_percent", {}).get("host_total", 0.0), 1
        ),
        "remote_cpu_pct": round(
            end_sec.get("cpu_utilization_percent", {}).get("remote_total", 0.0), 1
        ),
    }


def _fmt_delta(base: float | None, cur: float | None, unit: str = "", lower_better: bool = False) -> str:
    if base is None or cur is None:
        return "-"
    diff = cur - base
    if base == 0:
        pct_str = ""
    else:
        pct = 100.0 * diff / base
        pct_str = f" ({pct:+.1f}%)"
    tag = ""
    if diff != 0:
        improved = diff < 0 if lower_better else diff > 0
        tag = " better" if improved else " regress"
    return f"{diff:+.2f}{unit}{pct_str}{tag}"


def _extract_cpu_vec(entry: dict[str, Any], field: str = "busy_pct") -> str:
    cd = entry.get("cpu_delta", {})
    vals = []
    for c in ("cpu0", "cpu1", "cpu2", "cpu3"):
        v = cd.get(c, {}).get(field)
        vals.append(f"{v:.1f}" if isinstance(v, (int, float)) else "-")
    return " / ".join(vals) + "%"


def format_ab_comparison(base: dict[str, Any], cur: dict[str, Any]) -> str:
    """Render a Markdown A/B comparison table between two results.json dicts."""
    lines: list[str] = []
    b_meta = base.get("meta", {})
    c_meta = cur.get("meta", {})
    lines.append("# LG6151M Performance A/B Comparison")
    lines.append("")
    lines.append(f"- Baseline: `{b_meta.get('firmware_version', '?')}` @ `{b_meta.get('timestamp', '?')}`")
    lines.append(f"- Current:  `{c_meta.get('firmware_version', '?')}` @ `{c_meta.get('timestamp', '?')}`")
    lines.append("")

    lines.append("## Throughput (Mbps)")
    lines.append("")
    lines.append("| Metric | Baseline | Current | Delta | CPU0/1/2/3 Busy (Cur) | CPU0/1/2/3 SoftIRQ (Cur) |")
    lines.append("|---|---:|---:|---|---|---|")

    tp_specs = [
        ("dim1_wifi", "wifi_router_tcp_dl_1", "recv_mbps", "Wi-Fi TCP DL (-P 1)"),
        ("dim1_wifi", "wifi_router_tcp_dl_4", "recv_mbps", "Wi-Fi TCP DL (-P 4)"),
        ("dim1_wifi", "wifi_router_tcp_ul_4", "recv_mbps", "Wi-Fi TCP UL (-P 4)"),
        ("dim1_wifi", "wifi_router_udp_dl", "mbps", "Wi-Fi UDP DL (-b 0)"),
        ("dim1_wifi", "wifi_pc_bridge_tcp_dl_4", "recv_mbps", "Bridge TCP DL (-P 4)"),
        ("dim1_wifi", "wifi_pc_bridge_tcp_ul_4", "recv_mbps", "Bridge TCP UL (-P 4)"),
        ("dim2_wired_lan", "wired_lan_tcp_dl_4", "recv_mbps", "Wired LAN TCP DL (-P 4)"),
        ("dim2_wired_lan", "wired_lan_tcp_ul_4", "recv_mbps", "Wired LAN TCP UL (-P 4)"),
    ]
    for sec, key, field, label in tp_specs:
        be = base.get(sec, {}).get(key, {})
        ce = cur.get(sec, {}).get(key, {})
        bv = be.get("result", {}).get(field) if isinstance(be, dict) else None
        cv = ce.get("result", {}).get(field) if isinstance(ce, dict) else None
        if bv is None and cv is None:
            continue
        lines.append(
            f"| {label} | {bv if bv is not None else '-'} | {cv if cv is not None else '-'} | "
            f"{_fmt_delta(bv, cv, ' Mbps', lower_better=False)} | "
            f"{_extract_cpu_vec(ce, 'busy_pct') if ce else '-'} | "
            f"{_extract_cpu_vec(ce, 'softirq_pct') if ce else '-'} |"
        )

    b_wan_dl = base.get("dim3_latency", {}).get("wired_wan_dl_mbps")
    c_wan_dl = cur.get("dim3_latency", {}).get("wired_wan_dl_mbps")
    if b_wan_dl is not None or c_wan_dl is not None:
        lines.append(
            f"| Wired WAN HTTPS DL (4x) | {b_wan_dl if b_wan_dl is not None else '-'} | "
            f"{c_wan_dl if c_wan_dl is not None else '-'} | "
            f"{_fmt_delta(b_wan_dl, c_wan_dl, ' Mbps', lower_better=False)} | "
            f"{_extract_cpu_vec(cur.get('dim3_latency', {}).get('wired_wan_load_detail', {}), 'busy_pct')} | "
            f"{_extract_cpu_vec(cur.get('dim3_latency', {}).get('wired_wan_load_detail', {}), 'softirq_pct')} |"
        )

    b_5g_dl_entry = base.get("dim4_5g", {}).get("dl_test", {})
    c_5g_dl_entry = cur.get("dim4_5g", {}).get("dl_test", {})
    b_5g_dl = b_5g_dl_entry.get("result", {}).get("aggregate_mbps") if isinstance(b_5g_dl_entry, dict) else None
    c_5g_dl = c_5g_dl_entry.get("result", {}).get("aggregate_mbps") if isinstance(c_5g_dl_entry, dict) else None
    if b_5g_dl is not None or c_5g_dl is not None:
        lines.append(
            f"| 5G `wwan0` HTTPS DL (4x) | {b_5g_dl if b_5g_dl is not None else '-'} | "
            f"{c_5g_dl if c_5g_dl is not None else '-'} | "
            f"{_fmt_delta(b_5g_dl, c_5g_dl, ' Mbps', lower_better=False)} | "
            f"{_extract_cpu_vec(c_5g_dl_entry, 'busy_pct')} | "
            f"{_extract_cpu_vec(c_5g_dl_entry, 'softirq_pct')} |"
        )

    lines.append("")
    lines.append("## Latency (ms, lower is better)")
    lines.append("")
    lines.append("| Scenario | Base p50 / p95 / max | Cur p50 / p95 / max | p50 Delta | p95 Delta |")
    lines.append("|---|---|---|---|---|")

    def _ping_row(label: str, bp: dict[str, Any], cp: dict[str, Any]) -> None:
        if not bp and not cp:
            return
        b_txt = f"{bp.get('p50_ms', '-')} / {bp.get('p95_ms', '-')} / {bp.get('max_ms', '-')}" if bp else "-"
        c_txt = f"{cp.get('p50_ms', '-')} / {cp.get('p95_ms', '-')} / {cp.get('max_ms', '-')}" if cp else "-"
        lines.append(
            f"| {label} | {b_txt} | {c_txt} | "
            f"{_fmt_delta(bp.get('p50_ms'), cp.get('p50_ms'), ' ms', lower_better=True)} | "
            f"{_fmt_delta(bp.get('p95_ms'), cp.get('p95_ms'), ' ms', lower_better=True)} |"
        )

    for key, label in [
        ("wifi_idle_to_router", "Wi-Fi Idle -> Router"),
        ("wifi_idle_to_pc", "Wi-Fi Idle -> PC"),
        ("wifi_loaded_dl_to_router", "Wi-Fi Loaded DL -> Router"),
        ("wifi_loaded_ul_to_router", "Wi-Fi Loaded UL -> Router"),
        ("wired_wan_idle_ext", "Wired WAN Idle -> Ext"),
        ("wired_wan_loaded_ext", "Wired WAN Loaded -> Ext"),
    ]:
        _ping_row(label, base.get("dim3_latency", {}).get(key, {}), cur.get("dim3_latency", {}).get(key, {}))

    _ping_row(
        "5G Idle -> Ext",
        base.get("dim4_5g", {}).get("idle_rtt_ext", {}),
        cur.get("dim4_5g", {}).get("idle_rtt_ext", {}),
    )
    _ping_row(
        "5G Loaded DL -> Ext",
        b_5g_dl_entry.get("result", {}).get("loaded_ping", {}) if isinstance(b_5g_dl_entry, dict) else {},
        c_5g_dl_entry.get("result", {}).get("loaded_ping", {}) if isinstance(c_5g_dl_entry, dict) else {},
    )

    b_fb = base.get("dim5_fallback", {})
    c_fb = cur.get("dim5_fallback", {})
    if b_fb or c_fb:
        lines.append("")
        lines.append("## Fallback Switching (s, lower is better)")
        lines.append("")
        lines.append("| Metric | Baseline | Current | Delta |")
        lines.append("|---|---:|---:|---|")
        for key, label in [
            ("wanprobe_failover_s", "`wanprobe` failover"),
            ("wanprobe_recovery_s", "`wanprobe` recovery"),
            ("fresh_icmp_failover_s", "Fresh ICMP failover"),
            ("http_dns_failover_s", "DNS+HTTP failover"),
        ]:
            lines.append(
                f"| {label} | {b_fb.get(key, '-')} | {c_fb.get(key, '-')} | "
                f"{_fmt_delta(b_fb.get(key), c_fb.get(key), ' s', lower_better=True)} |"
            )

    lines.append("")
    lines.append("## Current IRQ Distribution (per-core deltas)")
    lines.append("")
    for title, entry in [
        ("Wired LAN DL", cur.get("dim2_wired_lan", {}).get("wired_lan_tcp_dl_4", {})),
        ("Bridge DL", cur.get("dim1_wifi", {}).get("wifi_pc_bridge_tcp_dl_4", {})),
        ("5G DL", cur.get("dim4_5g", {}).get("dl_test", {})),
    ]:
        irqs = entry.get("irq_delta", {}) if isinstance(entry, dict) else {}
        if not irqs:
            continue
        items = ", ".join(
            f"`{k}`={v}" for k, v in sorted(irqs.items(), key=lambda kv: sum(kv[1]), reverse=True)
        )
        lines.append(f"- {title}: {items}")

    return "\n".join(lines) + "\n"


class Router:
    def __init__(self, host: str = sshopts.HOST, key: Path = sshopts.KEY) -> None:
        self.host = host
        self.key = Path(key)

    def _base_ssh(self) -> list[str]:
        return [
            "ssh",
            "-i",
            str(self.key),
            *sshopts.options(connect_timeout=8),
            f"root@{self.host}",
        ]

    def sh(self, script: str, timeout: float = 60.0) -> tuple[int, str, str]:
        lf = script.replace("\r\n", "\n").rstrip("\n") + "\n"
        with SSH_LOCK:
            cp = run_cmd(
                [*self._base_ssh(), "sh -s"],
                input_bytes=lf.encode("utf-8"),
                timeout=timeout,
            )
        return (
            cp.returncode,
            cp.stdout.decode("utf-8", errors="replace"),
            cp.stderr.decode("utf-8", errors="replace"),
        )

    def push_file(self, local_path: Path, remote_path: str) -> None:
        with SSH_LOCK:
            cp = run_cmd(
                [
                    "scp",
                    "-O",
                    "-i",
                    str(self.key),
                    *sshopts.options(connect_timeout=8),
                    str(local_path),
                    f"root@{self.host}:{remote_path}",
                ],
                timeout=30.0,
            )
        if cp.returncode != 0:
            data = local_path.read_bytes()
            with SSH_LOCK:
                cp2 = run_cmd(
                    [*self._base_ssh(), f"cat > {remote_path} && chmod 755 {remote_path}"],
                    input_bytes=data,
                    timeout=30.0,
                )
            if cp2.returncode != 0:
                raise RuntimeError(
                    f"Failed to push {local_path} to router:{remote_path}: "
                    f"{cp.stderr.decode(errors='replace')} / {cp2.stderr.decode(errors='replace')}"
                )
        else:
            self.sh(f"chmod 755 {remote_path}")


class Phone:
    def __init__(self, adb_path: str) -> None:
        self.adb = adb_path
        self.env = os.environ.copy()
        if os.environ.get("ADB_LIBUSB") is None and os.name == "nt":
            self.env["ADB_LIBUSB"] = "1"

    def _run(self, args: list[str], timeout: float = 90.0) -> tuple[int, str, str]:
        cp = run_cmd([self.adb, *args], timeout=timeout, env=self.env)
        return (
            cp.returncode,
            cp.stdout.decode("utf-8", errors="replace"),
            cp.stderr.decode("utf-8", errors="replace"),
        )

    def sh(self, cmd: str, timeout: float = 90.0) -> tuple[int, str, str]:
        return self._run(["shell", cmd], timeout=timeout)

    def push(self, local_path: Path, remote_path: str) -> None:
        rc, out, err = self._run(["push", str(local_path), remote_path], timeout=30.0)
        if rc != 0:
            raise RuntimeError(f"adb push failed: {out} {err}")
        self.sh(f"chmod 755 {remote_path}")

    def wait_ready(self) -> str:
        rc, out, err = self._run(["devices", "-l"], timeout=15.0)
        if rc != 0:
            raise RuntimeError(f"adb devices failed: {out} {err}")
        for line in out.splitlines():
            if "\tdevice" in line or " device " in line:
                return line.strip()
        raise RuntimeError(f"No authorized ADB device found:\n{out}\n{err}")

    def wlan_ip(self) -> str:
        _, out, _ = self.sh("ip -4 addr show wlan0")
        m = re.search(r"inet (\d+\.\d+\.\d+\.\d+)/", out)
        if not m:
            raise RuntimeError(f"Could not detect phone wlan0 IPv4:\n{out}")
        return m.group(1)


def router_telemetry(router: Router) -> dict[str, Any]:
    script = """
echo "===STAT==="
cat /proc/stat
echo "===IRQ==="
cat /proc/interrupts
echo "===THERMAL==="
for z in /sys/class/thermal/thermal_zone*; do
  [ -r "$z/type" ] && [ -r "$z/temp" ] && echo "$(cat "$z/type")=$(cat "$z/temp")"
done
echo "===WIFI==="
iw dev ap-mld0 station dump 2>/dev/null
echo "===LOAD==="
cat /proc/loadavg
"""
    _, out, _ = router.sh(script, timeout=15.0)
    sections: dict[str, str] = {}
    cur = ""
    buf: list[str] = []
    for line in out.splitlines():
        if line.startswith("===") and line.endswith("==="):
            if cur:
                sections[cur] = "\n".join(buf)
            cur = line.strip("=")
            buf = []
        else:
            buf.append(line)
    if cur:
        sections[cur] = "\n".join(buf)

    temps: dict[str, float] = {}
    for line in sections.get("THERMAL", "").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            try:
                temps[k.strip()] = round(int(v.strip()) / 1000.0, 1)
            except ValueError:
                pass

    wifi_summary: dict[str, str] = {}
    for line in sections.get("WIFI", "").splitlines():
        s = line.strip()
        for prefix in ("tx bitrate:", "rx bitrate:", "avg ack signal:", "last ack signal:"):
            if s.startswith(prefix):
                wifi_summary[prefix.rstrip(":")] = s.split(":", 1)[1].strip()

    return {
        "stat": parse_proc_stat(sections.get("STAT", "")),
        "irq": parse_proc_interrupts(sections.get("IRQ", "")),
        "temps_c": temps,
        "wifi_sta": wifi_summary,
        "loadavg": sections.get("LOAD", "").strip(),
    }


def router_5g_snapshot(router: Router) -> dict[str, Any]:
    script = """
echo "===CELLS==="
ubus call luci.lg6151m modem_cells 2>/dev/null || echo "{}"
echo "===CESQ==="
lg6151m-modemd --query at --at-cmd "AT+CESQ" 2>&1 || true
echo "===ECAINFO==="
lg6151m-modemd --query at --at-cmd "AT+ECAINFO?" 2>&1 || true
echo "===WWAN_IP==="
ip -4 addr show dev wwan0 2>/dev/null
"""
    _, out, _ = router.sh(script, timeout=20.0)
    sections: dict[str, str] = {}
    cur = ""
    buf: list[str] = []
    for line in out.splitlines():
        if line.startswith("===") and line.endswith("==="):
            if cur:
                sections[cur] = "\n".join(buf)
            cur = line.strip("=")
            buf = []
        else:
            buf.append(line)
    if cur:
        sections[cur] = "\n".join(buf)

    cells_raw: dict[str, Any] = {}
    try:
        cells_raw = json.loads(sections.get("CELLS", "{}").strip() or "{}")
    except json.JSONDecodeError:
        cells_raw = {"raw": sections.get("CELLS", "")}

    serving = None
    for c in cells_raw.get("cells", []):
        if c.get("serving"):
            serving = dict(c)
            break

    return {
        "serving": serving,
        "cells": cells_raw,
        "at_cesq": sections.get("CESQ", "").strip(),
        "at_ecainfo": sections.get("ECAINFO", "").strip(),
        "wwan_ip_raw": sections.get("WWAN_IP", "").strip(),
    }


def run_with_telemetry(router: Router, fn) -> dict[str, Any]:
    t0 = router_telemetry(router)
    res = fn()
    t1 = router_telemetry(router)
    return {
        "result": res,
        "cpu_delta": diff_proc_stat(t0["stat"], t1["stat"]),
        "irq_delta": diff_proc_interrupts(t0["irq"], t1["irq"]),
        "temps_before_c": t0["temps_c"],
        "temps_after_c": t1["temps_c"],
        "wifi_sta_after": t1["wifi_sta"],
    }


def start_router_iperf_server(router: Router, port: int = 5201) -> None:
    router.sh(
        f"killall iperf3 2>/dev/null || true; "
        f"/tmp/iperf3 -s -p {port} -D >/dev/null 2>&1; "
        f"sleep 1; pidof iperf3"
    )


def stop_router_iperf_server(router: Router) -> None:
    router.sh("killall iperf3 2>/dev/null || true")


def run_phone_iperf_with_ping(
    phone: Phone,
    target_ip: str,
    iperf_args: str,
    *,
    ping_target: str | None = None,
    ping_count: int = 45,
    udp: bool = False,
) -> dict[str, Any]:
    ping_holder: dict[str, Any] = {}

    def _ping_worker() -> None:
        if not ping_target:
            return
        time.sleep(2.5)
        _, pout, _ = phone.sh(
            f"ping -i 0.2 -c {ping_count} -W 1 {ping_target}", timeout=60.0
        )
        ping_holder["ping"] = parse_ping_output(pout)

    th = None
    if ping_target:
        th = threading.Thread(target=_ping_worker, daemon=True)
        th.start()

    rc, out, err = phone.sh(
        f"TMPDIR=/data/local/tmp /data/local/tmp/iperf3 -c {target_ip} {iperf_args} --json",
        timeout=90.0,
    )
    if th:
        th.join(timeout=30.0)
    parsed = parse_iperf3_json(out, udp=udp)
    if rc != 0 and "error" not in parsed:
        parsed["rc"] = rc
        parsed["stderr"] = err[:300]
    if ping_target:
        parsed["loaded_ping"] = ping_holder.get("ping", {})
    return parsed


def run_parallel_curl_with_ping(
    phone: Phone,
    urls: list[str],
    duration_s: int,
    ping_target: str,
    streams: int = 4,
) -> dict[str, Any]:
    curl_lines = []
    for i in range(streams):
        u = urls[i % len(urls)]
        curl_lines.append(
            f"curl -4 -k -L -o /dev/null -s -m {duration_s} "
            f"-w '%{{http_code}} %{{size_download}} %{{time_total}} %{{speed_download}}\\n' "
            f"'{u}' > /data/local/tmp/curl_{i}.out &"
        )
    ping_count = max(15, int((duration_s - 2) / 0.2))
    script = (
        "rm -f /data/local/tmp/curl_*.out /data/local/tmp/curl_ping.out; "
        + " ".join(curl_lines)
        + f" sleep 2; ping -i 0.2 -c {ping_count} -W 1 {ping_target} > /data/local/tmp/curl_ping.out 2>&1 & "
        + "wait; "
        + "echo '===CURL==='; cat /data/local/tmp/curl_*.out; "
        + "echo '===PING==='; cat /data/local/tmp/curl_ping.out; "
        + "rm -f /data/local/tmp/curl_*.out /data/local/tmp/curl_ping.out"
    )
    _, out, _ = phone.sh(script, timeout=duration_s + 40)
    curl_part = ""
    ping_part = ""
    if "===CURL===" in out and "===PING===" in out:
        curl_part = out.split("===CURL===", 1)[1].split("===PING===", 1)[0]
        ping_part = out.split("===PING===", 1)[1]

    stream_stats = []
    total_bps = 0.0
    total_bytes = 0
    for line in curl_part.splitlines():
        parts = line.strip().split()
        if len(parts) >= 4:
            try:
                code = int(parts[0])
                sz = int(float(parts[1]))
                tt = float(parts[2])
                spd = float(parts[3])
                stream_stats.append(
                    {
                        "http_code": code,
                        "bytes": sz,
                        "time_s": round(tt, 2),
                        "mbps": round(spd * 8.0 / 1e6, 2),
                    }
                )
                total_bytes += sz
                total_bps += spd * 8.0
            except ValueError:
                pass

    return {
        "aggregate_mbps": round(total_bps / 1e6, 2),
        "total_mb": round(total_bytes / (1024 * 1024), 2),
        "streams": stream_stats,
        "loaded_ping": parse_ping_output(ping_part),
    }


def run_dimension5_fallback(
    router: Router, phone: Phone, ext_ping: str, http_url: str
) -> dict[str, Any]:
    log("Dim 5: Starting phone continuous probes...")
    phone.sh(
        "rm -f /data/local/tmp/fb_icmp_cont.log /data/local/tmp/fb_icmp_fresh.log "
        "/data/local/tmp/fb_http.log /data/local/tmp/fb_stop"
    )

    http_block = ""
    if http_url:
        http_block = (
            "(while [ ! -f /data/local/tmp/fb_stop ]; do "
            "t=$(date +%s.%3N); "
            f"res=$(curl -4 -s -o /dev/null --connect-timeout 2 -m 3 -w '%{{http_code}} %{{time_total}}' '{http_url}' 2>/dev/null || echo '000 3.0'); "
            "echo \"$t $res\" >> /data/local/tmp/fb_http.log; "
            "sleep 0.5; done) & "
            "P_HTTP=$!; "
        )
    else:
        http_block = "P_HTTP=''; "

    phone_probe_cmd = (
        f"ping -D -i 0.2 -W 1 {ext_ping} > /data/local/tmp/fb_icmp_cont.log 2>&1 & "
        "P_CONT=$!; "
        "(while [ ! -f /data/local/tmp/fb_stop ]; do "
        "t=$(date +%s.%3N); "
        f"if ping -c 1 -W 1 {ext_ping} >/dev/null 2>&1; then ok=1; else ok=0; fi; "
        "echo \"$t $ok\" >> /data/local/tmp/fb_icmp_fresh.log; "
        "sleep 0.5; done) & "
        "P_FRESH=$!; "
        + http_block
        + "while [ ! -f /data/local/tmp/fb_stop ]; do sleep 0.5; done; "
        "kill $P_CONT $P_FRESH $P_HTTP 2>/dev/null || true; wait 2>/dev/null || true"
    )

    probe_thread = threading.Thread(
        target=lambda: phone.sh(phone_probe_cmd, timeout=180.0), daemon=True
    )
    probe_thread.start()

    def phone_epoch() -> float:
        _, out, _ = phone.sh("date +%s.%3N", timeout=10.0)
        try:
            return float(out.strip().splitlines()[-1])
        except Exception:
            return time.time()

    def read_wanprobe_state() -> dict[str, str]:
        _, out, _ = router.sh(
            "cat /run/lg6151m/wanprobe.state 2>/dev/null; echo '---ROUTE---'; ip route show default",
            timeout=10.0,
        )
        st: dict[str, str] = {}
        parts = out.split("---ROUTE---")
        for line in parts[0].splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                st[k.strip()] = v.strip()
        st["default_routes"] = parts[1].strip() if len(parts) > 1 else ""
        return st

    t_fault_phone = 0.0
    t_demoted_phone = 0.0
    t_restore_phone = 0.0
    t_recovered_phone = 0.0
    ct_out = ""

    try:
        time.sleep(5.0)
        st0 = read_wanprobe_state()
        log(f"Dim 5: Baseline state={st0.get('primary_state')} active={st0.get('active_uplink')}")

        t_fault_phone = phone_epoch()
        rc, _, err = router.sh(
            'nft add table inet perf_fault; '
            'nft \'add chain inet perf_fault pf_out { type filter hook output priority -10; }\'; '
            'nft \'add chain inet perf_fault pf_fwd { type filter hook forward priority -10; }\'; '
            'nft add rule inet perf_fault pf_out oifname "eth1" drop; '
            'nft add rule inet perf_fault pf_fwd oifname "eth1" drop'
        )
        if rc != 0:
            raise RuntimeError(f"Failed to inject nft perf_fault: {err}")
        log(f"Dim 5: Injected eth1 blackhole at phone_ts={t_fault_phone:.3f}...")

        deadline = time.time() + 45.0
        while time.time() < deadline:
            st = read_wanprobe_state()
            ts_now = phone_epoch()
            if st.get("primary_state") == "demoted":
                t_demoted_phone = ts_now
                log(f"Dim 5: wanprobe DEMOTED in {t_demoted_phone - t_fault_phone:.2f}s")
                break
            time.sleep(0.5)

        time.sleep(15.0)
        _, ct_out, _ = router.sh(
            f"grep -F '{ext_ping}' /proc/net/nf_conntrack 2>/dev/null | head -n 10 || true"
        )

        t_restore_phone = phone_epoch()
        router.sh("nft delete table inet perf_fault 2>/dev/null || true")
        log(f"Dim 5: Cleared eth1 blackhole at phone_ts={t_restore_phone:.3f}...")

        deadline = time.time() + 45.0
        while time.time() < deadline:
            st = read_wanprobe_state()
            ts_now = phone_epoch()
            if st.get("primary_state") == "healthy":
                t_recovered_phone = ts_now
                log(f"Dim 5: wanprobe RECOVERED in {t_recovered_phone - t_restore_phone:.2f}s")
                break
            time.sleep(0.5)

        time.sleep(8.0)
    finally:
        router.sh("nft delete table inet perf_fault 2>/dev/null || true")
        phone.sh("touch /data/local/tmp/fb_stop")
        probe_thread.join(timeout=10.0)

    _, cont_raw, _ = phone.sh("cat /data/local/tmp/fb_icmp_cont.log 2>/dev/null")
    _, fresh_raw, _ = phone.sh("cat /data/local/tmp/fb_icmp_fresh.log 2>/dev/null")
    _, http_raw, _ = phone.sh("cat /data/local/tmp/fb_http.log 2>/dev/null")
    phone.sh(
        "rm -f /data/local/tmp/fb_icmp_cont.log /data/local/tmp/fb_icmp_fresh.log "
        "/data/local/tmp/fb_http.log /data/local/tmp/fb_stop"
    )

    cont_ok_ts = [
        float(m.group(1))
        for m in re.finditer(r"\[(\d+\.\d+)\]\s+\d+\s+bytes from", cont_raw)
    ]
    fresh_samples: list[tuple[float, int]] = []
    for line in fresh_raw.splitlines():
        p = line.strip().split()
        if len(p) >= 2:
            try:
                fresh_samples.append((float(p[0]), int(p[1])))
            except ValueError:
                pass
    http_samples: list[tuple[float, int, float]] = []
    for line in http_raw.splitlines():
        p = line.strip().split()
        if len(p) >= 3:
            try:
                http_samples.append((float(p[0]), int(p[1]), float(p[2])))
            except ValueError:
                pass

    def first_ok_after(ts_list: list[float], t_start: float, t_end: float) -> float | None:
        for t in ts_list:
            if t_start <= t <= t_end:
                return t
        return None

    cont_after_demote = [t for t in cont_ok_ts if t_fault_phone + 1.0 < t < t_restore_phone]
    cont_after_restore = [t for t in cont_ok_ts if t > t_restore_phone + 1.0]
    fresh_ok_after_fault = first_ok_after(
        [t for t, ok in fresh_samples if ok == 1], t_fault_phone + 1.0, t_restore_phone
    )
    http_ok_after_fault = first_ok_after(
        [t for t, code, _ in http_samples if code in (200, 204)],
        t_fault_phone + 1.0,
        t_restore_phone,
    )
    http_fails_during_backup = sum(
        1
        for t, code, _ in http_samples
        if t_demoted_phone and t_demoted_phone + 1.0 < t < t_restore_phone and code not in (200, 204)
    )
    http_ok_during_backup = sum(
        1
        for t, code, _ in http_samples
        if t_demoted_phone and t_demoted_phone + 1.0 < t < t_restore_phone and code in (200, 204)
    )
    http_avg_time_before = [
        dur for t, code, dur in http_samples if t < t_fault_phone and code in (200, 204)
    ]
    http_avg_time_backup = [
        dur
        for t, code, dur in http_samples
        if t_demoted_phone and t_demoted_phone < t < t_restore_phone and code in (200, 204)
    ]

    return {
        "t_fault_phone": t_fault_phone,
        "t_demoted_phone": t_demoted_phone,
        "t_restore_phone": t_restore_phone,
        "t_recovered_phone": t_recovered_phone,
        "wanprobe_failover_s": round(t_demoted_phone - t_fault_phone, 2) if t_demoted_phone else None,
        "wanprobe_recovery_s": round(t_recovered_phone - t_restore_phone, 2) if t_recovered_phone else None,
        "existing_icmp_recovered_on_backup": len(cont_after_demote) > 0,
        "existing_icmp_replies_on_backup": len(cont_after_demote),
        "existing_icmp_failover_s": round(cont_after_demote[0] - t_fault_phone, 2) if cont_after_demote else None,
        "existing_icmp_recovered_after_restore": len(cont_after_restore) > 0,
        "fresh_icmp_failover_s": round(fresh_ok_after_fault - t_fault_phone, 2) if fresh_ok_after_fault else None,
        "http_dns_failover_s": round(http_ok_after_fault - t_fault_phone, 2) if http_ok_after_fault else None,
        "http_during_backup_ok": http_ok_during_backup,
        "http_during_backup_fail": http_fails_during_backup,
        "http_avg_time_wired_s": round(statistics.mean(http_avg_time_before), 3) if http_avg_time_before else None,
        "http_avg_time_backup_s": round(statistics.mean(http_avg_time_backup), 3) if http_avg_time_backup else None,
        "conntrack_sample_during_backup": ct_out.strip(),
    }


def write_markdown_summary(out_path: Path, data: dict[str, Any]) -> None:
    lines: list[str] = []
    meta = data["meta"]
    lines.append(f"# LG6151M Performance Baseline ({meta['firmware_version']})")
    lines.append("")
    lines.append(f"- Timestamp: `{meta['timestamp']}`")
    lines.append(f"- Router: `{meta['router_host']}` | Kernel: `{meta['kernel']}`")
    lines.append(f"- Phone: `{meta['phone_model']}` (`{meta['phone_ip']}`) via USB ADB")
    lines.append(f"- PC Wired LAN: `{meta['pc_lan_ip']}`")
    lines.append("")

    d1 = data.get("dim1_wifi", {})
    if d1:
        lines.append("## Dimension 1: Wi-Fi Throughput")
        lines.append("")
        lines.append("| Test | Throughput (Mbps) | Retrans / Loss | CPU0/1/2/3 Busy | CPU0/1/2/3 SoftIRQ |")
        lines.append("|---|---:|---:|---|---|")
        for key, label, is_udp in [
            ("wifi_router_tcp_dl_1", "Wi-Fi TCP DL (-P 1)", False),
            ("wifi_router_tcp_dl_4", "Wi-Fi TCP DL (-P 4)", False),
            ("wifi_router_tcp_ul_4", "Wi-Fi TCP UL (-P 4)", False),
            ("wifi_router_udp_dl", "Wi-Fi UDP DL (-b 0)", True),
            ("wifi_pc_bridge_tcp_dl_4", "Bridge TCP DL (-P 4)", False),
            ("wifi_pc_bridge_tcp_ul_4", "Bridge TCP UL (-P 4)", False),
        ]:
            if key not in d1:
                continue
            entry = d1[key]
            res = entry.get("result", {})
            if is_udp:
                tp = f"{res.get('mbps')}"
                rl = f"loss {res.get('lost_percent')}% / jit {res.get('jitter_ms')}ms"
            else:
                tp = f"{res.get('recv_mbps')}"
                rl = f"{res.get('retransmits')}"
            lines.append(
                f"| {label} | {tp} | {rl} | {_extract_cpu_vec(entry, 'busy_pct')} | {_extract_cpu_vec(entry, 'softirq_pct')} |"
            )
        lines.append("")

    d2 = data.get("dim2_wired_lan", {})
    if d2:
        lines.append("## Dimension 2: Wired LAN Baseline")
        lines.append("")
        lines.append("| Test | Throughput (Mbps) | Retrans | CPU0/1/2/3 Busy | CPU0/1/2/3 SoftIRQ |")
        lines.append("|---|---:|---:|---|---|")
        for key, label in [
            ("wired_lan_tcp_dl_4", "Wired TCP DL (-P 4)"),
            ("wired_lan_tcp_ul_4", "Wired TCP UL (-P 4)"),
        ]:
            if key not in d2:
                continue
            entry = d2[key]
            res = entry.get("result", {})
            lines.append(
                f"| {label} | {res.get('recv_mbps')} | {res.get('retransmits')} | "
                f"{_extract_cpu_vec(entry, 'busy_pct')} | {_extract_cpu_vec(entry, 'softirq_pct')} |"
            )
        lines.append("")

    d3 = data.get("dim3_latency", {})
    if d3:
        lines.append("## Dimension 3: Latency & Bufferbloat (ms)")
        lines.append("")
        lines.append("| Scenario | Loss | Min | p50 | Avg | p95 | p99 | Max | Jitter |")
        lines.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|")
        for key, label in [
            ("wifi_idle_to_router", "Wi-Fi Idle -> Router"),
            ("wifi_idle_to_pc", "Wi-Fi Idle -> PC"),
            ("wifi_loaded_dl_to_router", "Wi-Fi Loaded DL -> Router"),
            ("wifi_loaded_ul_to_router", "Wi-Fi Loaded UL -> Router"),
            ("wired_wan_idle_ext", "Wired WAN Idle -> Ext"),
            ("wired_wan_loaded_ext", "Wired WAN Loaded -> Ext"),
        ]:
            p = d3.get(key)
            if not p:
                continue
            if p.get("count", 0) == 0:
                lines.append(f"| {label} | 100% | - | - | - | - | - | - | - |")
            else:
                lines.append(
                    f"| {label} | {p.get('loss_pct')}% | {p.get('min_ms')} | {p.get('p50_ms')} | "
                    f"{p.get('avg_ms')} | {p.get('p95_ms')} | {p.get('p99_ms')} | {p.get('max_ms')} | {p.get('jitter_ms')} |"
                )
        if "wired_wan_dl_mbps" in d3:
            lines.append("")
            lines.append(f"- Wired WAN 4-stream HTTPS download: **{d3['wired_wan_dl_mbps']} Mbps**")
        lines.append("")

    d4 = data.get("dim4_5g", {})
    if d4:
        lines.append("## Dimension 4: 5G (`wwan0`) Throughput, Latency & RF")
        lines.append("")
        dl_res = d4.get("dl_test", {}).get("result", {})
        if dl_res:
            lines.append(f"- 5G 4-stream HTTPS download: **{dl_res.get('aggregate_mbps', '-')} Mbps**")
            lines.append(f"- Loaded 5G RTT: `{dl_res.get('loaded_ping')}`")
        lines.append(f"- Idle 5G RTT (`wwan0` -> Ext): `{d4.get('idle_rtt_ext')}`")
        lines.append(f"- Idle 5G RTT (`wwan0` -> Carrier DNS): `{d4.get('idle_rtt_dns')}`")
        lines.append("")

    d5 = data.get("dim5_fallback", {})
    if d5:
        lines.append("## Dimension 5: Fallback Switching Speed")
        lines.append("")
        lines.append(f"- `wanprobe` failover: **{d5.get('wanprobe_failover_s')} s**")
        lines.append(f"- `wanprobe` recovery: **{d5.get('wanprobe_recovery_s')} s**")
        lines.append(f"- Fresh ICMP failover: **{d5.get('fresh_icmp_failover_s')} s**")
        lines.append(f"- DNS+HTTP failover: **{d5.get('http_dns_failover_s')} s**")
        lines.append("")

    out_path.write_text("\n".join(lines), encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--compare",
        nargs=2,
        metavar=("BASELINE_JSON", "CURRENT_JSON"),
        help="Compare two results.json files and print a Markdown A/B table",
    )
    ap.add_argument(
        "--out-dir",
        type=Path,
        default=REPO / "_local" / "evidence" / "perf-latest",
    )
    ap.add_argument("--host", default=sshopts.HOST)
    ap.add_argument("--key", type=Path, default=sshopts.KEY)
    ap.add_argument("--adb", default=default_adb_path())
    ap.add_argument("--pc-lan-ip", default="")
    ap.add_argument(
        "--ext-ping",
        default=os.environ.get("LG_EXT_PING", ""),
        help="External ping target (defaults to live WAN gateway/DNS discovered from router)",
    )
    ap.add_argument(
        "--http-probe",
        default=os.environ.get("LG_HTTP_PROBE", ""),
        help="Optional HTTP probe URL for Dim 5 DNS+HTTP failover measurement",
    )
    ap.add_argument(
        "--dl-url",
        action="append",
        dest="dl_urls",
        default=None,
        help="Download URL for WAN/5G multi-stream HTTPS load (repeatable; or LG_DL_URLS comma-separated)",
    )
    ap.add_argument("--iperf3-bin", type=Path, default=DEFAULT_STATIC_IPERF3)
    ap.add_argument("--iperf-duration", type=int, default=12)
    ap.add_argument("--skip-dim5", action="store_true", help="Skip fallback fault injection test")
    args = ap.parse_args(argv)

    if args.compare:
        base = json.loads(Path(args.compare[0]).read_text(encoding="utf-8"))
        cur = json.loads(Path(args.compare[1]).read_text(encoding="utf-8"))
        print(format_ab_comparison(base, cur), end="")
        return 0

    dl_urls: list[str] = list(args.dl_urls or [])
    if not dl_urls and os.environ.get("LG_DL_URLS"):
        dl_urls = [u.strip() for u in os.environ["LG_DL_URLS"].split(",") if u.strip()]

    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    pc_lan_ip = args.pc_lan_ip or discover_pc_lan_ip(args.host)
    if not pc_lan_ip:
        raise RuntimeError("Could not determine PC LAN IP; pass --pc-lan-ip")

    router = Router(host=args.host, key=args.key)
    phone = Phone(adb_path=args.adb)

    log("Checking ADB phone & SSH router connectivity...")
    dev_line = phone.wait_ready()
    phone_ip = phone.wlan_ip()
    _, phone_model, _ = phone.sh("getprop ro.product.model")
    phone_model = phone_model.strip()
    log(f"Phone ready: {phone_model} ({phone_ip}) [{dev_line}]")

    rc, meta_out, err = router.sh(
        "cat /etc/lg6151m-release 2>/dev/null || grep DISTRIB_REVISION /etc/openwrt_release; "
        "echo '---'; uname -a; echo '---'; "
        "ip -4 route show default | awk '/dev eth1/{for(i=1;i<=NF;i++) if($i==\"via\") {print $(i+1); exit}}'; echo '---'; "
        "ip -4 addr show dev wwan0 | awk '/inet /{print $2}' | cut -d/ -f1; echo '---'; "
        "awk '/# Interface wwan/{f=1;next}/# Interface/{f=0} f && /nameserver/{print $2; exit}' /tmp/resolv.conf.d/resolv.conf.auto"
    )
    if rc != 0:
        raise RuntimeError(f"Router SSH check failed: {err}")
    mparts = [p.strip() for p in meta_out.split("---")]
    fw_ver = mparts[0].splitlines()[0] if mparts[0] else "unknown"
    kernel = mparts[1] if len(mparts) > 1 else "unknown"
    wan_gw = mparts[2] if len(mparts) > 2 else ""
    wwan_ip = mparts[3] if len(mparts) > 3 else ""
    wwan_dns = mparts[4] if len(mparts) > 4 else ""
    ext_ping = args.ext_ping or wwan_dns or wan_gw
    log(f"Router ready: {fw_ver} | wan_gw={wan_gw} wwan0={wwan_ip} dns={wwan_dns} ext_ping={ext_ping}")

    results: dict[str, Any] = {
        "meta": {
            "timestamp": time.strftime("%Y-%m-%d %H:%M:%S"),
            "firmware_version": fw_ver,
            "kernel": kernel,
            "router_host": router.host,
            "phone_model": phone_model,
            "phone_ip": phone_ip,
            "pc_lan_ip": pc_lan_ip,
            "wwan_ip": wwan_ip,
            "wwan_dns": wwan_dns,
            "ext_ping": ext_ping,
        },
        "dim1_wifi": {},
        "dim2_wired_lan": {},
        "dim3_latency": {},
        "dim4_5g": {},
        "dim5_fallback": {},
    }

    if not args.iperf3_bin.is_file():
        raise RuntimeError(f"Missing static iperf3 binary: {args.iperf3_bin}")

    def _checkpoint() -> None:
        (out_dir / "results.json").write_text(
            json.dumps(results, indent=2, ensure_ascii=False), encoding="utf-8"
        )

    try:
        log("Deploying temporary static iperf3 to router /tmp and phone /data/local/tmp...")
        router.push_file(args.iperf3_bin, "/tmp/iperf3")
        phone.push(args.iperf3_bin, "/data/local/tmp/iperf3")
        phone.sh("svc power stayon usb; input keyevent KEYCODE_WAKEUP")

        log("=== Dim 3A: Wi-Fi Idle RTT ===")
        _, p_rtr, _ = phone.sh(f"ping -i 0.2 -c 50 -W 1 {router.host}", timeout=30.0)
        results["dim3_latency"]["wifi_idle_to_router"] = parse_ping_output(p_rtr)
        _, p_pc, _ = phone.sh(f"ping -i 0.2 -c 50 -W 1 {pc_lan_ip}", timeout=30.0)
        results["dim3_latency"]["wifi_idle_to_pc"] = parse_ping_output(p_pc)

        log("=== Dim 1: Wi-Fi Throughput (Phone <-> Router) ===")
        start_router_iperf_server(router, 5201)
        dur = args.iperf_duration

        results["dim1_wifi"]["wifi_router_tcp_dl_1"] = run_with_telemetry(
            router,
            lambda: run_phone_iperf_with_ping(phone, router.host, f"-R -P 1 -O 2 -t {dur}"),
        )
        results["dim1_wifi"]["wifi_router_tcp_dl_4"] = run_with_telemetry(
            router,
            lambda: run_phone_iperf_with_ping(
                phone, router.host, f"-R -P 4 -O 2 -t {dur}", ping_target=router.host, ping_count=45
            ),
        )
        results["dim3_latency"]["wifi_loaded_dl_to_router"] = results["dim1_wifi"][
            "wifi_router_tcp_dl_4"
        ]["result"].get("loaded_ping", {})

        results["dim1_wifi"]["wifi_router_tcp_ul_4"] = run_with_telemetry(
            router,
            lambda: run_phone_iperf_with_ping(
                phone, router.host, f"-P 4 -O 2 -t {dur}", ping_target=router.host, ping_count=45
            ),
        )
        results["dim3_latency"]["wifi_loaded_ul_to_router"] = results["dim1_wifi"][
            "wifi_router_tcp_ul_4"
        ]["result"].get("loaded_ping", {})

        results["dim1_wifi"]["wifi_router_udp_dl"] = run_with_telemetry(
            router,
            lambda: run_phone_iperf_with_ping(phone, router.host, "-u -b 0 -R -t 10", udp=True),
        )

        log("=== Dim 2: Wired LAN Baseline (PC <-> Router) ===")

        def pc_iperf(extra_args: list[str]) -> dict[str, Any]:
            cp = run_cmd(
                ["iperf3", "-B", pc_lan_ip, "-c", router.host, *extra_args, "--json"],
                timeout=60.0,
            )
            return parse_iperf3_json(cp.stdout.decode("utf-8", errors="replace"))

        results["dim2_wired_lan"]["wired_lan_tcp_dl_4"] = run_with_telemetry(
            router, lambda: pc_iperf(["-R", "-P", "4", "-O", "2", "-t", str(dur)])
        )
        results["dim2_wired_lan"]["wired_lan_tcp_ul_4"] = run_with_telemetry(
            router, lambda: pc_iperf(["-P", "4", "-O", "2", "-t", str(dur)])
        )
        stop_router_iperf_server(router)

        log("=== Dim 1E/1F: L2 Bridge Throughput (PC <-> Phone) ===")
        _checkpoint()
        phone.sh(
            "pkill -f /data/local/tmp/iperf3 2>/dev/null || true; "
            f"TMPDIR=/data/local/tmp /data/local/tmp/iperf3 -s -B {phone_ip} -p 5201 -D -I /data/local/tmp/iperf3.pid"
        )
        time.sleep(1.0)

        def pc_to_phone_iperf(extra_args: list[str]) -> dict[str, Any]:
            try:
                cp = run_cmd(
                    ["iperf3", "-B", pc_lan_ip, "-c", phone_ip, "--connect-timeout", "5000", *extra_args, "--json"],
                    timeout=35.0,
                )
                return parse_iperf3_json(cp.stdout.decode("utf-8", errors="replace"))
            except subprocess.TimeoutExpired:
                return {"error": "PC->Phone iperf3 timed out"}

        probe_1e = pc_to_phone_iperf(["-t", "2"])
        if "error" not in probe_1e:
            results["dim1_wifi"]["wifi_pc_bridge_tcp_dl_4"] = run_with_telemetry(
                router, lambda: pc_to_phone_iperf(["-P", "4", "-O", "2", "-t", str(dur)])
            )
            results["dim1_wifi"]["wifi_pc_bridge_tcp_ul_4"] = run_with_telemetry(
                router, lambda: pc_to_phone_iperf(["-R", "-P", "4", "-O", "2", "-t", str(dur)])
            )
            phone.sh("pkill -f /data/local/tmp/iperf3 2>/dev/null || true")
        else:
            phone.sh("pkill -f /data/local/tmp/iperf3 2>/dev/null || true")
            pc_srv = subprocess.Popen(
                ["iperf3", "-s", "-B", pc_lan_ip, "-p", "5201"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                time.sleep(1.0)
                results["dim1_wifi"]["wifi_pc_bridge_tcp_dl_4"] = run_with_telemetry(
                    router,
                    lambda: run_phone_iperf_with_ping(
                        phone, pc_lan_ip, f"-R -P 4 -O 2 -t {dur} --connect-timeout 5000"
                    ),
                )
                results["dim1_wifi"]["wifi_pc_bridge_tcp_ul_4"] = run_with_telemetry(
                    router,
                    lambda: run_phone_iperf_with_ping(
                        phone, pc_lan_ip, f"-P 4 -O 2 -t {dur} --connect-timeout 5000"
                    ),
                )
            finally:
                pc_srv.terminate()
                try:
                    pc_srv.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    pc_srv.kill()

        _checkpoint()

        if ext_ping:
            log(f"=== Dim 3C: Wired WAN Latency (target={ext_ping}) ===")
            _, p_wan_idle, _ = phone.sh(f"ping -i 0.2 -c 40 -W 1 {ext_ping}", timeout=30.0)
            results["dim3_latency"]["wired_wan_idle_ext"] = parse_ping_output(p_wan_idle)
            if dl_urls:
                wan_load = run_with_telemetry(
                    router,
                    lambda: run_parallel_curl_with_ping(
                        phone, dl_urls, duration_s=14, ping_target=ext_ping, streams=4
                    ),
                )
                results["dim3_latency"]["wired_wan_loaded_ext"] = wan_load["result"]["loaded_ping"]
                results["dim3_latency"]["wired_wan_dl_mbps"] = wan_load["result"]["aggregate_mbps"]
                results["dim3_latency"]["wired_wan_load_detail"] = wan_load
            _checkpoint()

        log("=== Dim 4: 5G (wwan0) Throughput, Latency & RF ===")
        results["dim4_5g"]["rf_idle"] = router_5g_snapshot(router)
        _, wwan_now, _ = router.sh(
            "ip -4 addr show dev wwan0 | awk '/inet /{print $2}' | cut -d/ -f1"
        )
        wwan_now = wwan_now.strip()
        if wwan_now:
            try:
                router.sh(
                    f"ip route replace 192.168.9.0/24 dev br-lan scope link table 100; "
                    f"ip route replace default dev wwan0 src {wwan_now} table 100; "
                    f"ip rule del from {phone_ip} lookup 100 2>/dev/null || true; "
                    f"ip rule add from {phone_ip} lookup 100 pref 100; "
                    f"ip route flush cache"
                )
                time.sleep(1.0)
                if ext_ping:
                    _, p_5g_ext, _ = phone.sh(f"ping -i 0.2 -c 50 -W 2 {ext_ping}", timeout=40.0)
                    results["dim4_5g"]["idle_rtt_ext"] = parse_ping_output(p_5g_ext)
                if wwan_dns:
                    _, p_5g_dns, _ = phone.sh(f"ping -i 0.2 -c 40 -W 2 {wwan_dns}", timeout=40.0)
                    results["dim4_5g"]["idle_rtt_dns"] = parse_ping_output(p_5g_dns)
                if dl_urls and ext_ping:
                    rf_load_holder: dict[str, Any] = {}

                    def _rf_mid_load() -> None:
                        time.sleep(6.0)
                        rf_load_holder["snap"] = router_5g_snapshot(router)

                    rf_th = threading.Thread(target=_rf_mid_load, daemon=True)
                    rf_th.start()
                    dl_5g = run_with_telemetry(
                        router,
                        lambda: run_parallel_curl_with_ping(
                            phone, dl_urls, duration_s=15, ping_target=ext_ping, streams=4
                        ),
                    )
                    rf_th.join(timeout=20.0)
                    results["dim4_5g"]["dl_test"] = dl_5g
                    results["dim4_5g"]["rf_under_load"] = rf_load_holder.get("snap", {})
            finally:
                router.sh(
                    f"ip rule del from {phone_ip} lookup 100 2>/dev/null || true; "
                    f"ip route flush table 100 2>/dev/null || true; "
                    f"ip route flush cache"
                )
        else:
            results["dim4_5g"]["error"] = "wwan0 has no IPv4 address"
        _checkpoint()

        if not args.skip_dim5 and ext_ping:
            log("=== Dim 5: Fallback Switching Speed ===")
            results["dim5_fallback"] = run_dimension5_fallback(
                router, phone, ext_ping, args.http_probe
            )
    finally:
        log("Cleaning up temporary binaries and restoring phone/router state...")
        stop_router_iperf_server(router)
        router.sh(
            "rm -f /tmp/iperf3; "
            "nft delete table inet perf_fault 2>/dev/null || true; "
            f"ip rule del from {phone_ip} lookup 100 2>/dev/null || true; "
            "ip route flush table 100 2>/dev/null || true"
        )
        phone.sh(
            "pkill -f /data/local/tmp/iperf3 2>/dev/null || true; "
            "rm -f /data/local/tmp/iperf3 /data/local/tmp/iperf3.pid /data/local/tmp/curl_*.out /data/local/tmp/fb_*; "
            "svc power stayon false"
        )

    json_path = out_dir / "results.json"
    md_path = out_dir / "summary.md"
    json_path.write_text(json.dumps(results, indent=2, ensure_ascii=False), encoding="utf-8")
    write_markdown_summary(md_path, results)
    log(f"Done! Wrote {json_path} and {md_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
