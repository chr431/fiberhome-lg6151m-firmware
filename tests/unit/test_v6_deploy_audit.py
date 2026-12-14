#!/usr/bin/env python3
"""Host unit tests for V6 boot_audit and deploy (PR-7.1)."""
from __future__ import annotations

import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import boot_audit  # noqa: E402
import deploy  # noqa: E402

CLEAN_PROBE = """===RELEASE===
version=6.0.0-alpha.1.dev.1
===BOOT_ID===
11111111-2222-3333-4444-555555555555
===CMDLINE===
console=ttyS0,921600n1 root=/dev/mmcblk0p26
===UPGRADE_STATUS===
slot=a version=6.0.0-alpha.1.dev.1 pending=none
===UBUS_SERVICES===
{"lg6151m_fan": {"instances": {"instance1": {"running": true}}}, "lg6151m_modemd": {"instances": {"instance1": {"running": true}}}}
===LEDS===
8
===WWAN0===
3: wwan0: <POINTOPOINT,MULTICAST,NOARP,UP,LOWER_UP> mtu 1500
    inet 10.0.0.2/32 scope global wwan0
===LUCI===
LUCI_OK
"""


class V6BootAuditTests(unittest.TestCase):
    def test_clean_v6_snapshot_passes(self):
        checks, rows, boot_id, slot = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE, "6.0.0-alpha.1.dev.1"
        )
        self.assertEqual(boot_id, "11111111-2222-3333-4444-555555555555")
        self.assertEqual(slot, "a")
        self.assertEqual(rows, [])
        self.assertEqual(boot_audit.judge(checks), "ok")

    def test_version_mismatch_and_crashed_procd_service_fail(self):
        bad_svcs = json.dumps({
            "lg6151m_fan": {"instances": {"instance1": {"running": False}}},
        })
        probe = CLEAN_PROBE.replace("version=6.0.0-alpha.1.dev.1", "version=6.0.0-other").replace(
            '{"lg6151m_fan": {"instances": {"instance1": {"running": true}}}, "lg6151m_modemd": {"instances": {"instance1": {"running": true}}}}',
            bad_svcs,
        )
        checks, rows, _boot_id, _slot = boot_audit.parse_v6_snapshot(
            probe, "6.0.0-alpha.1.dev.1"
        )
        self.assertIn("procd.lg6151m=down (lg6151m_fan)", rows)
        self.assertEqual(
            boot_audit.judge(checks, severe=("release.version", "procd.lg6151m")),
            "failed",
        )

    def test_skip_rows_exempts_modem_wwan(self):
        no_wwan = CLEAN_PROBE.replace("inet 10.0.0.2/32 scope global wwan0", "")
        checks, rows, _boot_id, _slot = boot_audit.parse_v6_snapshot(
            no_wwan, "6.0.0-alpha.1.dev.1", skip_rows=("modem.wwan",)
        )
        self.assertEqual(rows, [])
        self.assertEqual(boot_audit.judge(checks), "ok")


class V6DeployTests(unittest.TestCase):
    def test_missing_sysupgrade_refuses_with_exit_2(self):
        with tempfile.TemporaryDirectory() as td:
            missing = Path(td) / "nope.tar"
            rc = deploy.main(["--v6", "--sysupgrade", str(missing)])
            self.assertEqual(rc, 2)

    def test_refuses_before_reboot_when_apply_fails(self):
        with tempfile.TemporaryDirectory() as td:
            tar_path = Path(td) / "sysupgrade.tar"
            tar_path.write_bytes(b"placeholder")
            args = mock.MagicMock(
                v6=True,
                sysupgrade=str(tar_path),
                version="6.0.0-alpha.1.dev.1",
                skip_rows="",
                host="",
                user="root",
                bar="down",
                dry_run=False,
                rootfs="",
                boot="",
                deadline=None,
                timeout_apply=30.0,
                no_commit=False,
            )

            def fake_sh(cmd, _log, _timeout=None):
                return subprocess.CompletedProcess(cmd, 0, stdout="acquired", stderr="")

            def fake_ssh(cmd, _log, _timeout=None, host=None):
                if "lg6151m-upgrade status" in cmd:
                    return subprocess.CompletedProcess(cmd, 0, stdout="slot=a version=6.0.0-alpha.1.dev.1\n", stderr="")
                if "lg6151m-upgrade apply" in cmd:
                    return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="FAIL: floor rejected\n")
                return subprocess.CompletedProcess(cmd, 0, stdout="ok\n", stderr="")

            with mock.patch.object(deploy.boot_audit, "sh", side_effect=fake_sh), \
                 mock.patch.object(deploy, "sh", side_effect=fake_sh), \
                 mock.patch.object(deploy, "ssh", side_effect=fake_ssh), \
                 mock.patch.object(deploy.device_lock, "Heartbeat") as hb:
                hb.return_value.__enter__.return_value = hb.return_value
                hb.return_value.__exit__.return_value = None
                rc = deploy.deploy_v6(args)
            self.assertEqual(rc, 1)

    def test_apply_reached_reboot_recognizes_v6_message_on_windows_ssh_drop(self):
        self.assertTrue(
            deploy.apply_reached_the_reboot(
                4294967295,
                "lg6151m-upgrade: upgrade staged on slot b; rebooting\n",
            )
        )
        self.assertFalse(
            deploy.apply_reached_the_reboot(
                4294967295,
                "lg6151m-upgrade: FAIL: signature verification failed\n",
            )
        )

    def test_v6_port_surface_check_allows_baseline_and_refuses_exposed_ports(self):
        good_ports = (
            "===PORTS===\n"
            "tcp        0      0 192.168.9.1:53          0.0.0.0:*               LISTEN      100/dnsmasq\n"
            "tcp        0      0 0.0.0.0:22              0.0.0.0:*               LISTEN      101/dropbear\n"
            "tcp        0      0 0.0.0.0:80              0.0.0.0:*               LISTEN      102/uhttpd\n"
            "udp        0      0 :::547                  :::*                                103/odhcpd\n"
        )
        checks, rows, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + good_ports, "6.0.0-alpha.1.dev.1"
        )
        self.assertEqual(rows, [])
        self.assertEqual(boot_audit.judge(checks), "ok")

        bad_ports = (
            "===PORTS===\n"
            "tcp        0      0 169.254.9.1:53          0.0.0.0:*               LISTEN      100/dnsmasq\n"
            "tcp        0      0 0.0.0.0:9999            0.0.0.0:*               LISTEN      999/rogue\n"
        )
        checks_bad, rows_bad, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + bad_ports, "6.0.0-alpha.1.dev.1"
        )
        self.assertTrue(any("port.surface=exposed" in r for r in rows_bad), rows_bad)
        self.assertIn(("port.surface", "ok", "dns_exposed:169.254.9.1:53,unexpected:0.0.0.0:9999"), checks_bad)

    def test_v6_committed_slot_ignores_exited_trial_service(self):
        svcs = json.dumps({
            "lg6151m_fan": {"instances": {"instance1": {"running": True}}},
            "lg6151m_trial": {"instances": {"instance1": {"running": False}}},
        })
        base = CLEAN_PROBE.replace(
            '{"lg6151m_fan": {"instances": {"instance1": {"running": true}}}, "lg6151m_modemd": {"instances": {"instance1": {"running": true}}}}',
            svcs,
        )
        committed_probe = base.replace(
            "slot=a version=6.0.0-alpha.1.dev.1 pending=none",
            "slot=b state=committed version=6.0.0-alpha.1.dev.1",
        )
        checks_ok, rows_ok, _b, _s = boot_audit.parse_v6_snapshot(
            committed_probe, "6.0.0-alpha.1.dev.1"
        )
        self.assertEqual(rows_ok, [])
        self.assertEqual(boot_audit.judge(checks_ok), "ok")

        pending_probe = base.replace(
            "slot=a version=6.0.0-alpha.1.dev.1 pending=none",
            "slot=b state=pending version=6.0.0-alpha.1.dev.1",
        )
        checks_fail, rows_fail, _b, _s = boot_audit.parse_v6_snapshot(
            pending_probe, "6.0.0-alpha.1.dev.1"
        )
        self.assertIn("procd.lg6151m=down (lg6151m_trial)", rows_fail)
        self.assertEqual(boot_audit.judge(checks_fail, severe=("procd.lg6151m",)), "failed")

    def test_v6_port_surface_allows_ephemeral_udp_for_client_daemons_only(self):
        ok_ephem = (
            "===PORTS===\n"
            "udp        0      0 :::40730                :::*                                4757/dnsmasq\n"
            "udp        0      0 0.0.0.0:51234           0.0.0.0:*                           200/odhcp6c\n"
            "udp        0      0 :::40571                :::*                                4176/ntpd\n"
        )
        checks, rows, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + ok_ephem, "6.0.0-alpha.1.dev.1"
        )
        self.assertEqual(rows, [])
        self.assertEqual(boot_audit.judge(checks), "ok")

        bad_ephem = (
            "===PORTS===\n"
            "udp        0      0 :::40730                :::*                                999/rogue\n"
            "tcp        0      0 0.0.0.0:40730           0.0.0.0:*               LISTEN      100/dnsmasq\n"
        )
        checks_bad, rows_bad, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + bad_ephem, "6.0.0-alpha.1.dev.1"
        )
        self.assertTrue(any("port.surface=exposed" in r for r in rows_bad), rows_bad)
        self.assertIn(("port.surface", "ok", "unexpected:0.0.0.0:40730,unexpected::::40730"), checks_bad)

    def test_audit_v6_retries_plane_pending_until_modem_up(self):
        pending = CLEAN_PROBE.replace("inet 10.0.0.2/32 scope global wwan0", "")
        calls = [
            subprocess.CompletedProcess(["ssh"], 0, stdout=pending, stderr=""),
            subprocess.CompletedProcess(["ssh"], 0, stdout=CLEAN_PROBE, stderr=""),
        ]
        with mock.patch.object(boot_audit, "ssh", side_effect=calls), \
             mock.patch.object(boot_audit.time, "sleep") as slp:
            res = boot_audit.audit_v6("6.0.0-alpha.1.dev.1", io.StringIO(), settle_s=30.0, poll_s=1.0)
        self.assertEqual(res["verdict"], "ok")
        self.assertEqual(slp.call_count, 1)

    def test_audit_v6_retries_procd_starting_within_settle_window(self):
        starting = CLEAN_PROBE.replace(
            '{"lg6151m_fan": {"instances": {"instance1": {"running": true}}}, "lg6151m_modemd": {"instances": {"instance1": {"running": true}}}}',
            '{"lg6151m_fan": {"instances": {"instance1": {"running": true}}}, "lg6151m_modem": {"instances": {"modem_watch": {"running": false}}}}',
        )
        calls = [
            subprocess.CompletedProcess(["ssh"], 0, stdout=starting, stderr=""),
            subprocess.CompletedProcess(["ssh"], 0, stdout=CLEAN_PROBE, stderr=""),
        ]
        with mock.patch.object(boot_audit, "ssh", side_effect=calls), \
             mock.patch.object(boot_audit.time, "sleep") as slp:
            res = boot_audit.audit_v6("6.0.0-alpha.1.dev.1", io.StringIO(), settle_s=30.0, poll_s=1.0)
        self.assertEqual(res["verdict"], "ok")
        self.assertEqual(slp.call_count, 1)

    def test_v6_watchdog_and_thermal_checks(self):
        ok_hw = (
            "===WATCHDOG===\n"
            "identity=mtk-wdt\n"
            "state=active\n"
            "timeout=30\n"
            '{"status":"running","timeout":30,"frequency":5,"magicclose":false}\n'
            "===HWMON===\n"
            "hw.temp_max=53729\n"
            "hw.zones=13\n"
            "hw.temp_ok=1\n"
        )
        checks, rows, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + ok_hw, "6.0.0-alpha.1.dev.1"
        )
        self.assertEqual(rows, [])
        self.assertIn(("hw.watchdog", "ok", "ok"), checks)
        self.assertIn(("hw.thermal", "ok", "ok"), checks)
        self.assertEqual(boot_audit.judge(checks), "ok")

        bad_hw = (
            "===WATCHDOG===\n"
            "identity=mtk-wdt\n"
            "state=active\n"
            "timeout=30\n"
            '{"status":"stopped","timeout":30,"frequency":5,"magicclose":false}\n'
            "===HWMON===\n"
            "hw.temp_max=95000\n"
            "hw.zones=13\n"
            "hw.temp_ok=0\n"
        )
        checks_bad, rows_bad, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + bad_hw, "6.0.0-alpha.1.dev.1"
        )
        self.assertIn("hw.watchdog=stopped(stopped)", rows_bad)
        self.assertIn("hw.thermal=temp_ok=0,zones=13", rows_bad)
        self.assertEqual(
            boot_audit.judge(checks_bad, severe=("hw.watchdog", "hw.thermal")),
            "failed",
        )

        checks_skip, rows_skip, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + bad_hw,
            "6.0.0-alpha.1.dev.1",
            skip_rows=("hw.watchdog", "hw.thermal"),
        )
        self.assertEqual(rows_skip, [])
        self.assertEqual(boot_audit.judge(checks_skip), "ok")

    def test_v6_time_ntp_check(self):
        ok_time = (
            "===TIME===\n"
            "synced=1\n"
            "state=synced\n"
            "ntpd_running=1\n"
            "ntp_enabled=1\n"
            "enable_server=0\n"
        )
        checks, rows, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + ok_time, "6.0.0-alpha.1.dev.1"
        )
        self.assertEqual(rows, [])
        self.assertIn(("time.ntp", "ok", "ok"), checks)
        self.assertEqual(boot_audit.judge(checks), "ok")

        down_time = (
            "===TIME===\n"
            "synced=0\n"
            "state=unsync\n"
            "ntpd_running=0\n"
            "enable_server=0\n"
        )
        checks_down, rows_down, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + down_time, "6.0.0-alpha.1.dev.1"
        )
        self.assertIn("time.ntp=ntpd_down", rows_down)
        self.assertEqual(boot_audit.judge(checks_down, severe=("time.ntp",)), "failed")

        srv_time = (
            "===TIME===\n"
            "synced=1\n"
            "state=synced\n"
            "ntpd_running=1\n"
            "enable_server=1\n"
        )
        _c, rows_srv, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + srv_time, "6.0.0-alpha.1.dev.1"
        )
        self.assertIn("time.ntp=server_exposed", rows_srv)

        _cs, rows_skip, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + down_time, "6.0.0-alpha.1.dev.1", skip_rows=("time.ntp",)
        )
        self.assertEqual(rows_skip, [])

    def test_v6_wanprobe_check(self):
        ok_wp = (
            "===WANPROBE===\n"
            "primary_state=down\n"
            "active_uplink=wwan\n"
        )
        checks, rows, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + ok_wp, "6.0.0-alpha.1.dev.1"
        )
        self.assertEqual(rows, [])
        self.assertIn(("net.wanprobe", "ok", "ok"), checks)
        self.assertEqual(boot_audit.judge(checks), "ok")

        bad_wp = (
            "===WANPROBE===\n"
            "primary_state=bogus\n"
            "active_uplink=wwan\n"
        )
        _cb, rows_bad, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + bad_wp, "6.0.0-alpha.1.dev.1"
        )
        self.assertIn("net.wanprobe=invalid_state(bogus)", rows_bad)

        _cs, rows_skip, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + bad_wp, "6.0.0-alpha.1.dev.1", skip_rows=("net.wanprobe",)
        )
        self.assertEqual(rows_skip, [])

    def test_v6_service_health_check(self):
        ok_hl = (
            "===HEALTH===\n"
            '{"schema":"lg6151m.health.v1","bus":"ubus","overall":"ok","counts":{"ok":9,"degraded":0,"down":0}}\n'
        )
        checks, rows, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + ok_hl, "6.0.0-alpha.1.dev.1"
        )
        self.assertEqual(rows, [])
        self.assertIn(("service.health", "ok", "ok"), checks)
        self.assertEqual(boot_audit.judge(checks), "ok")

        down_hl = (
            "===HEALTH===\n"
            '{"schema":"lg6151m.health.v1","bus":"ubus","overall":"down","counts":{"ok":8,"degraded":0,"down":1}}\n'
        )
        _cd, rows_down, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + down_hl, "6.0.0-alpha.1.dev.1"
        )
        self.assertIn("service.health=down(down)", rows_down)

        _cs, rows_skip, _b, _s = boot_audit.parse_v6_snapshot(
            CLEAN_PROBE + down_hl, "6.0.0-alpha.1.dev.1", skip_rows=("service.health",)
        )
        self.assertEqual(rows_skip, [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
