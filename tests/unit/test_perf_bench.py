"""Host-only unit tests for tools/devkit/perf_bench.py parsers and A/B comparator."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))
import perf_bench  # noqa: E402


class PerfBenchUnitTests(unittest.TestCase):
    def test_proc_stat_parse_and_diff(self) -> None:
        before = perf_bench.parse_proc_stat(
            "cpu  100 0 100 800 0 10 20 0\n"
            "cpu0 50 0 50 400 0 10 10 0\n"
            "cpu1 50 0 50 400 0 0 10 0\n"
        )
        after = perf_bench.parse_proc_stat(
            "cpu  110 0 140 950 0 20 30 0\n"
            "cpu0 55 0 70 465 0 20 10 0\n"
            "cpu1 55 0 70 485 0 0 20 0\n"
        )
        diff = perf_bench.diff_proc_stat(before, after)
        self.assertEqual(diff["cpu0"]["busy_pct"], 35.0)
        self.assertEqual(diff["cpu0"]["irq_pct"], 10.0)
        self.assertEqual(diff["cpu1"]["softirq_pct"], 8.33)
        self.assertEqual(diff["cpu1"]["idle_pct"], 70.83)

    def test_proc_interrupts_parse_and_diff(self) -> None:
        before = perf_bench.parse_proc_interrupts(
            " 184:    100      0      0    200    GICv3 488 Level MED_RX_IRQ\n"
            " 189:    500      0      0      0    GICv3 440 Level 15100000.ethernet\n"
            " 212:   1000      0      0      0    MTK3-PCI-MSI 0 Edge mt7996e\n"
            " 999:     10     10     10     10    GICv3 100 Level unrelated_irq\n"
        )
        after = perf_bench.parse_proc_interrupts(
            " 184:    100      0      0    700    GICv3 488 Level MED_RX_IRQ\n"
            " 189:    500      0    300      0    GICv3 440 Level 15100000.ethernet\n"
            " 212:   1000      0      0      0    MTK3-PCI-MSI 0 Edge mt7996e\n"
        )
        self.assertNotIn("999:unrelated_irq", before)
        delta = perf_bench.diff_proc_interrupts(before, after)
        self.assertEqual(delta, {
            "184:MED_RX_IRQ": [0, 0, 0, 500],
            "189:15100000.ethernet": [0, 0, 300, 0],
        })

    def test_parse_ping_output(self) -> None:
        sample = (
            "PING 192.0.2.1 (192.0.2.1) 56(84) bytes of data.\n"
            "64 bytes from 192.0.2.1: icmp_seq=1 ttl=64 time=2.0 ms\n"
            "64 bytes from 192.0.2.1: icmp_seq=2 ttl=64 time=4.0 ms\n"
            "64 bytes from 192.0.2.1: icmp_seq=3 ttl=64 time=6.0 ms\n"
            "64 bytes from 192.0.2.1: icmp_seq=4 ttl=64 time=10.0 ms\n"
            "--- 192.0.2.1 ping statistics ---\n"
            "5 packets transmitted, 4 received, 20% packet loss, time 800ms\n"
        )
        res = perf_bench.parse_ping_output(sample)
        self.assertEqual(res["tx"], 5)
        self.assertEqual(res["rx"], 4)
        self.assertEqual(res["loss_pct"], 20.0)
        self.assertEqual(res["min_ms"], 2.0)
        self.assertEqual(res["p50_ms"], 5.0)
        self.assertEqual(res["max_ms"], 10.0)
        self.assertAlmostEqual(res["jitter_ms"], 2.667, places=3)

    def test_parse_iperf3_json_tcp_udp_and_error(self) -> None:
        tcp_raw = "noise\n" + json.dumps({
            "end": {
                "sum_sent": {"bits_per_second": 950_000_000, "retransmits": 2},
                "sum_received": {"bits_per_second": 948_500_000},
                "cpu_utilization_percent": {"host_total": 12.34, "remote_total": 34.56},
            }
        })
        tcp = perf_bench.parse_iperf3_json(tcp_raw)
        self.assertEqual(tcp["sent_mbps"], 950.0)
        self.assertEqual(tcp["recv_mbps"], 948.5)
        self.assertEqual(tcp["retransmits"], 2)
        self.assertEqual(tcp["host_cpu_pct"], 12.3)

        udp_raw = json.dumps({
            "end": {
                "sum": {
                    "bits_per_second": 260_000_000,
                    "jitter_ms": 0.0654,
                    "lost_packets": 5,
                    "packets": 1000,
                    "lost_percent": 0.5,
                }
            }
        })
        udp = perf_bench.parse_iperf3_json(udp_raw, udp=True)
        self.assertEqual(udp["mbps"], 260.0)
        self.assertEqual(udp["lost_percent"], 0.5)

        err = perf_bench.parse_iperf3_json(json.dumps({"error": "connection refused"}))
        self.assertEqual(err, {"error": "connection refused"})
        no_json = perf_bench.parse_iperf3_json("plain text failure")
        self.assertIn("error", no_json)

    def test_format_ab_comparison_and_cli(self) -> None:
        base = {
            "meta": {"firmware_version": "alpha.3", "timestamp": "t0"},
            "dim2_wired_lan": {
                "wired_lan_tcp_dl_4": {
                    "result": {"recv_mbps": 894.0},
                    "cpu_delta": {
                        "cpu0": {"busy_pct": 44.7, "softirq_pct": 2.7},
                        "cpu1": {"busy_pct": 17.3, "softirq_pct": 0.3},
                        "cpu2": {"busy_pct": 98.1, "softirq_pct": 96.3},
                        "cpu3": {"busy_pct": 16.6, "softirq_pct": 0.1},
                    },
                    "irq_delta": {"189:15100000.ethernet": [40000, 0, 0, 0]},
                }
            },
            "dim3_latency": {
                "wifi_loaded_dl_to_router": {"p50_ms": 19.5, "p95_ms": 62.3, "max_ms": 124.0}
            },
            "dim5_fallback": {"wanprobe_failover_s": 13.63},
        }
        cur = {
            "meta": {"firmware_version": "alpha.4", "timestamp": "t1"},
            "dim2_wired_lan": {
                "wired_lan_tcp_dl_4": {
                    "result": {"recv_mbps": 948.0},
                    "cpu_delta": {
                        "cpu0": {"busy_pct": 12.0, "softirq_pct": 0.5},
                        "cpu1": {"busy_pct": 15.0, "softirq_pct": 0.5},
                        "cpu2": {"busy_pct": 62.0, "softirq_pct": 40.0},
                        "cpu3": {"busy_pct": 10.0, "softirq_pct": 0.2},
                    },
                    "irq_delta": {"189:15100000.ethernet": [0, 0, 40000, 0]},
                }
            },
            "dim3_latency": {
                "wifi_loaded_dl_to_router": {"p50_ms": 10.2, "p95_ms": 28.1, "max_ms": 45.0}
            },
            "dim5_fallback": {"wanprobe_failover_s": 2.4},
        }
        md = perf_bench.format_ab_comparison(base, cur)
        self.assertIn("Wired LAN TCP DL (-P 4)", md)
        self.assertIn("+54.00 Mbps", md)
        self.assertIn("better", md)
        self.assertIn("189:15100000.ethernet", md)

        with tempfile.TemporaryDirectory() as tmp:
            bpath = Path(tmp) / "b.json"
            cpath = Path(tmp) / "c.json"
            bpath.write_text(json.dumps(base), encoding="utf-8")
            cpath.write_text(json.dumps(cur), encoding="utf-8")
            rc = perf_bench.main(["--compare", str(bpath), str(cpath)])
            self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
