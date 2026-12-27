"""Static contract and runtime POSIX-sh tests for V6 LAN speedtest UI and ctl wrapper."""
from __future__ import annotations

import http.client
import json
import os
import re
import shutil
import ssl
import subprocess
import tempfile
import unittest
from pathlib import Path

import pytest

from _c_suite import HOST_TESTS, run_runner

ROOT = Path(__file__).resolve().parents[2]
LUCI_FEED = ROOT / "openwrt" / "feed" / "luci-app-lg6151m"
BASE_FILES = ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files"
SPEEDTEST_JS = LUCI_FEED / "htdocs" / "luci-static" / "resources" / "lg6151m" / "speedtest.js"
DIAG_JS = LUCI_FEED / "htdocs" / "luci-static" / "resources" / "view" / "lg6151m" / "diagnostics.js"
RPC_JS = LUCI_FEED / "htdocs" / "luci-static" / "resources" / "lg6151m" / "rpc.js"
MAKEFILE = LUCI_FEED / "Makefile"
APP_MENU = LUCI_FEED / "root" / "usr" / "share" / "luci" / "menu.d" / "luci-app-lg6151m.json"
NAV_MENU = LUCI_FEED / "root" / "usr" / "share" / "luci" / "menu.d" / "zz-lg6151m-nav.json"
PO_FILE = LUCI_FEED / "po" / "zh_Hans" / "lg6151m.po"
CTL_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-speedtest-ctl"
COMMON_SH = BASE_FILES / "lib" / "lg6151m" / "common.sh"

SECURE_CONTEXT_RE = re.compile(
    r"\b(?:navigator\.clipboard|crypto\.subtle|navigator\.serviceWorker|navigator\.credentials"
    r"|window\.Notification|new\s+Notification|navigator\.geolocation|navigator\.mediaDevices"
    r"|navigator\.bluetooth|navigator\.usb|navigator\.hid|navigator\.serial"
    r"|showOpenFilePicker|showSaveFilePicker|isSecureContext)\b"
)


def _strip_js_comments_and_strings(text: str) -> str:
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i += 2
            continue
        if ch in ("'", '"', "`"):
            q = ch
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == q:
                    i += 1
                    break
                i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _check_balanced(text: str) -> list[str]:
    pairs = {"(": ")", "[": "]", "{": "}"}
    closing = {v: k for k, v in pairs.items()}
    stack: list[str] = []
    for ch in _strip_js_comments_and_strings(text):
        if ch in pairs:
            stack.append(ch)
        elif ch in closing:
            if not stack or stack[-1] != closing[ch]:
                return [f"unmatched closing '{ch}'"]
            stack.pop()
    if stack:
        return [f"unclosed delimiter(s): {''.join(stack)}"]
    return []


class V6SpeedtestUiStaticTests(unittest.TestCase):
    def test_assets_clean_balanced_and_no_secure_context_apis(self) -> None:
        for path in (SPEEDTEST_JS, DIAG_JS, RPC_JS):
            raw = path.read_bytes()
            self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), f"{path.name} has BOM")
            self.assertFalse(b"\r\n" in raw, f"{path.name} has CRLF")
            text = raw.decode("utf-8")
            self.assertIsNone(SECURE_CONTEXT_RE.search(text), f"{path.name} uses secure-context API")
            self.assertEqual(_check_balanced(text), [], f"{path.name} delimiter imbalance")

        st_text = SPEEDTEST_JS.read_text(encoding="utf-8")
        self.assertIn("ASSET_REV: '__LG_ASSET_REV__'", st_text)
        self.assertNotIn("localStorage", st_text)  # lgt: invariant no speedtest history persistence
        self.assertNotIn("sessionStorage", st_text)  # lgt: invariant no speedtest history persistence

        rpc_text = RPC_JS.read_text(encoding="utf-8")
        self.assertIn("method: 'speedtest_start'", rpc_text)
        self.assertIn("method: 'speedtest_stop'", rpc_text)
        self.assertIn("method: 'speedtest_client_info'", rpc_text)

    def test_menu_routing_and_makefile_install(self) -> None:
        app_menu = json.loads(APP_MENU.read_text(encoding="utf-8"))
        nav_menu = json.loads(NAV_MENU.read_text(encoding="utf-8"))
        self.assertIn("admin/lg6151m/diagnostics", app_menu)
        self.assertEqual(app_menu["admin/lg6151m/diagnostics"]["action"]["path"], "lg6151m/diagnostics")
        self.assertEqual(nav_menu["admin/network/diagnostics"]["action"]["type"], "alias")
        self.assertEqual(nav_menu["admin/network/diagnostics"]["action"]["path"], "admin/lg6151m/diagnostics")
        self.assertIn("luci-app-lg6151m", nav_menu["admin/network/diagnostics"]["depends"]["acl"])

        mk_text = MAKEFILE.read_text(encoding="utf-8")
        self.assertIn("./htdocs/luci-static/resources/lg6151m/speedtest.js", mk_text)
        self.assertIn("./htdocs/luci-static/resources/view/lg6151m/diagnostics.js", mk_text)

    def test_po_has_speedtest_translations_without_duplicates(self) -> None:
        raw = PO_FILE.read_bytes()
        self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), "po has BOM")
        self.assertFalse(b"\r\n" in raw, "po has CRLF")
        msgids = re.findall(r'^msgid "((?:\\.|[^"\\])*)"$', raw.decode("utf-8"), re.M)
        non_empty = [m for m in msgids if m]
        self.assertEqual(len(non_empty), len(set(non_empty)), "duplicate msgid in lg6151m.po")
        required = {
            "LAN Speedtest",
            "Start Speedtest",
            "Stop & Restart",
            "Latency & Jitter",
            "Router CPU",
            "Network Tools",
            "Client Link",
            "Wired LAN",
            "USB-C LAN",
        }
        self.assertEqual(sorted(required - set(non_empty)), [])


@pytest.mark.needs("sh", "cc", "openssl")
class V6SpeedtestCtlRuntimeTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="lg-st-ctl-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.run_dir = self.tmp / "run"
        self.https_conf = self.tmp / "https.conf"

    def _ensure_daemon(self) -> Path:
        exe = HOST_TESTS / "lg6151m-speedtestd"
        if not exe.is_file():
            done = run_runner("tests/unit/c/run_speedtest_tests.sh")
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        return exe

    def _ctl(self, exe: Path, *args: str, env_extra: dict[str, str] | None = None) -> dict:
        sh = shutil.which("sh")
        assert sh is not None
        env = os.environ.copy()
        env.update({
            "LG_COMMON_SH": str(COMMON_SH),
            "LG_SPEEDTESTD": str(exe),
            "LG_SPEEDTEST_RUN_DIR": str(self.run_dir),
            "LG_HTTPS_CONF": str(self.https_conf),
            "LG_SPEEDTEST_IFACE": "",
            "LG_SPEEDTEST_BIND": "127.0.0.1",
            "LG_SPEEDTEST_IDLE_S": "15",
            "LG_SPEEDTEST_LIFE_S": "30",
        })
        if env_extra:
            env.update(env_extra)
        proc = subprocess.run([sh, str(CTL_BIN), *args], env=env, capture_output=True, text=True, timeout=15)
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        return json.loads(proc.stdout)

    def test_http_start_busy_ping_and_stop(self) -> None:
        exe = self._ensure_daemon()
        self.addCleanup(self._ctl, exe, "stop")

        started = self._ctl(exe, "start")
        self.assertTrue(started["ok"], started)
        self.assertEqual(started["proto"], "http")
        self.assertEqual(len(started["token"]), 32)
        self.assertGreater(started["port"], 0)

        busy = self._ctl(exe, "start")
        self.assertFalse(busy["ok"])
        self.assertTrue(busy.get("busy"))

        conn = http.client.HTTPConnection("127.0.0.1", started["port"], timeout=5)
        try:
            conn.request("GET", "/ping", headers={"X-Speedtest-Token": started["token"]})
            resp = conn.getresponse()
            resp.read()
            self.assertEqual(resp.status, 204)
        finally:
            conn.close()

        stopped = self._ctl(exe, "stop")
        self.assertTrue(stopped["ok"])
        self.assertTrue(stopped["stopped"])

    def test_client_info_wifi_wired_and_invalid(self) -> None:
        exe = self._ensure_daemon()
        stubs = self.tmp / "stubs"
        stubs.mkdir()
        sys_net = self.tmp / "sys_net"
        brif = sys_net / "br-lan" / "brif"
        (brif / "ap-mld0").mkdir(parents=True)
        (brif / "ap-mld0" / "port_no").write_text("0x2\n", encoding="utf-8")
        (brif / "eth0").mkdir(parents=True)
        (brif / "eth0" / "port_no").write_text("0x1\n", encoding="utf-8")
        (sys_net / "eth0").mkdir(parents=True, exist_ok=True)
        (sys_net / "eth0" / "speed").write_text("1000\n", encoding="utf-8")
        (sys_net / "eth0" / "duplex").write_text("full\n", encoding="utf-8")

        wifi_mac = ":".join(["02", "00", "00", "00", "00", "20"])
        wired_mac = ":".join(["02", "00", "00", "00", "00", "30"])

        ip_stub = stubs / "ip"
        ip_stub.write_text(
            "#!/bin/sh\n"
            f"printf '192.0.2.20 lladdr {wifi_mac} REACHABLE\\n'\n"
            f"printf '192.0.2.30 lladdr {wired_mac} REACHABLE\\n'\n",
            encoding="utf-8",
            newline="\n",
        )
        ip_stub.chmod(0o755)

        iw_stub = stubs / "iw"
        iw_stub.write_text(
            "#!/bin/sh\n"
            f'if [ "$3" = "station" ] && [ "$5" = "{wifi_mac}" ]; then\n'
            f"  printf 'Station {wifi_mac} (on ap-mld0)\\n'\n"
            "  cat <<'EOF'\n"
            "\tsignal:\t-54 dBm\n"
            "\ttx bitrate:\t360.0 MBit/s VHT-MCS 9 40MHz\n"
            "\trx bitrate:\t400.0 MBit/s VHT-MCS 9 40MHz\n"
            "EOF\n"
            'elif [ "$3" = "info" ]; then\n'
            "  cat <<'EOF'\n"
            "Interface ap-mld0\n"
            "\tssid TestNet\n"
            "\t - link ID 0\n"
            "\t   channel 1 (2412 MHz), width: 20 MHz\n"
            "\t - link ID 1\n"
            "\t   channel 157 (5785 MHz), width: 40 MHz\n"
            "EOF\n"
            "fi\n",
            encoding="utf-8",
            newline="\n",
        )
        iw_stub.chmod(0o755)

        brctl_stub = stubs / "brctl"
        brctl_stub.write_text(
            "#!/bin/sh\n"
            "printf 'port no\\tmac addr\\t\\tis local?\\tageing timer\\n'\n"
            f"printf '  1\\t{wired_mac}\\tno\\t\\t   0.10\\n'\n",
            encoding="utf-8",
            newline="\n",
        )
        brctl_stub.chmod(0o755)

        env_extra = {
            "LG_IP_BIN": str(ip_stub),
            "LG_IW_BIN": str(iw_stub),
            "LG_BRCTL_BIN": str(brctl_stub),
            "LG_SYS_NET": str(sys_net),
        }

        wifi = self._ctl(exe, "client-info", "::ffff:192.0.2.20", env_extra=env_extra)
        self.assertTrue(wifi["ok"], wifi)
        self.assertEqual(wifi["ip"], "192.0.2.20")
        self.assertEqual(wifi["type"], "wifi")
        self.assertEqual(wifi["ssid"], "TestNet")
        self.assertEqual(wifi["band"], "MLO (2.4G+5G)")
        self.assertEqual(wifi["signal_dbm"], -54)
        self.assertEqual(wifi["tx_bitrate_mbps"], "360.0")
        self.assertEqual(wifi["rx_bitrate_mbps"], "400.0")

        wired = self._ctl(exe, "client-info", "192.0.2.30", env_extra=env_extra)
        self.assertTrue(wired["ok"], wired)
        self.assertEqual(wired["type"], "wired")
        self.assertEqual(wired["iface"], "eth0")
        self.assertEqual(wired["speed_mbps"], 1000)
        self.assertEqual(wired["duplex"], "full")

        bad = self._ctl(exe, "client-info", "-bad;id", env_extra=env_extra)
        self.assertFalse(bad["ok"])
        self.assertFalse((self.run_dir / "state").exists())
        self.assertFalse((self.run_dir / "token").exists())

    def test_forced_https_and_fail_closed(self) -> None:
        exe = self._ensure_daemon()
        self.addCleanup(self._ctl, exe, "stop")

        # Missing cert/key must fail closed and never drop back to HTTP
        self.https_conf.write_text(
            "force_https=1\nsticky_https=1\ncert=/nonexistent.crt\nkey=/nonexistent.key\nhost=127.0.0.1\n",
            encoding="utf-8",
        )
        bad = self._ctl(exe, "start")
        self.assertFalse(bad["ok"])
        self.assertIn("certificate", bad["error"])

        cert = self.tmp / "srv.crt"
        key = self.tmp / "srv.key"
        openssl = shutil.which("openssl")
        assert openssl is not None
        subprocess.run(
            [
                openssl, "req", "-x509", "-newkey", "ec",
                "-pkeyopt", "ec_paramgen_curve:prime256v1",
                "-nodes", "-keyout", str(key), "-out", str(cert),
                "-days", "1", "-subj", "/CN=127.0.0.1",
            ],
            check=True,
            capture_output=True,
        )
        self.https_conf.write_text(
            f"force_https=1\nsticky_https=1\ncert={cert}\nkey={key}\nhost=127.0.0.1\n",
            encoding="utf-8",
        )
        started = self._ctl(exe, "start")
        self.assertTrue(started["ok"], started)
        self.assertEqual(started["proto"], "https")

        ctx = ssl.create_default_context(cafile=str(cert))
        ctx.check_hostname = False
        conn = http.client.HTTPSConnection("127.0.0.1", started["port"], context=ctx, timeout=5)
        try:
            conn.request("GET", "/ping", headers={"X-Speedtest-Token": started["token"], "Origin": "https://127.0.0.1"})
            resp = conn.getresponse()
            resp.read()
            self.assertEqual(resp.status, 204)
            self.assertEqual(resp.getheader("Access-Control-Allow-Origin"), "https://127.0.0.1")
        finally:
            conn.close()

        stopped = self._ctl(exe, "stop")
        self.assertTrue(stopped["ok"])
        self.assertTrue(stopped["stopped"])

    def test_notrack_table_installed_and_removed(self) -> None:
        nft_log = self.tmp / "nft.log"
        stubs = self.tmp / "nft_stubs"
        stubs.mkdir()

        fake_daemon = stubs / "fake-speedtestd"
        fake_daemon.write_text(
            "#!/bin/sh\n"
            "state=\"\"\n"
            "while [ $# -gt 0 ]; do\n"
            "  if [ \"$1\" = \"--state-file\" ]; then state=$2; shift 2; else shift; fi\n"
            "done\n"
            "printf 'pid=%s\\nport=41234\\nproto=http\\nready=1\\n' \"$$\" > \"$state\"\n"
            "trap 'exit 0' TERM INT\n"
            "while :; do sleep 1; done\n",
            encoding="utf-8",
            newline="\n",
        )
        fake_daemon.chmod(0o755)

        nft_stub = stubs / "nft"
        nft_stub.write_text(
            "#!/bin/sh\n"
            f"printf 'CMD:%s\\n' \"$*\" >> '{nft_log}'\n"
            "if [ \"$1\" = \"-f\" ]; then\n"
            f"  cat >> '{nft_log}'\n"
            "fi\n",
            encoding="utf-8",
            newline="\n",
        )
        nft_stub.chmod(0o755)

        env_extra = {
            "LG_SPEEDTEST_IFACE": "br-lan",
            "LG_SPEEDTEST_SKIP_COMM_CHECK": "1",
            "LG_NFT_BIN": str(nft_stub),
        }
        self.addCleanup(self._ctl, fake_daemon, "stop", env_extra=env_extra)

        started = self._ctl(fake_daemon, "start", env_extra=env_extra)
        self.assertTrue(started["ok"], started)
        self.assertEqual(started["port"], 41234)
        log_after_start = nft_log.read_text(encoding="utf-8")
        self.assertIn("CMD:delete table inet lg6151m_st_notrack", log_after_start)
        self.assertIn("table inet lg6151m_st_notrack", log_after_start)
        self.assertIn('iifname "br-lan" tcp dport 41234 notrack', log_after_start)
        self.assertIn('oifname "br-lan" tcp sport 41234 notrack', log_after_start)

        nft_log.write_text("", encoding="utf-8")
        stopped = self._ctl(fake_daemon, "stop", env_extra=env_extra)
        self.assertTrue(stopped["ok"])
        self.assertTrue(stopped["stopped"])
        self.assertIn("CMD:delete table inet lg6151m_st_notrack", nft_log.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
