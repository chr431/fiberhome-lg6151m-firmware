"""Unit, ACL, validation-refusal, and first-boot-gate tests for luci.lg6151m RPCD (ADR-0064)."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.needs('sh')


import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LUCI_FEED = ROOT / "openwrt" / "feed" / "luci-app-lg6151m"
RPCD_BIN = LUCI_FEED / "root" / "usr" / "libexec" / "rpcd" / "luci.lg6151m"
ACL_FILE = LUCI_FEED / "root" / "usr" / "share" / "rpcd" / "acl.d" / "luci-app-lg6151m.json"
VIEWS_DIR = LUCI_FEED / "htdocs" / "luci-static" / "resources" / "view"
FIRSTBOOT_BIN = ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files" / "usr" / "sbin" / "lg6151m-firstboot-auth"
SH = shutil.which("sh")

EXPECTED_READ = {
    "slot_status", "thermal_fan", "modem_status", "upgrade_status",
    "modem_cells", "modem_config_get", "sms_list", "usb_status",
    "offload_status", "speedtest_client_info",
}
EXPECTED_WRITE = {
    "slot_commit", "slot_rollback", "modem_redial", "modem_config_set",
    "modem_reattach", "sms_send", "sms_delete", "usb_mode_set",
    "offload_set", "speedtest_start", "speedtest_stop",
}


def msys_path(path: Path | str) -> str:
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return f"/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


@unittest.skipIf(SH is None, "no POSIX sh available")
class V6ModemRpcdTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="v6-rpcd-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

        self.stubs = self.tmp / "stubs"
        self.stubs.mkdir()
        self.calls = self.tmp / "calls.log"
        self.run_dir = self.tmp / "run"
        self.run_dir.mkdir()
        self.upd_dir = self.tmp / "upd"
        self.upd_dir.mkdir()
        self.modem_doc = self.tmp / "etc" / "modem.json"
        self.modem_doc.parent.mkdir()
        self.modem_doc.write_text('{"network_mode":"auto"}\n', encoding="utf-8", newline="\n")
        self.modem_log = self.tmp / "modem-up.log"
        self.modem_log.write_text("12:00:00 bearer wwan0 10.0.0.2/29 gw=10.0.0.1 csq=+CSQ: 22,99\n", encoding="utf-8", newline="\n")

        self.shadow = self.tmp / "shadow"
        self.shadow.write_text("root:$6$saltsalt$0123456789abcdef:19000:0:99999:7:::\n", encoding="utf-8", newline="\n")
        self.flag = self.tmp / "firstboot.pending"

        self.cmdline = self.tmp / "cmdline"
        self.cmdline.write_text("console=ttyS0 bootslot=a root=/dev/mmcblk0p26\n", encoding="utf-8", newline="\n")
        self.p1 = self.tmp / "p1"
        buf = bytearray(4096)
        buf[2060:2070] = bytes.fromhex("0f000100000e00010000")
        self.p1.write_bytes(bytes(buf))

        self.thermal = self.tmp / "thermal"
        (self.thermal / "thermal_zone0").mkdir(parents=True)
        (self.thermal / "thermal_zone0" / "temp").write_text("48500\n", encoding="utf-8")
        self.hwmon = self.tmp / "hwmon"
        (self.hwmon / "hwmon0").mkdir(parents=True)
        (self.hwmon / "hwmon0" / "pwm1").write_text("128\n", encoding="utf-8")
        (self.hwmon / "hwmon0" / "fan1_input").write_text("3200\n", encoding="utf-8")
        self.watchdog = self.tmp / "watchdog0"
        self.watchdog.mkdir(parents=True)
        (self.watchdog / "identity").write_text("mtk-wdt\n", encoding="utf-8")
        (self.watchdog / "state").write_text("active\n", encoding="utf-8")
        (self.watchdog / "timeout").write_text("30\n", encoding="utf-8")

        self.ccci = self.tmp / "ccci_boot"
        self.ccci.write_text("md1:4\n", encoding="utf-8")
        self.sys_net = self.tmp / "sys_net"
        (self.sys_net / "wwan0").mkdir(parents=True)
        (self.sys_net / "wwan0" / "flags").write_text("0x1\n", encoding="utf-8")
        (self.sys_net / "usb0").mkdir(parents=True)
        (self.sys_net / "usb0" / "address").write_text(":".join(["02", "00", "00", "00", "00", "01"]) + "\n", encoding="utf-8")
        self.udc = self.tmp / "udc"
        (self.udc / "11201000.usb").mkdir(parents=True)
        self.usb_conf = self.tmp / "usb.conf"
        self.usb_conf.write_text("lan_bridge=0\n", encoding="utf-8")

        # Tool stubs
        self._stub("ip", '#!/bin/sh\necho "2: wwan0    inet 10.0.0.2/29 scope global wwan0"\n')
        self._stub(
            "modemd",
            '#!/bin/sh\n'
            'printf "modemd %s\\n" "$*" >> "$LG_TEST_CALLS"\n'
            'case "$*" in\n'
            '  *"--query cells"*) printf "serving band=N78 pci=11 arfcn=627264 rsrp=-85 sinr=20 rsrq=-10 tac=1 ta=2 plmn=46000\\n" ;;\n'
            '  *"--query band"*) printf "band.rat=5 band=N78 arfcn=627264 cqi=12 bw=100M\\n" ;;\n'
            '  *"doc show"*) printf "{\\"act\\":2,\\"erat\\":7,\\"endc\\":1,\\"cell_locked\\":false}\\n" ;;\n'
            '  *"doc check"*) grep -q \'"bad"\' "$3" && { echo \'{"ok":false,"error":"rejected by doc check"}\'; exit 1; }; echo \'{"ok":true}\' ;;\n'
            '  *"doc apply"*) echo \'{"ok":true,"reattach":false}\' ;;\n'
            '  *"sms list"*) echo \'{"schema":"lg6151m.sms.list.v1","ok":true,"messages":[]}\' ;;\n'
            '  *"sms send"*) echo \'{"schema":"lg6151m.sms.send.v1","ok":true,"sent":1}\' ;;\n'
            '  *"sms delete"*) echo \'{"schema":"lg6151m.sms.delete.v1","ok":true,"deleted":1}\' ;;\n'
            'esac\n',
        )
        self._stub("slot", '#!/bin/sh\nprintf "bootctrl=0f000100000e00010000\\nslot_a=pri:0x0f try:0x00 succ:0x01\\nslot_b=pri:0x0e try:0x00 succ:0x01\\n"\n')
        self._stub("upgrade", '#!/bin/sh\nprintf "upgrade %s\\n" "$*" >> "$LG_TEST_CALLS"\ncase "$1" in status) printf "running=6.0.0-alpha.1\\nfloor=6.0.0-alpha.1\\nactive_slot=a\\ntrial=none\\n";; *) echo "OK";; esac\n')
        self._stub("usb-apply", '#!/bin/sh\nprintf "usb-apply %s\\n" "$*" >> "$LG_TEST_CALLS"\nprintf \'{"ok":true,"mode":"%s"}\\n\' "$([ "$1" = 1 ] && echo lan_bridge || echo oob)"\n')
        self._stub("offload-apply", '#!/bin/sh\nprintf "offload-apply %s\\n" "$*" >> "$LG_TEST_CALLS"\nif [ "$1" = "status" ]; then printf \'{"ok":true,"hw_flow_configured":true,"hw_flow_active":true,"wed_mode_configured":"tx","wed_mode_active":"tx","reboot_required":false}\\n\'; else printf \'{"ok":true,"hw_flow_configured":%s,"wed_mode_configured":"%s","reboot_required":false}\\n\' "$([ "$2" = 1 ] && echo true || echo false)" "$3"; fi\n')
        self._stub("speedtest-ctl", '#!/bin/sh\nprintf "speedtest-ctl %s\\n" "$*" >> "$LG_TEST_CALLS"\nm_fake="02"":00:00:00:00:02"\ncase "$1" in\n  start) proto="http"; [ "${2:-}" = "--prefer-https" ] && proto="https"; printf \'{"ok":true,"proto":"%s","port":18080,"token":"0123456789abcdef0123456789abcdef","ttl_s":120,"idle_timeout_s":30}\\n\' "$proto" ;;\n  client-info) printf \'{"ok":true,"ip":"%s","mac":"%s","type":"wired","iface":"eth0","ssid":"","band":"","signal_dbm":null,"tx_bitrate_mbps":"","rx_bitrate_mbps":"","speed_mbps":1000,"duplex":"full"}\\n\' "$2" "$m_fake" ;;\n  *) printf \'{"ok":true,"stopped":true}\\n\' ;;\nesac\n')
        self._stub("ifup", '#!/bin/sh\nprintf "ifup %s\\n" "$*" >> "$LG_TEST_CALLS"\n')

    def _stub(self, name: str, body: str) -> Path:
        p = self.stubs / name
        p.write_text(body, encoding="utf-8", newline="\n")
        p.chmod(0o755)
        return p

    def _call(self, action: str, method: str = "", stdin_data: str = "", **extra: str) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env.update({
            "LG_COMMON_SH": msys_path(ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files" / "lib" / "lg6151m" / "common.sh"),
            "PATH": f"{msys_path(self.stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
            "LG_RUN_DIR": msys_path(self.run_dir),
            "LG_MODEMD": msys_path(self.stubs / "modemd"),
            "LG_MODEM_DOC": msys_path(self.modem_doc),
            "LG_MODEM_LOG": msys_path(self.modem_log),
            "LG_SLOT_BIN": msys_path(self.stubs / "slot"),
            "LG_UPGRADE_BIN": msys_path(self.stubs / "upgrade"),
            "LG_FIRSTBOOT_BIN": msys_path(FIRSTBOOT_BIN),
            "LG_USB_APPLY": msys_path(self.stubs / "usb-apply"),
            "LG_OFFLOAD_APPLY": msys_path(self.stubs / "offload-apply"),
            "LG_SPEEDTEST_CTL": msys_path(self.stubs / "speedtest-ctl"),
            "LG_IFUP_BIN": msys_path(self.stubs / "ifup"),
            "LG_SHADOW": msys_path(self.shadow),
            "LG_FIRSTBOOT_FLAG": msys_path(self.flag),
            "LG_CMDLINE": msys_path(self.cmdline),
            "LG_P1": msys_path(self.p1),
            "LG_UPDATE_DIR": msys_path(self.upd_dir),
            "LG_UDC": msys_path(self.udc),
            "LG_SYS_NET": msys_path(self.sys_net),
            "LG_THERMAL_ROOT": msys_path(self.thermal),
            "LG_HWMON_ROOT": msys_path(self.hwmon),
            "LG_WATCHDOG_ROOT": msys_path(self.watchdog),
            "LG_CCCI_BOOT": msys_path(self.ccci),
            "LG_USB_CONF": msys_path(self.usb_conf),
            "LG_JSHN": "/nonexistent-jshn",
            "LG_RPCD_SYNC": "1",
            "LG_TEST_CALLS": msys_path(self.calls),
        })
        env.update(extra)
        argv = [SH, msys_path(RPCD_BIN), action] + ([method] if method else [])
        return subprocess.run(argv, input=stdin_data, env=env, capture_output=True, text=True, timeout=15)

    def test_acl_matches_list_exactly_and_no_secure_context_web_apis(self) -> None:
        acl = json.loads(ACL_FILE.read_text(encoding="utf-8"))
        self.assertNotIn("unauthenticated", acl)
        ubus_r = set(acl["luci-app-lg6151m"]["read"]["ubus"]["luci.lg6151m"])
        ubus_w = set(acl["luci-app-lg6151m"]["write"]["ubus"]["luci.lg6151m"])
        self.assertEqual(ubus_r, EXPECTED_READ)
        self.assertEqual(ubus_w, EXPECTED_WRITE)

        r_list = self._call("list")
        self.assertEqual(r_list.returncode, 0, r_list.stderr)
        listed = set(json.loads(r_list.stdout).keys())
        self.assertEqual(listed, EXPECTED_READ | EXPECTED_WRITE)

        # Ensure zero secure-context-only Web APIs in shipped JS views (ADR-0064 decision 8).
        bad_re = re.compile(r"\b(?:navigator\.clipboard|crypto\.subtle|navigator\.serviceWorker|navigator\.credentials|window\.Notification|new\s+Notification|navigator\.geolocation|navigator\.mediaDevices|navigator\.bluetooth|navigator\.usb|navigator\.hid|navigator\.serial|showOpenFilePicker|isSecureContext)\b")
        for js in sorted(VIEWS_DIR.rglob("*.js")):
            self.assertEqual(bad_re.findall(js.read_text(encoding="utf-8")), [], f"secure-context API in {js}")

    def test_firstboot_gate_blocks_all_16_methods_until_password_set(self) -> None:
        self.flag.write_text("", encoding="utf-8")
        for method in sorted(EXPECTED_READ | EXPECTED_WRITE):
            with self.subTest(method=method):
                res = self._call("call", method, "{}")
                self.assertEqual(res.returncode, 0, res.stderr)
                data = json.loads(res.stdout)
                self.assertFalse(data["ok"])
                self.assertIn("first-boot root password", data["error"])
        self.assertFalse(self.calls.exists())

    def test_all_8_read_methods_return_valid_json(self) -> None:
        expectations = {
            "slot_status": lambda d: d["active_slot"] == "a" and len(d["bootctrl"]) == 20,
            "thermal_fan": lambda d: (
                d["max_temp_mc"] == 48500
                and d["pwm"] == 128
                and d["rpm"] == 3200
                and d["wdt_identity"] == "mtk-wdt"
                and d["wdt_state"] == "active"
                and d["wdt_timeout"] == 30
            ),
            "modem_status": lambda d: d["md1_state"] == "4" and d["wwan0_up"] == 1 and "10.0.0.2/29" in d["wwan0_ip4"],
            "upgrade_status": lambda d: d["running_version"] == "6.0.0-alpha.1" and d["active_slot"] == "a",
            "modem_cells": lambda d: d["ok"] and d["cells"][0]["band"] == "N78" and d["bands"][0]["cqi"] == 12,
            "modem_config_get": lambda d: d["ok"] and d["live"]["act"] == 2 and d["saved"]["network_mode"] == "auto",
            "sms_list": lambda d: d["ok"] and d["schema"] == "lg6151m.sms.list.v1",
            "usb_status": lambda d: d["present"] and not d["bridged"] and d["mode"] == "oob",
            "offload_status": lambda d: d["ok"] and d["hw_flow_active"] and d["wed_mode_configured"] == "tx",
        }
        for method, check in expectations.items():
            with self.subTest(method=method):
                res = self._call("call", method)
                self.assertEqual(res.returncode, 0, res.stderr)
                data = json.loads(res.stdout)
                self.assertTrue(check(data), f"{method} returned unexpected {data}")

        # speedtest_client_info accepts valid IP and rejects invalid/injection input
        ci_ok = json.loads(self._call("call", "speedtest_client_info", '{"ip":"192.0.2.10"}').stdout)
        self.assertTrue(ci_ok["ok"])
        self.assertEqual(ci_ok["type"], "wired")
        self.assertEqual(ci_ok["speed_mbps"], 1000)
        for bad_ip in ('{"ip":"-bad"}', '{"ip":"1.2.3.4;id"}', '{"ip":""}'):
            ci_bad = json.loads(self._call("call", "speedtest_client_info", bad_ip).stdout)
            self.assertFalse(ci_bad["ok"], f"accepted invalid ip {bad_ip}")

    def test_write_methods_and_strict_validation_refusals(self) -> None:
        # 1. sms_send validation refusals
        for bad_payload, err_substr in (
            ('{"number":"abc123","text":"hello"}', "invalid recipient number"),
            ('{"number":"-evil","text":"hello"}', "invalid recipient number"),
            ('{"number":"+8613800138000","text":""}', "1..160 characters"),
            ('{"number":"+8613800138000","text":"-opt"}', "cannot begin with -"),
            ('{"number":"+8613800138000","text":"hi\\rthere"}', "control characters"),
        ):
            r = self._call("call", "sms_send", bad_payload)
            data = json.loads(r.stdout)
            self.assertFalse(data["ok"], f"accepted invalid sms_send {bad_payload}")
            self.assertEqual(data["schema"], "lg6151m.sms.send.v1")
            self.assertIn(err_substr, data["error"])
        r_sms_ok = json.loads(self._call("call", "sms_send", '{"number":"+8613800138000","text":"line1\\nline2"}').stdout)
        self.assertTrue(r_sms_ok["ok"])

        # 2. sms_delete validation refusals
        for bad_del in ('{"indices":[]}', '{"indices":["abc"]}', '{"indices":[0]}', '{"indices":[256]}'):
            d = json.loads(self._call("call", "sms_delete", bad_del).stdout)
            self.assertFalse(d["ok"])
            self.assertEqual(d["schema"], "lg6151m.sms.delete.v1")
        self.assertTrue(json.loads(self._call("call", "sms_delete", '{"indices":[1,2]}').stdout)["ok"])

        # 3. modem_config_set bounded & doc-check refusals
        self.assertFalse(json.loads(self._call("call", "modem_config_set", "not-json").stdout)["ok"])
        self.assertFalse(json.loads(self._call("call", "modem_config_set", '{"x":"' + ("a" * 66000) + '"}').stdout)["ok"])
        self.assertFalse(json.loads(self._call("call", "modem_config_set", '{"bad":1}').stdout)["ok"])
        self.assertTrue(json.loads(self._call("call", "modem_config_set", '{"network_mode":"5g_only"}').stdout)["ok"])

        # 4. usb_mode_set validation & success
        self.assertFalse(json.loads(self._call("call", "usb_mode_set", '{"lan_bridge":"maybe"}').stdout)["ok"])
        self.assertTrue(json.loads(self._call("call", "usb_mode_set", '{"lan_bridge":true}').stdout)["ok"])

        # 4b. offload_set validation & success
        self.assertFalse(json.loads(self._call("call", "offload_set", '{"hw_flow":"maybe","wed_mode":"tx"}').stdout)["ok"])
        self.assertFalse(json.loads(self._call("call", "offload_set", '{"hw_flow":true,"wed_mode":"wo"}').stdout)["ok"])
        self.assertTrue(json.loads(self._call("call", "offload_set", '{"hw_flow":true,"wed_mode":"full"}').stdout)["ok"])

        # 4c. speedtest_start / speedtest_stop validation & success
        self.assertFalse(json.loads(self._call("call", "speedtest_start", '{"prefer_https":"maybe"}').stdout)["ok"])
        st_http = json.loads(self._call("call", "speedtest_start", "{}").stdout)
        self.assertTrue(st_http["ok"])
        self.assertEqual(st_http["proto"], "http")
        st_https = json.loads(self._call("call", "speedtest_start", '{"prefer_https":true}').stdout)
        self.assertTrue(st_https["ok"])
        self.assertEqual(st_https["proto"], "https")
        st_stop = json.loads(self._call("call", "speedtest_stop", "{}").stdout)
        self.assertTrue(st_stop["ok"])
        self.assertTrue(st_stop["stopped"])

        # 5. slot_commit, slot_rollback, modem_redial, modem_reattach, unknown method
        self.assertTrue(json.loads(self._call("call", "slot_commit").stdout)["ok"])
        self.assertFalse(json.loads(self._call("call", "slot_rollback").stdout)["ok"])
        (self.upd_dir / "trial").write_text("slot=a\npeer=b\n", encoding="utf-8")
        self.assertTrue(json.loads(self._call("call", "slot_rollback").stdout)["ok"])
        self.assertTrue(json.loads(self._call("call", "modem_redial").stdout)["ok"])
        self.assertTrue(json.loads(self._call("call", "modem_reattach").stdout)["ok"])

        r_unk = self._call("call", "arbitrary_exec", "{}")
        self.assertNotEqual(r_unk.returncode, 0)
        self.assertFalse(json.loads(r_unk.stdout)["ok"])

    def test_modem_cells_deduplicates_bands_preferring_higher_cqi_then_rat(self) -> None:
        self._stub(
            "modemd",
            '#!/bin/sh\n'
            'case "$*" in\n'
            '  *"--query cells"*) printf "serving band=N41 pci=838 arfcn=504990 rsrp=-85 sinr=6 rsrq=-12 tac=1 ta=2 plmn=46000\\n" ;;\n'
            '  *"--query band"*)\n'
            '    printf "band.rat=1 band=N41 arfcn=504990 cqi=5 bw=100M\\n"\n'
            '    printf "band.rat=2 band=N41 arfcn=504990 cqi=8 bw=100M\\n"\n'
            '    printf "band.rat=1 band=N41 arfcn=533070 cqi=10 bw=100M\\n"\n'
            '    printf "band.rat=2 band=N41 arfcn=533070 cqi=10 bw=100M\\n"\n'
            '    ;;\n'
            'esac\n',
        )
        res = self._call("call", "modem_cells")
        self.assertEqual(res.returncode, 0, res.stderr)
        data = json.loads(res.stdout)
        self.assertTrue(data["ok"])
        self.assertEqual(len(data["bands"]), 2)
        self.assertEqual(data["bands"][0], {"rat": 2, "band": "N41", "arfcn": 504990, "cqi": 8, "bw": "100M"})
        self.assertEqual(data["bands"][1], {"rat": 2, "band": "N41", "arfcn": 533070, "cqi": 10, "bw": "100M"})

    def test_upgrade_status_exposes_readonly_pkg_restore_fields(self) -> None:
        st_file = self.run_dir / "pkg-restore.status"
        st_file.write_text(
            "state=pending_online\n"
            "version=6.0.0-alpha.2\n"
            "restored=3\n"
            "pending=1\n"
            "skipped=2\n"
            "failed=0\n"
            "detail=restored:dot1x-md5-authd; pending:kmod-wireguard\n",
            encoding="utf-8",
            newline="\n",
        )
        res = self._call("call", "upgrade_status", LG_PKG_STATUS_FILE=msys_path(st_file))
        self.assertEqual(res.returncode, 0, res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["pkg_restore_state"], "pending_online")
        self.assertEqual(data["pkg_restore_restored"], 3)
        self.assertEqual(data["pkg_restore_pending"], 1)
        self.assertEqual(data["pkg_restore_skipped"], 2)
        self.assertEqual(data["pkg_restore_failed"], 0)
        self.assertIn("kmod-wireguard", data["pkg_restore_detail"])

    def test_jshn_subshells_tolerate_unset_vars_under_set_u(self) -> None:
        jshn_mock = self.tmp / "jshn.sh"
        jshn_mock.write_text(
            'json_init() { :; }\n'
            'json_load() {\n'
            '  _p="${JSON_PREFIX}"\n'
            '  _JSON_RAW="$1"\n'
            '}\n'
            'json_get_var() {\n'
            '  case "$2" in\n'
            '    k1) _val=$(printf "%s" "$_JSON_RAW" | python3 -c "import sys,json; print(json.load(sys.stdin)[\'indices\'][0])") ;;\n'
            '    k2) _val=$(printf "%s" "$_JSON_RAW" | python3 -c "import sys,json; print(json.load(sys.stdin)[\'indices\'][1])") ;;\n'
            '    *) _val=$(printf "%s" "$_JSON_RAW" | python3 -c "import sys,json; v=json.load(sys.stdin).get(sys.argv[1],\'\'); print(1 if v is True else (0 if v is False else v))" "$2") ;;\n'
            '  esac\n'
            '  eval "$1=\\$_val"\n'
            '}\n'
            'json_select() { return 0; }\n'
            'json_get_keys() { eval "$1=\\"k1 k2\\""; }\n',
            encoding="utf-8",
            newline="\n",
        )
        jshn_env = {"LG_JSHN": msys_path(jshn_mock)}
        self.assertTrue(json.loads(self._call("call", "offload_set", '{"hw_flow":true,"wed_mode":"full"}', **jshn_env).stdout)["ok"])
        self.assertTrue(json.loads(self._call("call", "usb_mode_set", '{"lan_bridge":true}', **jshn_env).stdout)["ok"])
        self.assertTrue(json.loads(self._call("call", "sms_send", '{"number":"+8613800138000","text":"hi"}', **jshn_env).stdout)["ok"])
        self.assertTrue(json.loads(self._call("call", "sms_delete", '{"indices":[1,2]}', **jshn_env).stdout)["ok"])

    def test_alpha8_rpcd_hardening(self) -> None:
        # 1. 55-char Chinese SMS (165 UTF-8 bytes) passes character-count validation.
        zh_55 = "测试短信" * 13 + "一二三"
        self.assertEqual(len(zh_55), 55)
        r_zh = json.loads(
            self._call("call", "sms_send", json.dumps({"number": "+8613800138000", "text": zh_55}, ensure_ascii=False)).stdout
        )
        self.assertTrue(r_zh["ok"], r_zh)

        # 2. modem_redial prefers LG_MODEM_REDIAL when executable instead of raw ifup.
        self._stub("modem-redial", '#!/bin/sh\nprintf "modem-redial\\n" >> "$LG_TEST_CALLS"\n')
        if self.calls.exists():
            self.calls.unlink()
        r_redial = json.loads(
            self._call("call", "modem_redial", LG_MODEM_REDIAL=msys_path(self.stubs / "modem-redial")).stdout
        )
        self.assertTrue(r_redial["ok"])
        self.assertEqual(self.calls.read_text(encoding="utf-8").splitlines(), ["modem-redial"])

        # 3. slot_commit uses LG_SLOT_BIN when only trial exists (no pending file).
        self._stub("slot-commit-stub", '#!/bin/sh\nprintf "slot-bin %s\\n" "$*" >> "$LG_TEST_CALLS"\necho "slot committed"\n')
        (self.upd_dir / "trial").write_text("slot=a\npeer=b\n", encoding="utf-8")
        if self.calls.exists():
            self.calls.unlink()
        r_commit = json.loads(
            self._call("call", "slot_commit", LG_SLOT_BIN=msys_path(self.stubs / "slot-commit-stub")).stdout
        )
        self.assertTrue(r_commit["ok"], r_commit)
        self.assertEqual(self.calls.read_text(encoding="utf-8").splitlines(), ["slot-bin commit"])

        # 4. modem_status omits stale log GW/CSQ when wwan0 is down.
        (self.sys_net / "wwan0" / "flags").write_text("0x0\n", encoding="utf-8")
        r_ms = json.loads(self._call("call", "modem_status").stdout)
        self.assertEqual(r_ms["wwan0_up"], 0)
        self.assertEqual(r_ms["wwan0_gw"], "")
        self.assertEqual(r_ms["csq"], "")

        # 5. modem_cells returns ok:false when modemd exits nonzero.
        self._stub("modemd-fail", '#!/bin/sh\necho "serving band=N78 pci=1 arfcn=627264"\nexit 1\n')
        r_cells = json.loads(
            self._call("call", "modem_cells", LG_MODEMD=msys_path(self.stubs / "modemd-fail")).stdout
        )
        self.assertFalse(r_cells["ok"])
        self.assertEqual(r_cells["cells"], [])

        # 6. modem_config_set restores previous modem.json when doc apply fails.
        orig = '{"network_mode":"auto"}\n'
        self.modem_doc.write_text(orig, encoding="utf-8", newline="\n")
        self._stub(
            "modemd-apply-fail",
            '#!/bin/sh\n'
            'case "$*" in\n'
            '  *"doc check"*) echo \'{"ok":true}\'; exit 0 ;;\n'
            '  *"doc apply"*) echo \'{"ok":false,"error":"apply boom"}\'; exit 1 ;;\n'
            'esac\n',
        )
        r_cfg = json.loads(
            self._call(
                "call",
                "modem_config_set",
                '{"network_mode":"5g_only"}',
                LG_MODEMD=msys_path(self.stubs / "modemd-apply-fail"),
            ).stdout
        )
        self.assertFalse(r_cfg["ok"])
        self.assertEqual(self.modem_doc.read_text(encoding="utf-8"), orig)

    def test_modem_status_exposes_sim_reg_cfun(self) -> None:
        state_file = self.run_dir / "lg6151m-modemd.state"
        state_file.write_text(
            "modem.rssi=18\nmodem.sim=busy\nmodem.reg=none\nmodem.cfun=0\n",
            encoding="utf-8",
            newline="\n",
        )
        r = json.loads(self._call("call", "modem_status").stdout)
        self.assertEqual(r["sim"], "busy")
        self.assertEqual(r["reg"], "none")
        self.assertEqual(r["cfun"], "0")
        self.assertEqual(r["csq"], "18,99")

    def test_md_crash_dump_captures_and_rotates(self) -> None:
        script = ROOT / "openwrt" / "feed" / "lg6151m-modem" / "files" / "lg6151m-md-crash-dump"
        log_dir = self.tmp / "crash_logs"
        log_dir.mkdir()
        (self.run_dir / "lg6151m-modemd.state").write_text("modem.sim=busy\n", encoding="utf-8")
        # Seed 6 older snapshots; keep=3 should leave newest 3 total.
        for i in range(6):
            old = log_dir / f"md-crash-20260101-00000{i}-{i}.log"
            old.write_text(f"old {i}\n", encoding="utf-8")
            os.utime(old, (1000 + i, 1000 + i))
        self._stub("dmesg", "#!/bin/sh\necho 'fake dmesg line'\n")
        self._stub("logread", "#!/bin/sh\necho 'fake logread line'\n")
        env = os.environ.copy()
        env.update({
            "PATH": f"{msys_path(self.stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
            "LG_LOG_DIR": msys_path(log_dir),
            "LG_RUN_DIR": msys_path(self.run_dir),
            "LG_CCCI_BOOT": msys_path(self.ccci),
            "LG_CRASH_KEEP": "3",
        })
        res = subprocess.run([SH, msys_path(script), "exception"], env=env, capture_output=True, text=True, check=True)
        snaps = sorted(log_dir.glob("md-crash-*.log"))
        self.assertEqual(len(snaps), 3)
        created = Path(res.stdout.strip())
        # Convert MSYS path back to Path check via snaps[-1] if needed.
        content = sorted(snaps, key=lambda p: p.stat().st_mtime)[-1].read_text(encoding="utf-8")
        self.assertIn("reason=exception", content)
        self.assertIn("modem.sim=busy", content)
        self.assertIn("fake dmesg line", content)
        self.assertIn("fake logread line", content)
        self.assertTrue(created.name.startswith("md-crash-"))

    def test_md_recovered_reapplies_doc_and_respects_flight_flag(self) -> None:
        script = ROOT / "openwrt" / "feed" / "lg6151m-modem" / "files" / "lg6151m-md-recovered"
        doc_marker = self.run_dir / "modem-doc.applied"
        keep_marker = self.run_dir / "modem.keep"
        flight_flag = self.run_dir / "flight-mode"
        env = os.environ.copy()
        env.update({
            "PATH": f"{msys_path(self.stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
            "LG_RUN_DIR": msys_path(self.run_dir),
            "LG_LOG_DIR": msys_path(self.tmp / "rec_logs"),
            "LG_MODEM_LOG": msys_path(self.modem_log),
            "LG_MODEM_DOC": msys_path(self.modem_doc),
            "LG_MODEMD": msys_path(self.stubs / "modemd"),
            "LG_FLIGHT_FLAG": msys_path(flight_flag),
            "LG_PERSIST_FLIGHT_FLAG": "/nonexistent-flight-flag",
            "LG_MD_RECOVER_SETTLE_S": "0",
            "LG_TEST_CALLS": msys_path(self.calls),
        })
        # Case 1: explicit flight mode skips doc apply / reattach.
        doc_marker.write_text("", encoding="utf-8")
        keep_marker.write_text("", encoding="utf-8")
        flight_flag.write_text("", encoding="utf-8")
        subprocess.run([SH, msys_path(script), "reset_request"], env=env, capture_output=True, text=True, check=True)
        self.assertFalse(doc_marker.exists())
        self.assertTrue(keep_marker.exists())
        self.assertFalse(self.calls.exists())

        # Case 2: normal recovery re-applies modem.json and calls reattach.
        flight_flag.unlink()
        doc_marker.write_text("", encoding="utf-8")
        subprocess.run([SH, msys_path(script), "reset_request"], env=env, capture_output=True, text=True, check=True)
        self.assertTrue(doc_marker.exists())
        self.assertTrue(keep_marker.exists())
        calls_lines = self.calls.read_text(encoding="utf-8").splitlines()
        self.assertTrue(any("doc apply" in ln for ln in calls_lines), calls_lines)
        self.assertTrue(any(ln.endswith("reattach") for ln in calls_lines), calls_lines)


if __name__ == "__main__":
    unittest.main(verbosity=2)
