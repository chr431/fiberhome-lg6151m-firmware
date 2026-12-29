"""Host runtime execution tests for lg6151m-base-files (ADR-0064 & ADR-0068)."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.needs('sh')


import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BASE_FILES = ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files"
HTTPS_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-https"
FIRSTBOOT_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-firstboot-auth"
FIRSTBOOT_CGI = BASE_FILES / "www" / "cgi-bin" / "lg6151m-firstboot"
WIFI_EEPROM_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-wifi-eeprom"
USB_APPLY_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-usb-apply"
WATCHDOG_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-watchdog"
TIME_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-time"
TIME_HOTPLUG = BASE_FILES / "etc" / "hotplug.d" / "ntp" / "30-lg6151m-time"
WANPROBE_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-wanprobe"
HEALTH_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-health"
SH = shutil.which("sh")
OPENSSL = shutil.which("openssl")


def msys_path(path: Path | str) -> str:
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return f"/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


@unittest.skipIf(SH is None or OPENSSL is None, "requires POSIX sh and openssl")
class V6BaseFilesRuntimeTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="v6-bf-rt-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def _run_sh(self, script: Path, *args: str, env_extra: dict[str, str] | None = None,
                input_text: str | None = None) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        if env_extra:
            env.update(env_extra)
        return subprocess.run([SH, msys_path(script), *args], env=env, input=input_text,
                              capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30)

    def test_forced_https_cert_verification_sticky_and_explicit_disable(self) -> None:
        ca_key = self.tmp / "ca.key"
        ca_crt = self.tmp / "ca.crt"
        srv_key = self.tmp / "srv.key"
        srv_csr = self.tmp / "srv.csr"
        srv_crt = self.tmp / "srv.crt"
        self_key = self.tmp / "self.key"
        self_crt = self.tmp / "self.crt"
        ext = self.tmp / "srv.ext"
        ext.write_text("subjectAltName=DNS:router.local,IP:192.168.9.1\n", encoding="utf-8", newline="\n")

        subprocess.run([OPENSSL, "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                        "-nodes", "-keyout", str(ca_key),
                        "-out", str(ca_crt), "-days", "30", "-subj", "/CN=TestCA"], check=True, capture_output=True)
        subprocess.run([OPENSSL, "req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                        "-nodes", "-keyout", str(srv_key),
                        "-out", str(srv_csr), "-subj", "/CN=router.local"], check=True, capture_output=True)
        subprocess.run([OPENSSL, "x509", "-req", "-in", str(srv_csr), "-CA", str(ca_crt), "-CAkey", str(ca_key),
                        "-CAcreateserial", "-out", str(srv_crt), "-days", "5", "-extfile", str(ext)],
                       check=True, capture_output=True)
        subprocess.run([OPENSSL, "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                        "-nodes", "-keyout", str(self_key),
                        "-out", str(self_crt), "-days", "5", "-subj", "/CN=router.local"], check=True, capture_output=True)

        conf = self.tmp / "https.conf"
        status = self.tmp / "https.status"
        logf = self.tmp / "sec.log"
        base_env = {
            "LG_HTTPS_CONF": msys_path(conf),
            "LG_HTTPS_STATUS": msys_path(status),
            "LG_SEC_LOG": msys_path(logf),
            "LG_CA_BUNDLE": msys_path(ca_crt),
            "LG_OPENSSL": OPENSSL,
        }

        # Self-signed or wrong-host certs refused.
        self.assertNotEqual(
            self._run_sh(HTTPS_BIN, "enable", "--cert", msys_path(self_crt), "--key", msys_path(self_key),
                         "--host", "router.local", env_extra=base_env).returncode, 0
        )
        self.assertNotEqual(
            self._run_sh(HTTPS_BIN, "enable", "--cert", msys_path(srv_crt), "--key", msys_path(srv_key),
                         "--host", "other.example", env_extra=base_env).returncode, 0
        )

        # Trusted cert with matching SAN enters forced HTTPS + HSTS max-age=600.
        r_ok = self._run_sh(HTTPS_BIN, "enable", "--cert", msys_path(srv_crt), "--key", msys_path(srv_key),
                            "--host", "192.168.9.1", env_extra=base_env)
        self.assertEqual(r_ok.returncode, 0, r_ok.stderr)
        st = status.read_text(encoding="utf-8")
        self.assertIn("mode=https\n", st)
        self.assertIn("sticky=1\n", st)
        self.assertIn("cert_valid=1\n", st)
        self.assertIn("hsts_max_age=600\n", st)

        # Expired cert re-check keeps sticky HTTPS (no silent drop to HTTP) and publishes cert_valid=0.
        future_env = dict(base_env, LG_NOW_EPOCH=str(int(time.time()) + 30 * 86400))
        r_exp = self._run_sh(HTTPS_BIN, "apply", env_extra=future_env)
        self.assertEqual(r_exp.returncode, 0, r_exp.stderr)
        st_exp = status.read_text(encoding="utf-8")
        self.assertIn("mode=https\n", st_exp)
        self.assertIn("sticky=1\n", st_exp)
        self.assertIn("cert_valid=0\n", st_exp)

        # Explicit disable returns to HTTP.
        r_dis = self._run_sh(HTTPS_BIN, "disable", env_extra=base_env)
        self.assertEqual(r_dis.returncode, 0, r_dis.stderr)
        self.assertIn("mode=http\n", status.read_text(encoding="utf-8"))

    def test_firstboot_password_gate_and_cleartext_cgi(self) -> None:
        shadow = self.tmp / "shadow"
        flag = self.tmp / "firstboot.pending"
        gated = self.tmp / "firstboot.gated"
        uci_log = self.tmp / "uci.log"
        wifi_log = self.tmp / "wifi.log"
        stubs = self.tmp / "firstboot_stubs"
        stubs.mkdir()
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f"""#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then
    cat >> "{msys_path(uci_log)}"
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
    exit 1
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        wifi_stub = stubs / "wifi"
        wifi_stub.write_text(
            f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{msys_path(wifi_log)}"\n',
            encoding="utf-8", newline="\n",
        )
        wifi_stub.chmod(0o755)
        shadow.write_text("root:!:19000:0:99999:7:::\n", encoding="utf-8", newline="\n")
        env = {
            "PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}",
            "LG_SHADOW": msys_path(shadow),
            "LG_FIRSTBOOT_FLAG": msys_path(flag),
            "LG_FIRSTBOOT_GATED": msys_path(gated),
            "LG_OPENSSL": OPENSSL,
            "LG_FIRSTBOOT_BIN": msys_path(FIRSTBOOT_BIN),
            "LG_WIFI_BIN": msys_path(wifi_stub),
        }

        self.assertEqual(self._run_sh(FIRSTBOOT_BIN, "enforce", env_extra=env).returncode, 0)
        self.assertTrue(flag.exists())
        self.assertTrue(gated.exists())
        gated_txt = uci_log.read_text(encoding="utf-8")
        for section in ("radio0", "radio1", "default_radio0", "default_radio1"):
            self.assertIn(f"set wireless.{section}.disabled='1'", gated_txt)
        self.assertNotEqual(self._run_sh(FIRSTBOOT_BIN, "check-rpc", env_extra=env).returncode, 0)

        cgi_get = self._run_sh(FIRSTBOOT_CGI, env_extra=dict(env, REQUEST_METHOD="GET"))
        self.assertEqual(cgi_get.returncode, 0, cgi_get.stderr)
        self.assertIn("HTTP cleartext notice:", cgi_get.stdout)

        self.assertNotEqual(
            self._run_sh(FIRSTBOOT_BIN, "set-password", input_text="short\nshort\n", env_extra=env).returncode, 0
        )
        self.assertNotEqual(
            self._run_sh(FIRSTBOOT_BIN, "set-password", input_text="longpass1\nlongpass2\n", env_extra=env).returncode, 0
        )
        # A positional fixture_value is refused before hashing; passwords travel on stdin only.
        r_arg = self._run_sh(
            FIRSTBOOT_BIN, "set-password", "PositionalPass123", "PositionalPass123", env_extra=env
        )
        self.assertNotEqual(r_arg.returncode, 0)
        self.assertIn("never argv", r_arg.stderr)
        self.assertIn("root:!:", shadow.read_text(encoding="utf-8"))
        r_set = self._run_sh(
            FIRSTBOOT_BIN, "set-password", input_text="SuperSecret123\nSuperSecret123\n", env_extra=env
        )
        self.assertEqual(r_set.returncode, 0, r_set.stderr)
        self.assertFalse(flag.exists())
        self.assertFalse(gated.exists())
        self.assertEqual(self._run_sh(FIRSTBOOT_BIN, "check-rpc", env_extra=env).returncode, 0)
        self.assertRegex(shadow.read_text(encoding="utf-8"), r"^root:\$[56]\$[^:]+:")

        unlocked = uci_log.read_text(encoding="utf-8")
        for section in ("radio0", "radio1", "default_radio0", "default_radio1"):
            self.assertIn(f"set wireless.{section}.disabled='0'", unlocked)
        psk0 = re.search(r"set wireless\.default_radio0\.key='([0-9a-f]{32})'", unlocked)
        psk1 = re.search(r"set wireless\.default_radio1\.key='([0-9a-f]{32})'", unlocked)
        self.assertIsNotNone(psk0)
        self.assertIsNotNone(psk1)
        self.assertNotEqual(psk0.group(1), psk1.group(1))
        self.assertNotIn("SuperSecret123", unlocked)
        self.assertEqual(wifi_log.read_text(encoding="utf-8").strip(), "reload")

    def test_firstboot_secret_is_never_passed_in_openssl_argv(self) -> None:
        shadow = self.tmp / "shadow"
        shadow.write_text("root:!:19000:0:99999:7:::\n", encoding="utf-8", newline="\n")
        flag = self.tmp / "firstboot.pending"
        gated = self.tmp / "firstboot.gated"
        argv_log = self.tmp / "openssl.argv"
        wrapper = self.tmp / "openssl-wrapper"
        wrapper.write_text(
            f"""#!/bin/sh
printf "%s\\n" "$*" >> "{msys_path(argv_log)}"
exec "{OPENSSL}" "$@"
""",
            encoding="utf-8", newline="\n",
        )
        wrapper.chmod(0o755)
        env = {
            "LG_SHADOW": msys_path(shadow),
            "LG_FIRSTBOOT_FLAG": msys_path(flag),
            "LG_FIRSTBOOT_GATED": msys_path(gated),
            "LG_OPENSSL": msys_path(wrapper),
        }
        fixture_value = "NoArgvPassword987!"
        result = self._run_sh(
            FIRSTBOOT_BIN, "set-password", input_text=f"{fixture_value}\n{fixture_value}\n", env_extra=env
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        argv = argv_log.read_text(encoding="utf-8")
        self.assertIn("passwd -6 -stdin", argv)
        self.assertNotIn(fixture_value, argv)
        self.assertNotIn(fixture_value, result.stderr)
        self.assertIn("root:$6$", shadow.read_text(encoding="utf-8"))

    def test_firstboot_cgi_sends_password_only_on_helper_stdin(self) -> None:
        argv_log = self.tmp / "cgi-helper.argv"
        stdin_log = self.tmp / "cgi-helper.stdin"
        helper = self.tmp / "fake-firstboot-auth"
        helper.write_text(
            f"""#!/bin/sh
if [ "$1" = "check-rpc" ]; then
    exit 1
fi
printf "%s\\n" "$*" > "{msys_path(argv_log)}"
cat > "{msys_path(stdin_log)}"
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        helper.chmod(0o755)
        fixture_value = "CgiPassword2468!"
        body = f"pw1={fixture_value}&pw2={fixture_value}"
        env = {
            "LG_SHADOW": msys_path(self.tmp / "shadow"),
            "LG_FIRSTBOOT_BIN": msys_path(helper),
            "REQUEST_METHOD": "POST",
            "CONTENT_LENGTH": str(len(body.encode("utf-8"))),
        }
        result = self._run_sh(FIRSTBOOT_CGI, env_extra=env, input_text=body)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Status: 200 OK", result.stdout)
        self.assertEqual(argv_log.read_text(encoding="utf-8").strip(), "set-password")
        self.assertEqual(stdin_log.read_text(encoding="utf-8").splitlines(), [fixture_value, fixture_value])
        self.assertNotIn(fixture_value, result.stdout)

    def test_native_wifi_eeprom_and_usb_apply(self) -> None:
        e2p = self.tmp / "e2p"
        blob = bytearray(7680)
        struct.pack_into("<H", blob, 0, 0x7992)
        blob[406] = 0x03
        blob[407] = 0x03
        e2p.write_bytes(bytes(blob))
        stage = self.tmp / "fw_stage"
        param = self.tmp / "fw_path"
        param.write_text("", encoding="utf-8")
        r_wifi = self._run_sh(
            WIFI_EEPROM_BIN,
            env_extra={"LG_WIFI_EEPROM_SRC": msys_path(e2p), "LG_WIFI_FW_STAGE": msys_path(stage), "LG_WIFI_FW_PARAM": msys_path(param)},
        )
        self.assertEqual(r_wifi.returncode, 0, r_wifi.stderr)
        self.assertTrue((stage / "mediatek" / "mt7996" / "mt7992_eeprom_23.bin").is_file())

        r_usb = self._run_sh(
            USB_APPLY_BIN, "0",
            env_extra={"LG_SYS_NET": msys_path(self.tmp / "nonexistent-net"), "LG_USB_CONF": msys_path(self.tmp / "usb.conf"), "LG_USB_LOG": msys_path(self.tmp / "usb.log")},
        )
        self.assertEqual(r_usb.returncode, 0, r_usb.stderr)
        self.assertIn('"present":false', r_usb.stdout)

    def test_usb_apply_bridges_when_br_lan_operstate_is_down(self) -> None:
        sys_net = self.tmp / "sys_net"
        (sys_net / "usb0").mkdir(parents=True)
        (sys_net / "br-lan" / "brif").mkdir(parents=True)
        (sys_net / "br-lan" / "operstate").write_text("down\n", encoding="utf-8")
        (sys_net / "br-lan" / "flags").write_text("0x1003\n", encoding="utf-8")

        stubs = self.tmp / "stubs"
        stubs.mkdir()
        ip_stub = stubs / "ip"
        ip_stub.write_text("#!/bin/sh\necho '1: br-lan    inet 192.168.9.1/24'\nexit 0\n", encoding="utf-8")
        ip_stub.chmod(0o755)
        brctl_stub = stubs / "brctl"
        brctl_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        brctl_stub.chmod(0o755)

        r_bridge = self._run_sh(
            USB_APPLY_BIN, "1",
            env_extra={
                "PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}",
                "LG_SYS_NET": msys_path(sys_net),
                "LG_USB_CONF": msys_path(self.tmp / "usb.conf"),
                "LG_USB_LOG": msys_path(self.tmp / "usb.log"),
            },
        )
        self.assertEqual(r_bridge.returncode, 0, r_bridge.stderr)
        self.assertIn('"mode":"lan_bridge"', r_bridge.stdout)
        self.assertIn('"bridged":true', r_bridge.stdout)

    def test_uci_defaults_seeds_guest_isolation_and_dnsmasq_confinement(self) -> None:
        stubs = self.tmp / "uci_stubs"
        stubs.mkdir()
        uci_log = self.tmp / "uci_batch.log"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f'#!/bin/sh\nif [ "$1" = "-q" ] && [ "$2" = "batch" ]; then cat >> "{msys_path(uci_log)}"; fi\nexit 0\n',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        res = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}"},
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        applied = uci_log.read_text(encoding="utf-8")
        self.assertRegex(applied, r"set network\.br_guest\.name='br-guest'")
        self.assertRegex(applied, r"set network\.guest\.ipaddr='192\.168\.10\.1'")
        self.assertRegex(applied, r"set firewall\.zone_guest\.input='REJECT'")
        self.assertRegex(applied, r"set firewall\.zone_guest\.forward='REJECT'")
        self.assertRegex(applied, r"set firewall\.guest_wan\.dest='wan'")
        self.assertRegex(applied, r"add_list dhcp\.@dnsmasq\[0\]\.interface='guest'")
        self.assertRegex(applied, r"add_list dhcp\.@dnsmasq\[0\]\.notinterface='wwan0'")

        post_log = self.tmp / "uci_post_restore.log"
        post_stub = stubs / "uci"
        post_stub.write_text(
            f'#!/bin/sh\nif [ "$1" = "-q" ] && [ "$2" = "batch" ]; then cat >> "{msys_path(post_log)}"; fi\nexit 0\n',
            encoding="utf-8", newline="\n",
        )
        post_stub.chmod(0o755)
        res_post = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1"},
        )
        self.assertEqual(res_post.returncode, 0, res_post.stderr)
        post_applied = post_log.read_text(encoding="utf-8")
        self.assertNotIn("network.lan.ipaddr", post_applied)
        self.assertRegex(post_applied, r"set firewall\.zone_guest\.name='guest'")
        self.assertRegex(post_applied, r"add_list dhcp\.@dnsmasq\[0\]\.notinterface='usb0'")

    def test_uci_defaults_seeds_wifi_baseline_and_preserves_custom_on_restore(self) -> None:
        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        sh_syn = subprocess.run([SH, "-n", msys_path(defaults_script)], capture_output=True, text=True, timeout=15)
        self.assertEqual(sh_syn.returncode, 0, sh_syn.stderr)

        stubs = self.tmp / "wifi_uci_stubs"
        stubs.mkdir()
        fresh_log = self.tmp / "fresh_uci.log"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f'#!/bin/sh\nif [ "$1" = "-q" ] && [ "$2" = "batch" ]; then cat >> "{msys_path(fresh_log)}"; fi\nexit 0\n',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        res_fresh = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_OPENSSL": OPENSSL},
        )
        self.assertEqual(res_fresh.returncode, 0, res_fresh.stderr)
        fresh = fresh_log.read_text(encoding="utf-8")
        for pat in (
            r"set wireless\.radio0=wifi-device",
            r"set wireless\.radio0\.country='CN'",
            r"set wireless\.radio0\.htmode='EHT20'",
            r"set wireless\.radio0\.disabled='1'",
            r"set wireless\.radio1=wifi-device",
            r"set wireless\.radio1\.country='CN'",
            r"set wireless\.radio1\.htmode='EHT80'",
            r"set wireless\.radio1\.disabled='1'",
            r"set wireless\.default_radio0\.ssid='LG6151M-2\.4G'",
            r"set wireless\.default_radio0\.encryption='sae-mixed'",
            r"set wireless\.default_radio0\.key='[0-9a-f]{32}'",
            r"set wireless\.default_radio0\.ieee80211w='1'",
            r"set wireless\.default_radio0\.disabled='1'",
            r"set wireless\.default_radio1\.ssid='LG6151M-5G'",
            r"set wireless\.default_radio1\.encryption='sae-mixed'",
            r"set wireless\.default_radio1\.key='[0-9a-f]{32}'",
            r"set wireless\.default_radio1\.ieee80211w='1'",
            r"set wireless\.default_radio1\.disabled='1'",
            r"set wireless\.guest_radio0\.network='guest'",
            r"set wireless\.guest_radio0\.ssid='LG6151M-Guest'",
            r"set wireless\.guest_radio0\.isolate='1'",
            r"set wireless\.guest_radio0\.disabled='1'",
        ):
            self.assertRegex(fresh, pat)
        self.assertNotRegex(fresh, r"wireless\.guest_radio0\.key=")
        fresh_k0 = re.search(r"default_radio0\.key='([0-9a-f]{32})'", fresh).group(1)
        fresh_k1 = re.search(r"default_radio1\.key='([0-9a-f]{32})'", fresh).group(1)
        self.assertNotEqual(fresh_k0, fresh_k1)

        # A second first boot produces different per-device PSKs.
        fresh_log.write_text("", encoding="utf-8")
        res_fresh2 = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_OPENSSL": OPENSSL},
        )
        self.assertEqual(res_fresh2.returncode, 0, res_fresh2.stderr)
        fresh2 = fresh_log.read_text(encoding="utf-8")
        fresh2_k0 = re.search(r"default_radio0\.key='([0-9a-f]{32})'", fresh2).group(1)
        self.assertNotIn(fresh2_k0, {fresh_k0, fresh_k1})
        self.assertNotIn("lg6151m" + "1234", fresh + fresh2)

        post_log = self.tmp / "post_wifi_uci.log"
        uci_stub.write_text(
            f'''#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then
    cat >> "{msys_path(post_log)}"
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
    case "$3" in
        wireless.radio0|wireless.radio1) echo "wifi-device"; exit 0 ;;
        wireless.radio0.country|wireless.radio1.country) echo ""; exit 0 ;;
        wireless.default_radio0.ssid) echo "MyHomeNet"; exit 0 ;;
        wireless.default_radio0.encryption) echo "sae"; exit 0 ;;
        wireless.default_radio0.disabled) echo "0"; exit 0 ;;
        wireless.default_radio0.key) echo "UserKey123"; exit 0 ;;
        wireless.default_radio1.ssid) echo "OpenWrt"; exit 0 ;;
        wireless.default_radio1.encryption) echo "none"; exit 0 ;;
        wireless.default_radio1.disabled) echo "1"; exit 0 ;;
        wireless.default_radio1.key) echo ""; exit 0 ;;
        wireless.guest_radio0) echo ""; exit 1 ;;
    esac
fi
if [ "$1" = "-q" ] && [ "$2" = "set" ]; then
    echo "set $3" >> "{msys_path(post_log)}"
    exit 0
fi
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        res_post = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1"},
        )
        self.assertEqual(res_post.returncode, 0, res_post.stderr)
        post = post_log.read_text(encoding="utf-8")
        self.assertNotIn("wireless.default_radio0.ssid", post)
        self.assertIn("set wireless.radio1.disabled='0'", post)
        self.assertIn("set wireless.default_radio1.ssid='LG6151M-5G'", post)
        self.assertRegex(post, r"set wireless\.default_radio1\.key='[0-9a-f]{32}'")
        self.assertIn("set wireless.default_radio1.disabled='0'", post)
        self.assertIn("set wireless.guest_radio0.ssid='LG6151M-Guest'", post)
        self.assertIn("set wireless.radio0.country=CN", post)
        self.assertIn("set wireless.radio1.country=CN", post)

        # Previous keyless V6 default (disabled=1, empty key) is upgraded;
        # a user-disabled AP that has a key is preserved.
        post_log2 = self.tmp / "post_wifi_uci2.log"
        uci_stub.write_text(
            f'''#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then
    cat >> "{msys_path(post_log2)}"
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
    case "$3" in
        wireless.radio0|wireless.radio1) echo "wifi-device"; exit 0 ;;
        wireless.radio0.country|wireless.radio1.country) echo "CN"; exit 0 ;;
        wireless.default_radio0.ssid) echo "LG6151M-2.4G"; exit 0 ;;
        wireless.default_radio0.encryption) echo "sae-mixed"; exit 0 ;;
        wireless.default_radio0.disabled) echo "1"; exit 0 ;;
        wireless.default_radio0.key) echo ""; exit 0 ;;
        wireless.default_radio1.ssid) echo "LG6151M-5G"; exit 0 ;;
        wireless.default_radio1.encryption) echo "sae-mixed"; exit 0 ;;
        wireless.default_radio1.disabled) echo "1"; exit 0 ;;
        wireless.default_radio1.key) echo "UserCustom99"; exit 0 ;;
        wireless.guest_radio0) echo "wifi-iface"; exit 0 ;;
    esac
fi
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        res_post2 = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1"},
        )
        self.assertEqual(res_post2.returncode, 0, res_post2.stderr)
        post2 = post_log2.read_text(encoding="utf-8")
        self.assertIn("set wireless.radio0.disabled='0'", post2)
        self.assertRegex(post2, r"set wireless\.default_radio0\.key='[0-9a-f]{32}'")
        self.assertIn("set wireless.default_radio0.disabled='0'", post2)
        self.assertNotIn("wireless.default_radio1", post2)

    def test_firstboot_enforce_rotates_only_retired_fleet_wifi_key(self) -> None:
        shadow = self.tmp / "shadow"
        shadow.write_text(
            "root:$6$firstboot$ABCDEFGHIJKLMNOPQRSTUVWXYZ123456:19000:0:99999:7:::\n",
            encoding="utf-8", newline="\n",
        )
        flag = self.tmp / "firstboot.pending"
        gated = self.tmp / "firstboot.gated"
        uci_log = self.tmp / "rotate_uci.log"
        stubs = self.tmp / "rotate_stubs"
        stubs.mkdir()
        legacy = "lg6151m" + "1234"
        custom = "UserChosenPass99"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f"""#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
    case "$3" in
        wireless.default_radio0.key) printf '%s\n' "${{ROTATE_RADIO0:-{legacy}}}" ;;
        wireless.default_radio1.key) printf '%s\n' "${{ROTATE_RADIO1:-{custom}}}" ;;
    esac
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then
    cat >> "{msys_path(uci_log)}"
    exit 0
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        env = {
            "PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}",
            "LG_SHADOW": msys_path(shadow),
            "LG_FIRSTBOOT_FLAG": msys_path(flag),
            "LG_FIRSTBOOT_GATED": msys_path(gated),
            "LG_OPENSSL": OPENSSL,
        }
        result = self._run_sh(FIRSTBOOT_BIN, "enforce", env_extra=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        changed = uci_log.read_text(encoding="utf-8")
        m = re.search(r"set wireless\.default_radio0\.key='([0-9a-f]{32})'", changed)
        self.assertIsNotNone(m)
        self.assertNotEqual(m.group(1), legacy)
        self.assertNotIn(legacy, changed)
        self.assertNotIn("default_radio1.key", changed)
        self.assertNotIn(custom, changed)

        # A user-chosen key is not "rotated" by a later enforce pass.
        uci_log.unlink(missing_ok=True)
        env_custom = dict(env, ROTATE_RADIO0=custom)
        result2 = self._run_sh(FIRSTBOOT_BIN, "enforce", env_extra=env_custom)
        self.assertEqual(result2.returncode, 0, result2.stderr)
        self.assertFalse(uci_log.exists())

    def test_firstboot_enforce_repairs_interrupted_wifi_unlock(self) -> None:
        shadow = self.tmp / "shadow"
        shadow.write_text(
            "root:$6$firstboot$ABCDEFGHIJKLMNOPQRSTUVWXYZ123456:19000:0:99999:7:::\n",
            encoding="utf-8", newline="\n",
        )
        flag = self.tmp / "firstboot.pending"
        gated = self.tmp / "firstboot.gated"
        gated.write_text("", encoding="utf-8")
        uci_log = self.tmp / "repair_uci.log"
        stubs = self.tmp / "repair_stubs"
        stubs.mkdir()
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f"""#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
    printf '%s\n' "UserChosenPass99"
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then
    cat >> "{msys_path(uci_log)}"
    exit 0
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        env = {
            "PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}",
            "LG_SHADOW": msys_path(shadow),
            "LG_FIRSTBOOT_FLAG": msys_path(flag),
            "LG_FIRSTBOOT_GATED": msys_path(gated),
            "LG_OPENSSL": OPENSSL,
        }
        result = self._run_sh(FIRSTBOOT_BIN, "enforce", env_extra=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(gated.exists())
        repaired = uci_log.read_text(encoding="utf-8")
        for section in ("radio0", "radio1"):
            self.assertIn(f"set wireless.{section}.disabled='0'", repaired)
        k0 = re.search(r"default_radio0\.key='([0-9a-f]{32})'", repaired)
        k1 = re.search(r"default_radio1\.key='([0-9a-f]{32})'", repaired)
        self.assertIsNotNone(k0)
        self.assertIsNotNone(k1)
        self.assertNotEqual(k0.group(1), k1.group(1))

    def test_watchdog_policy_clamping_stop_and_defaults(self) -> None:
        sh_syn = subprocess.run([SH, "-n", msys_path(WATCHDOG_BIN)], capture_output=True, text=True, timeout=15)
        self.assertEqual(sh_syn.returncode, 0, sh_syn.stderr)

        stubs = self.tmp / "wdt_stubs"
        stubs.mkdir()
        ubus_log = self.tmp / "ubus_wdt.log"
        uci_vals = self.tmp / "wdt_uci.env"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f'''#!/bin/sh
. "{msys_path(uci_vals)}"
case "$3" in
    lg6151m.watchdog.enabled) printf '%s' "${{WDT_ENABLED:-1}}" ;;
    lg6151m.watchdog.timeout) printf '%s' "${{WDT_TIMEOUT:-30}}" ;;
    lg6151m.watchdog.frequency) printf '%s' "${{WDT_FREQ:-5}}" ;;
    lg6151m.watchdog.magicclose) printf '%s' "${{WDT_MAGIC:-0}}" ;;
esac
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        ubus_stub = stubs / "ubus"
        ubus_stub.write_text(
            f'''#!/bin/sh
if [ "$1" = "call" ] && [ "$2" = "system" ] && [ "$3" = "watchdog" ]; then
    if [ -n "${{4:-}}" ]; then
        printf '%s\\n' "$4" >> "{msys_path(ubus_log)}"
    else
        printf '{{"status":"running","timeout":30,"frequency":5,"magicclose":false}}\\n'
    fi
fi
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        ubus_stub.chmod(0o755)
        logger_stub = stubs / "logger"
        logger_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        logger_stub.chmod(0o755)

        wdt_sysfs = self.tmp / "watchdog0"
        wdt_sysfs.mkdir()
        (wdt_sysfs / "identity").write_text("mtk-wdt\n", encoding="utf-8", newline="\n")
        (wdt_sysfs / "state").write_text("active\n", encoding="utf-8", newline="\n")
        (wdt_sysfs / "timeout").write_text("30\n", encoding="utf-8", newline="\n")

        wdt_env = {
            "LG_UCI_BIN": msys_path(uci_stub),
            "LG_UBUS_BIN": msys_path(ubus_stub),
            "LG_LOGGER_BIN": msys_path(logger_stub),
            "LG_WATCHDOG_ROOT": msys_path(wdt_sysfs),
        }

        # 1. Default policy
        uci_vals.write_text("WDT_ENABLED=1\nWDT_TIMEOUT=30\nWDT_FREQ=5\nWDT_MAGIC=0\n", encoding="utf-8", newline="\n")
        r1 = self._run_sh(WATCHDOG_BIN, "apply", env_extra=wdt_env)
        self.assertEqual(r1.returncode, 0, r1.stderr)

        # 2. Out-of-range clamping + magicclose=1 + enabled=0
        uci_vals.write_text("WDT_ENABLED=0\nWDT_TIMEOUT=99\nWDT_FREQ=25\nWDT_MAGIC=1\n", encoding="utf-8", newline="\n")
        r2 = self._run_sh(WATCHDOG_BIN, "apply", env_extra=wdt_env)
        self.assertEqual(r2.returncode, 0, r2.stderr)

        lines = ubus_log.read_text(encoding="utf-8").splitlines()
        self.assertEqual(lines[0], '{"timeout":30,"frequency":5,"magicclose":false,"stop":false}')
        self.assertEqual(lines[1], '{"timeout":30,"frequency":15,"magicclose":true,"stop":true}')

        # 3. Status & unknown verb
        r_st = self._run_sh(WATCHDOG_BIN, "status", env_extra=wdt_env)
        self.assertEqual(r_st.returncode, 0, r_st.stderr)
        self.assertIn("identity=mtk-wdt", r_st.stdout)
        self.assertIn("state=active", r_st.stdout)
        self.assertIn('"status":"running"', r_st.stdout)

        r_bad = self._run_sh(WATCHDOG_BIN, "bogus", env_extra=wdt_env)
        self.assertEqual(r_bad.returncode, 2)

        # 4. 10-lg6151m-defaults seeds lg6151m.watchdog when absent
        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        d_log = self.tmp / "wdt_defaults.log"
        d_uci = stubs / "d_uci"
        d_uci.write_text(
            f'#!/bin/sh\nif [ "$1" = "-q" ] && [ "$2" = "batch" ]; then cat >> "{msys_path(d_log)}"; fi\nexit 0\n',
            encoding="utf-8", newline="\n",
        )
        d_uci.chmod(0o755)
        (stubs / "uci").unlink()
        d_uci.rename(stubs / "uci")
        r_def = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1"},
        )
        self.assertEqual(r_def.returncode, 0, r_def.stderr)
        d_txt = d_log.read_text(encoding="utf-8")
        self.assertIn("set lg6151m.watchdog.timeout='30'", d_txt)
        self.assertIn("set lg6151m.watchdog.frequency='5'", d_txt)

    def test_time_ntp_policy_and_unsync_hotplug(self) -> None:
        stubs = self.tmp / "time_stubs"
        stubs.mkdir()
        uci_state = self.tmp / "time_uci.state"
        uci_state.write_text("TIME_ENABLED=1\nNTP_ENABLED=1\nENABLE_SERVER=0\n", encoding="utf-8", newline="\n")
        uci_log = self.tmp / "time_uci.log"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f"""#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
  . "{msys_path(uci_state)}"
  case "$3" in
    lg6151m.time.enabled) printf '%s' "$TIME_ENABLED" ;;
    system.ntp.enabled) printf '%s' "$NTP_ENABLED" ;;
    system.ntp.enable_server) printf '%s' "$ENABLE_SERVER" ;;
  esac
  exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then
  cat >> "{msys_path(uci_log)}"
  exit 0
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        pidof_stub = stubs / "pidof"
        pidof_stub.write_text("#!/bin/sh\necho 1234\nexit 0\n", encoding="utf-8", newline="\n")
        pidof_stub.chmod(0o755)
        logger_stub = stubs / "logger"
        logger_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        logger_stub.chmod(0o755)
        sysntpd_log = self.tmp / "sysntpd.log"
        sysntpd_stub = stubs / "sysntpd"
        sysntpd_stub.write_text(f'#!/bin/sh\necho "$1" >> "{msys_path(sysntpd_log)}"\nexit 0\n', encoding="utf-8", newline="\n")
        sysntpd_stub.chmod(0o755)

        state_file = self.tmp / "time.state"
        t_env = {
            "LG_UCI_BIN": msys_path(uci_stub),
            "LG_TIME_STATE": msys_path(state_file),
            "LG_PIDOF_BIN": msys_path(pidof_stub),
            "LG_LOGGER_BIN": msys_path(logger_stub),
            "LG_SYSTIME_INIT": msys_path(sysntpd_stub),
            "LG_RTC_DEV": msys_path(self.tmp / "missing_rtc0"),
        }

        # 1. init sets explicit unsync boot state
        r_init = self._run_sh(TIME_BIN, "init", env_extra=t_env)
        self.assertEqual(r_init.returncode, 0, r_init.stderr)
        st0 = state_file.read_text(encoding="utf-8")
        self.assertIn("synced=0\n", st0)
        self.assertIn("state=unsync\n", st0)
        self.assertIn("action=boot\n", st0)

        # 2. Hotplug stratum -> synced=1, unsync -> synced=0
        hp_cmd = (
            f'ACTION=stratum stratum=2 offset=0.001 . "{msys_path(TIME_HOTPLUG)}"; '
            f'cat "{msys_path(state_file)}"; '
            f'echo "---"; '
            f'ACTION=unsync . "{msys_path(TIME_HOTPLUG)}"; '
            f'cat "{msys_path(state_file)}"'
        )
        env_hp = os.environ.copy()
        env_hp.update(t_env)
        r_hp = subprocess.run([SH, "-c", hp_cmd], env=env_hp, capture_output=True, text=True, timeout=30)
        self.assertEqual(r_hp.returncode, 0, r_hp.stderr)
        part_sync, part_unsync = r_hp.stdout.split("---\n", 1)
        self.assertIn("synced=1\n", part_sync)
        self.assertIn("state=synced\n", part_sync)
        self.assertIn("stratum=2\n", part_sync)
        self.assertIn("synced=0\n", part_unsync)
        self.assertIn("state=unsync\n", part_unsync)

        # 3. apply enforces enable_server=0 & status reports live checks
        r_app = self._run_sh(TIME_BIN, "apply", env_extra=t_env)
        self.assertEqual(r_app.returncode, 0, r_app.stderr)
        self.assertIn("set system.ntp.enable_server='0'", uci_log.read_text(encoding="utf-8"))
        self.assertIn("reload", sysntpd_log.read_text(encoding="utf-8"))

        r_st = self._run_sh(TIME_BIN, "status", env_extra=t_env)
        self.assertEqual(r_st.returncode, 0, r_st.stderr)
        self.assertIn("ntpd_running=1\n", r_st.stdout)
        self.assertIn("enable_server=0\n", r_st.stdout)
        self.assertIn("rtc_present=0\n", r_st.stdout)

    def test_wanprobe_blackhole_demote_and_recover(self) -> None:
        stubs = self.tmp / "wp_stubs"
        stubs.mkdir()
        wp_mode = self.tmp / "wp_mode.env"
        ip_log = self.tmp / "wp_ip.log"

        uci_stub = stubs / "uci"
        uci_stub.write_text(
            """#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
  case "$3" in
    lg6151m.wanprobe.enabled) printf '1' ;;
    lg6151m.wanprobe.primary_iface) printf 'wan' ;;
    lg6151m.wanprobe.backup_iface) printf 'wwan' ;;
    lg6151m.wanprobe.target) printf 'gateway' ;;
    lg6151m.wanprobe.interval) printf '5' ;;
    lg6151m.wanprobe.timeout) printf '2' ;;
    lg6151m.wanprobe.fail_threshold) printf '3' ;;
    lg6151m.wanprobe.recover_threshold) printf '2' ;;
    lg6151m.wanprobe.demote_metric) printf '250' ;;
    network.wan.metric) printf '10' ;;
  esac
  exit 0
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        ubus_stub = stubs / "ubus"
        ubus_stub.write_text(
            f"""#!/bin/sh
. "{msys_path(wp_mode)}"
if [ "$2" = "network.interface.wan" ]; then
  if [ "$WAN_UP" = "1" ]; then
    printf 'WAN|1|eth1|192.0.2.1\\n'
  else
    printf 'WAN|0|eth1|\\n'
  fi
elif [ "$2" = "network.interface.wwan" ]; then
  printf 'WWAN|1|wwan0|10.0.0.1\\n'
fi
""",
            encoding="utf-8", newline="\n",
        )
        ubus_stub.chmod(0o755)

        jf_stub = stubs / "jsonfilter"
        jf_stub.write_text(
            """#!/bin/sh
line=$(cat)
tag=${line%%|*}
rest=${line#*|}
up=${rest%%|*}
rest=${rest#*|}
dev=${rest%%|*}
gw=${rest#*|}
case "$2" in
  "@.up") [ "$up" = "1" ] && printf 'true' || printf 'false' ;;
  "@.l3_device"|"@.device") printf '%s' "$dev" ;;
  *) printf '%s' "$gw" ;;
esac
""",
            encoding="utf-8", newline="\n",
        )
        jf_stub.chmod(0o755)

        ip_stub = stubs / "ip"
        ip_stub.write_text(
            f'#!/bin/sh\necho "$*" >> "{msys_path(ip_log)}"\nexit 0\n',
            encoding="utf-8", newline="\n",
        )
        ip_stub.chmod(0o755)

        ping_stub = stubs / "ping"
        ping_stub.write_text(
            f'#!/bin/sh\n. "{msys_path(wp_mode)}"\n[ "$PING_OK" = "1" ] && exit 0 || exit 1\n',
            encoding="utf-8", newline="\n",
        )
        ping_stub.chmod(0o755)

        logger_stub = stubs / "logger"
        logger_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        logger_stub.chmod(0o755)

        wp_state = self.tmp / "wanprobe.state"
        wp_env = {
            "LG_UCI_BIN": msys_path(uci_stub),
            "LG_UBUS_BIN": msys_path(ubus_stub),
            "LG_JSONFILTER_BIN": msys_path(jf_stub),
            "LG_IP_BIN": msys_path(ip_stub),
            "LG_PING_BIN": msys_path(ping_stub),
            "LG_LOGGER_BIN": msys_path(logger_stub),
            "LG_WANPROBE_STATE": msys_path(wp_state),
        }

        # 1. wan down + wwan up -> primary_state=down, active_uplink=wwan, no ip calls
        wp_mode.write_text("WAN_UP=0\nPING_OK=0\n", encoding="utf-8", newline="\n")
        r = self._run_sh(WANPROBE_BIN, "once", env_extra=wp_env)
        self.assertEqual(r.returncode, 0, r.stderr)
        st = wp_state.read_text(encoding="utf-8")
        self.assertIn("primary_state=down\n", st)
        self.assertIn("active_uplink=wwan\n", st)
        self.assertFalse(ip_log.exists())

        # 2. wan up + 3 failed pings -> demoted to metric 250, active_uplink=wwan
        wp_mode.write_text("WAN_UP=1\nPING_OK=0\n", encoding="utf-8", newline="\n")
        for _ in range(2):
            self._run_sh(WANPROBE_BIN, "once", env_extra=wp_env)
            self.assertIn("primary_state=healthy\n", wp_state.read_text(encoding="utf-8"))
        self._run_sh(WANPROBE_BIN, "once", env_extra=wp_env)
        st_dem = wp_state.read_text(encoding="utf-8")
        self.assertIn("primary_state=demoted\n", st_dem)
        self.assertIn("active_uplink=wwan\n", st_dem)
        ip_txt = ip_log.read_text(encoding="utf-8")
        self.assertIn("route replace default via 192.0.2.1 dev eth1 metric 250", ip_txt)
        self.assertIn("route del default via 192.0.2.1 dev eth1 metric 10", ip_txt)

        # 3. While demoted, 2 passing pings -> recovers metric 10, active_uplink=wan
        wp_mode.write_text("WAN_UP=1\nPING_OK=1\n", encoding="utf-8", newline="\n")
        self._run_sh(WANPROBE_BIN, "once", env_extra=wp_env)
        self.assertIn("primary_state=demoted\n", wp_state.read_text(encoding="utf-8"))
        self._run_sh(WANPROBE_BIN, "once", env_extra=wp_env)
        st_rec = wp_state.read_text(encoding="utf-8")
        self.assertIn("primary_state=healthy\n", st_rec)
        self.assertIn("active_uplink=wan\n", st_rec)
        ip_txt2 = ip_log.read_text(encoding="utf-8")
        self.assertIn("route replace default via 192.0.2.1 dev eth1 metric 10", ip_txt2)
        self.assertIn("route del default via 192.0.2.1 dev eth1 metric 250", ip_txt2)

    def test_health_state_bus_and_judgment_discipline(self) -> None:
        import json

        stubs = self.tmp / "hl_stubs"
        stubs.mkdir()
        hl_mode = self.tmp / "hl_mode.env"
        hl_run = self.tmp / "hl_run"
        hl_run.mkdir()
        hl_wdt = self.tmp / "hl_wdt"
        hl_wdt.mkdir()
        hl_leds = self.tmp / "hl_leds"
        hl_leds.mkdir()
        (hl_leds / "green:wan").mkdir()
        (hl_wdt / "state").write_text("active\n", encoding="utf-8", newline="\n")
        (hl_run / "lg6151m-hwmon.state").write_text(
            "hw.temp_max=51000\nhw.zones=13\nhw.temp_ok=1\n", encoding="utf-8", newline="\n"
        )
        (hl_run / "wanprobe.state").write_text(
            "primary_state=down\nactive_uplink=wwan\n", encoding="utf-8", newline="\n"
        )

        ubus_stub = stubs / "ubus"
        ubus_stub.write_text(
            f"""#!/bin/sh
. "{msys_path(hl_mode)}"
if [ "$1" = "call" ] && [ "$2" = "service" ] && [ "$3" = "list" ]; then
  echo "SVCS:$SVC_MODE"
elif [ "$1" = "call" ] && [ "$2" = "system" ] && [ "$3" = "watchdog" ]; then
  echo "WDT:running"
elif [ "$1" = "call" ] && [ "$2" = "network.interface.wwan" ]; then
  echo "WWAN:true"
elif [ "$1" = "call" ] && [ "$2" = "network.interface.wan" ]; then
  echo "WAN:false"
fi
""",
            encoding="utf-8", newline="\n",
        )
        ubus_stub.chmod(0o755)

        jf_stub = stubs / "jsonfilter"
        jf_stub.write_text(
            """#!/bin/sh
line=$(cat)
expr=$2
case "$line" in
  SVCS:ok)
    case "$expr" in
      "@['lg6151m_fan']"*) echo "FAN_OK" ;;
      "@['lg6151m_hwmon']"*) echo "HWMON_OK" ;;
      "@['lg6151m_keyd']"*) echo "KEYD_OK" ;;
      "@['lg6151m_modem']"*) echo "MODEM_OK" ;;
      "@['lg6151m_wanprobe']"*) echo "WANP_OK" ;;
      "@['sysntpd']"*) echo "NTP_OK" ;;
      "@['uhttpd']"*) echo "HTTP_OK" ;;
    esac
    ;;
  SVCS:fan_missing)
    case "$expr" in
      "@['lg6151m_fan']"*) ;;
      "@['lg6151m_hwmon']"*) echo "HWMON_OK" ;;
      "@['lg6151m_keyd']"*) echo "KEYD_OK" ;;
      "@['lg6151m_modem']"*) echo "MODEM_OK" ;;
      "@['lg6151m_wanprobe']"*) echo "WANP_OK" ;;
      "@['sysntpd']"*) echo "NTP_OK" ;;
      "@['uhttpd']"*) echo "HTTP_OK" ;;
    esac
    ;;
  *_OK)
    case "$expr" in
      "@.instances[*].running") echo "true" ;;
      "@.instances[*].pid") echo "1234" ;;
      "@.instances[*].command[0]") echo "/usr/sbin/daemon" ;;
    esac
    ;;
  WDT:*) [ "$expr" = "@.status" ] && echo "running" ;;
  WWAN:*) [ "$expr" = "@.up" ] && echo "true" ;;
  WAN:*) [ "$expr" = "@.up" ] && echo "false" ;;
esac
""",
            encoding="utf-8", newline="\n",
        )
        jf_stub.chmod(0o755)

        upg_stub = stubs / "lg6151m-upgrade"
        upg_stub.write_text("#!/bin/sh\necho state=committed\n", encoding="utf-8", newline="\n")
        upg_stub.chmod(0o755)

        time_stub = stubs / "lg6151m-time"
        time_stub.write_text(
            f'#!/bin/sh\n. "{msys_path(hl_mode)}"\necho "state=$TIME_STATE"\necho "ntpd_running=1"\necho "enable_server=0"\n',
            encoding="utf-8", newline="\n",
        )
        time_stub.chmod(0o755)

        hl_env = {
            "LG_COMMON_SH": msys_path(ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files" / "lib" / "lg6151m" / "common.sh"),
            "LG_UBUS_BIN": msys_path(ubus_stub),
            "LG_JSONFILTER_BIN": msys_path(jf_stub),
            "LG_RUN_DIR": msys_path(hl_run),
            "LG_WATCHDOG_ROOT": msys_path(hl_wdt),
            "LG_LEDS_ROOT": msys_path(hl_leds),
            "LG_UPGRADE_BIN": msys_path(upg_stub),
            "LG_TIME_BIN": msys_path(time_stub),
        }

        # 1. Healthy + --publish
        hl_mode.write_text("SVC_MODE=ok\nTIME_STATE=synced\n", encoding="utf-8", newline="\n")
        r_ok = self._run_sh(HEALTH_BIN, "json", "--publish", env_extra=hl_env)
        self.assertEqual(r_ok.returncode, 0, r_ok.stderr)
        doc_ok = json.loads(r_ok.stdout)
        self.assertEqual(doc_ok["schema"], "lg6151m.health.v1")
        self.assertEqual(doc_ok["bus"], "ubus")
        self.assertEqual(doc_ok["overall"], "ok")
        self.assertEqual(doc_ok["counts"]["down"], 0)
        self.assertTrue((hl_run / "health.json").is_file())

        # 2. Missing/stopped procd service -> down + status exit 1
        hl_mode.write_text("SVC_MODE=fan_missing\nTIME_STATE=synced\n", encoding="utf-8", newline="\n")
        r_down = self._run_sh(HEALTH_BIN, "json", env_extra=hl_env)
        doc_down = json.loads(r_down.stdout)
        self.assertEqual(doc_down["overall"], "down")
        self.assertEqual(doc_down["checks"]["service.procd_lg6151m"]["value"], "down")
        self.assertIn("lg6151m_fan", doc_down["checks"]["service.procd_lg6151m"]["detail"])
        r_st_down = self._run_sh(HEALTH_BIN, "status", env_extra=hl_env)
        self.assertEqual(r_st_down.returncode, 1)

        # 3. Unsynced NTP -> degraded + status exit 0
        hl_mode.write_text("SVC_MODE=ok\nTIME_STATE=unsync\n", encoding="utf-8", newline="\n")
        r_deg = self._run_sh(HEALTH_BIN, "status", env_extra=hl_env)
        self.assertEqual(r_deg.returncode, 0)
        self.assertIn("overall=degraded ", r_deg.stdout)

        # 4. state verb -> lg6151m.state.v1 + bus=ubus
        r_state = self._run_sh(HEALTH_BIN, "state", env_extra=hl_env)
        self.assertEqual(r_state.returncode, 0, r_state.stderr)
        doc_state = json.loads(r_state.stdout)
        self.assertEqual(doc_state["schema"], "lg6151m.state.v1")
        self.assertEqual(doc_state["bus"], "ubus")

        # 5. Stuck key -> hw.keys=down + overall=down
        hl_mode.write_text("SVC_MODE=ok\nTIME_STATE=synced\n", encoding="utf-8", newline="\n")
        (hl_run / "lg6151m-keyd.state").write_text("key.stuck=1\npower.state=idle\n", encoding="utf-8", newline="\n")
        r_stuck = self._run_sh(HEALTH_BIN, "json", env_extra=hl_env)
        doc_stuck = json.loads(r_stuck.stdout)
        self.assertEqual(doc_stuck["overall"], "down")
        self.assertEqual(doc_stuck["checks"]["hw.keys"]["value"], "down")
        (hl_run / "lg6151m-keyd.state").write_text("key.stuck=0\npower.state=stuck\n", encoding="utf-8", newline="\n")
        doc_pstuck = json.loads(self._run_sh(HEALTH_BIN, "json", env_extra=hl_env).stdout)
        self.assertEqual(doc_pstuck["overall"], "down")
        self.assertEqual(doc_pstuck["checks"]["hw.keys"]["value"], "down")

    def test_uci_defaults_post_restore_preserves_user_egress_dns_ssh_and_max_requests(self) -> None:
        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        stubs = self.tmp / "pr_stubs"
        stubs.mkdir()
        uci_log = self.tmp / "pr_uci.log"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f"""#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then
    cat >> "{msys_path(uci_log)}"
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "set" ]; then
    echo "set $3" >> "{msys_path(uci_log)}"
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "add_list" ]; then
    echo "add_list $3" >> "{msys_path(uci_log)}"
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "show" ] && [ "$3" = "firewall" ]; then
    echo "firewall.@zone[1].network='wan' 'wwan'"
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
    case "$3" in
        network.lan.ip6assign) echo "64" ;;
        network.wan.metric) echo "20" ;;
        network.wan6.reqaddress) echo "force" ;;
        network.wan6.reqprefix) echo "56" ;;
        network.wan6.metric) echo "20" ;;
        network.wwan) echo "interface" ;;
        network.wwan.metric) echo "10" ;;
        network.guest) echo "interface" ;;
        firewall.zone_usb|firewall.allow_usb_ssh|firewall.allow_usb_icmp) echo "ok" ;;
        firewall.zone_guest|firewall.guest_wan|firewall.allow_guest_dhcp|firewall.allow_guest_dhcpv6|firewall.allow_guest_dns|firewall.allow_guest_icmp) echo "ok" ;;
        "dhcp.@dnsmasq[0].interface") echo "lan" ;;
        "dhcp.@dnsmasq[0].notinterface") echo "usb0 wwan0 eth1" ;;
        "dhcp.@dnsmasq[0].nonwildcard"|"dhcp.@dnsmasq[0].localservice") echo "1" ;;
        dhcp.lan.start) echo "50" ;;
        dhcp.lan.limit) echo "100" ;;
        dhcp.lan.leasetime) echo "6h" ;;
        dhcp.lan.dhcpv4|dhcp.lan.dhcpv6|dhcp.lan.ra) echo "server" ;;
        dhcp.lan.ra_slaac) echo "1" ;;
        dhcp.guest) echo "dhcp" ;;
        system.led_wan|system.led_wifi|system.led_5g) echo "led" ;;
        uhttpd.main.max_requests) echo "32" ;;
        uhttpd.main.rfc1918_filter) echo "1" ;;
        lg6151m.watchdog) echo "watchdog" ;;
        lg6151m.time) echo "time" ;;
        lg6151m.wanprobe) echo "wanprobe" ;;
        system.ntp) echo "timeserver" ;;
        system.ntp.enable_server) echo "0" ;;
        *) exit 1 ;;
    esac
    exit 0
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        run_dir = self.tmp / "pr_run"
        run_dir.mkdir()
        (run_dir / "config-restored").write_text("", encoding="utf-8")
        legacy_ak = self.tmp / "legacy_ak"
        legacy_ak.write_text("ssh-ed25519 AAAA old-key\n", encoding="utf-8")
        v6_ak = self.tmp / "v6_ak"
        v6_ak.write_text("ssh-ed25519 AAAA user-v6-key\n", encoding="utf-8")

        res = self._run_sh(
            defaults_script,
            env_extra={
                "PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}",
                "LG_RUN_DIR": msys_path(run_dir),
                "LG_LEGACY_AUTH_KEYS": msys_path(legacy_ak),
                "LG_V6_AUTH_KEYS": msys_path(v6_ak),
                "LG_DATA_MNT": msys_path(self.tmp / "no_data"),
            },
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        applied = uci_log.read_text(encoding="utf-8")
        self.assertNotIn("network.wan.metric", applied)
        self.assertNotIn("network.wwan.metric", applied)
        self.assertNotIn("del dhcp.@dnsmasq[0].server", applied)
        self.assertNotIn("dhcp.lan.start", applied)
        self.assertNotIn("system.led_wan", applied)
        self.assertNotIn("uhttpd.main.max_requests", applied)
        self.assertIn("PasswordAuth='off'", applied)
        self.assertIn("RootPasswordAuth='off'", applied)
        self.assertIn("add_list dhcp.@dnsmasq[0].notinterface=wifiwan", applied)
        self.assertEqual(v6_ak.read_text(encoding="utf-8"), "ssh-ed25519 AAAA user-v6-key\n")

    def test_ota_order_restore_then_defaults_then_firstboot_preserves_wifi_psk(self) -> None:
        shadow = self.tmp / "ota_shadow"
        shadow.write_text("root:$6$saltsalt$0123456789abcdef:19000:0:99999:7:::\n", encoding="utf-8")
        flag = self.tmp / "ota_firstboot.pending"
        gated = self.tmp / "ota_firstboot.gated"
        uci_log = self.tmp / "ota_wifi_uci.log"
        stubs = self.tmp / "ota_stubs"
        stubs.mkdir()
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f"""#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
    case "$3" in
        wireless.default_radio0.key) echo "MyRealCustomPsk0" ;;
        wireless.default_radio1.key) echo "MyRealCustomPsk1" ;;
    esac
    exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then
    cat >> "{msys_path(uci_log)}"
    exit 0
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        res = self._run_sh(
            FIRSTBOOT_BIN, "enforce",
            env_extra={
                "PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}",
                "LG_SHADOW": msys_path(shadow),
                "LG_FIRSTBOOT_FLAG": msys_path(flag),
                "LG_FIRSTBOOT_GATED": msys_path(gated),
                "LG_OPENSSL": OPENSSL,
            },
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse(gated.exists())
        self.assertFalse(flag.exists())
        self.assertFalse(uci_log.exists(), "user Wi-Fi PSKs must not be rotated when shadow is already restored")

    def test_irq_orchestrator_apply_status_clear_and_steering_hook(self) -> None:
        irq_bin = BASE_FILES / "usr" / "sbin" / "lg6151m-irq"
        steering_hook = BASE_FILES / "usr" / "libexec" / "platform" / "packet-steering.sh"

        proc = self.tmp / "irq_proc"
        irq_dir = proc / "irq"
        sys_net = self.tmp / "irq_net"
        stubs = self.tmp / "irq_stubs"
        taskset_log = self.tmp / "taskset.log"
        for d in (irq_dir, sys_net, stubs):
            d.mkdir(parents=True)

        (proc / "interrupts").write_text(
            "128: 10 0 0 0 mt-eint 121 Edge pwm-fan\n"
            "183: 10 0 0 0 GICv3 241 Level DPMAIF_AP\n"
            "184: 10 0 0 0 GICv3 488 Level MED_RX_IRQ\n"
            "185: 10 0 0 0 GICv3 216 Level CCIF_AP_DATA\n"
            "189: 10 0 0 0 GICv3 440 Level 15100000.ethernet\n"
            "190: 10 0 0 0 GICv3 432 Level 15100000.ethernet\n"
            "194: 10 0 0 0 GICv3 306 Level 11201000.usb\n"
            "203: 10 0 0 0 GICv3 292 Level 11230000.mmc\n"
            "212: 10 0 0 0 MTK3-PCI-MSI 0 Edge mt7996e\n",
            encoding="utf-8", newline="\n",
        )
        for irq_num in ("128", "183", "184", "185", "189", "190", "194", "203", "212"):
            d = irq_dir / irq_num
            d.mkdir()
            (d / "smp_affinity").write_text("f\n", encoding="utf-8", newline="\n")
            (d / "effective_affinity_list").write_text("0\n", encoding="utf-8", newline="\n")

        for pid, comm in (
            ("905", "napi/mtk_eth-0"),
            ("906", "napi/mtk_eth-0"),
            ("1401", "napi/phy0-0"),
            ("1402", "napi/phy0-0"),
            ("1403", "napi/phy0-0"),
            ("1484", "mt76-tx phy0"),
            ("4286", "dpmaif_rx_push"),
        ):
            pd = proc / pid
            pd.mkdir()
            (pd / "comm").write_text(f"{comm}\n", encoding="utf-8", newline="\n")
            (pd / "status").write_text("Cpus_allowed_list:\t0-3\n", encoding="utf-8", newline="\n")

        for dev in ("eth0", "eth1", "br-lan", "wwan0", "ap-mld0", "phy0.1-sta0", "usb0", "usb1"):
            qd = sys_net / dev / "queues" / "rx-0"
            qd.mkdir(parents=True)
            (qd / "rps_cpus").write_text("4\n", encoding="utf-8", newline="\n")
            (qd / "rps_flow_cnt").write_text("0\n", encoding="utf-8", newline="\n")

        taskset_stub = stubs / "taskset"
        taskset_stub.write_text(
            f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{msys_path(taskset_log)}"\n',
            encoding="utf-8", newline="\n",
        )
        taskset_stub.chmod(0o755)

        env = {
            "LG_IRQ_PROC": msys_path(proc),
            "LG_IRQ_SYS_NET": msys_path(sys_net),
            "LG_IRQ_TASKSET": msys_path(taskset_stub),
            "LG_IRQ_BIN": msys_path(irq_bin),
        }

        r_app = self._run_sh(steering_hook, "1", env_extra=env)
        self.assertEqual(r_app.returncode, 0, r_app.stderr)
        self.assertIn("applied irqs=7 threads=7 netdevs=8", r_app.stdout)

        # Verify CPU affinities: mt7996e & pwm-fan untouched (f), eth split 4/8, usb -> 4, modem/mmc -> 8.
        self.assertEqual((irq_dir / "212" / "smp_affinity").read_text(encoding="utf-8").strip(), "f")
        self.assertEqual((irq_dir / "128" / "smp_affinity").read_text(encoding="utf-8").strip(), "f")
        self.assertEqual((irq_dir / "189" / "smp_affinity").read_text(encoding="utf-8").strip(), "4")
        self.assertEqual((irq_dir / "190" / "smp_affinity").read_text(encoding="utf-8").strip(), "8")
        self.assertEqual((irq_dir / "194" / "smp_affinity").read_text(encoding="utf-8").strip(), "4")
        for c3_i in ("183", "184", "185", "203"):
            self.assertEqual((irq_dir / c3_i / "smp_affinity").read_text(encoding="utf-8").strip(), "8")

        # Verify NAPI (split eth 2/3, phy0/mt76-tx/dpmaif_rx_push handed to CFS on 1-3).
        tlog = taskset_log.read_text(encoding="utf-8").splitlines()
        self.assertIn("-p -c 2 905", tlog)
        self.assertIn("-p -c 3 906", tlog)
        self.assertIn("-p -c 1-3 1401", tlog)
        self.assertIn("-p -c 1-3 1402", tlog)
        self.assertIn("-p -c 1-3 1403", tlog)
        self.assertIn("-p -c 1-3 1484", tlog)
        self.assertIn("-p -c 1-3 4286", tlog)

        # Verify RPS masks & flow counts (RFS disabled everywhere).
        expected_rps = {
            "eth0": ("7", "0"),
            "eth1": ("a", "0"),
            "br-lan": ("0", "0"),
            "wwan0": ("e", "0"),
            "ap-mld0": ("e", "0"),
            "phy0.1-sta0": ("e", "0"),
            "usb0": ("e", "0"),
            "usb1": ("e", "0"),
        }
        for dev, (mask, flows) in expected_rps.items():
            qd = sys_net / dev / "queues" / "rx-0"
            self.assertEqual((qd / "rps_cpus").read_text(encoding="utf-8").strip(), mask, dev)
            self.assertEqual((qd / "rps_flow_cnt").read_text(encoding="utf-8").strip(), flows, dev)

        r_st = self._run_sh(irq_bin, "status", env_extra=env)
        self.assertEqual(r_st.returncode, 0, r_st.stderr)
        self.assertIn("irq=184 smp_affinity=8", r_st.stdout)
        self.assertIn("irq=194 smp_affinity=4", r_st.stdout)
        self.assertIn("wwan0/rx-0 rps_cpus=e rps_flow_cnt=0", r_st.stdout)
        self.assertIn("phy0.1-sta0/rx-0 rps_cpus=e rps_flow_cnt=0", r_st.stdout)

        r_clr = self._run_sh(steering_hook, "0", env_extra=env)
        self.assertEqual(r_clr.returncode, 0, r_clr.stderr)
        for dev in expected_rps:
            qd = sys_net / dev / "queues" / "rx-0"
            self.assertEqual((qd / "rps_cpus").read_text(encoding="utf-8").strip(), "0", dev)
            self.assertEqual((qd / "rps_flow_cnt").read_text(encoding="utf-8").strip(), "0", dev)

    def test_irq_orchestrator_hwrss_mode(self) -> None:
        irq_bin = BASE_FILES / "usr" / "sbin" / "lg6151m-irq"
        proc = self.tmp / "irq_rss_proc"
        irq_dir = proc / "irq"
        sys_net = self.tmp / "irq_rss_net"
        stubs = self.tmp / "irq_rss_stubs"
        taskset_log = self.tmp / "taskset_rss.log"
        for d in (irq_dir, sys_net, stubs):
            d.mkdir(parents=True)

        (proc / "interrupts").write_text(
            "189: 10 0 0 0 GICv3 440 Level 15100000.ethernet\n"
            "190: 10 0 0 0 GICv3 432 Level 15100000.ethernet-rx0\n"
            "191: 10 0 0 0 GICv3 433 Level 15100000.ethernet-rx1\n"
            "192: 10 0 0 0 GICv3 434 Level 15100000.ethernet-rx2\n"
            "193: 10 0 0 0 GICv3 435 Level 15100000.ethernet-rx3\n",
            encoding="utf-8", newline="\n",
        )
        for irq_num in ("189", "190", "191", "192", "193"):
            d = irq_dir / irq_num
            d.mkdir()
            (d / "smp_affinity").write_text("f\n", encoding="utf-8", newline="\n")
            (d / "effective_affinity_list").write_text("0\n", encoding="utf-8", newline="\n")

        for pid, comm in (
            ("998", "napi/mtk_eth-0"),
            ("999", "napi/mtk_eth-1"),
            ("1000", "napi/mtk_eth-2"),
            ("1001", "napi/mtk_eth-3"),
            ("1002", "napi/mtk_eth-4"),
        ):
            pd = proc / pid
            pd.mkdir()
            (pd / "comm").write_text(f"{comm}\n", encoding="utf-8", newline="\n")
            (pd / "status").write_text("Cpus_allowed_list:\t0-3\n", encoding="utf-8", newline="\n")

        for dev in ("eth0", "eth1"):
            for q in ("rx-0", "rx-1", "rx-2", "rx-3"):
                qd = sys_net / dev / "queues" / q
                qd.mkdir(parents=True)
                (qd / "rps_cpus").write_text("f\n", encoding="utf-8", newline="\n")
                (qd / "rps_flow_cnt").write_text("128\n", encoding="utf-8", newline="\n")

        taskset_stub = stubs / "taskset"
        taskset_stub.write_text(
            f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{msys_path(taskset_log)}"\n',
            encoding="utf-8", newline="\n",
        )
        taskset_stub.chmod(0o755)

        env = {
            "LG_IRQ_PROC": msys_path(proc),
            "LG_IRQ_SYS_NET": msys_path(sys_net),
            "LG_IRQ_TASKSET": msys_path(taskset_stub),
        }

        r_app = self._run_sh(irq_bin, "apply", env_extra=env)
        self.assertEqual(r_app.returncode, 0, r_app.stderr)
        self.assertIn("applied irqs=5 threads=5 netdevs=2", r_app.stdout)

        expected_irq_aff = {"189": "4", "190": "1", "191": "2", "192": "4", "193": "8"}
        for irq_num, mask in expected_irq_aff.items():
            self.assertEqual((irq_dir / irq_num / "smp_affinity").read_text(encoding="utf-8").strip(), mask, irq_num)

        tlog = taskset_log.read_text(encoding="utf-8").splitlines()
        self.assertIn("-p -c 2 998", tlog)
        self.assertIn("-p -c 0 999", tlog)
        self.assertIn("-p -c 1 1000", tlog)
        self.assertIn("-p -c 2 1001", tlog)
        self.assertIn("-p -c 3 1002", tlog)

        for dev in ("eth0", "eth1"):
            for q in ("rx-0", "rx-1", "rx-2", "rx-3"):
                qd = sys_net / dev / "queues" / q
                self.assertEqual((qd / "rps_cpus").read_text(encoding="utf-8").strip(), "0", f"{dev}/{q}")
                self.assertEqual((qd / "rps_flow_cnt").read_text(encoding="utf-8").strip(), "0", f"{dev}/{q}")

    def test_uci_defaults_seeds_sw_flow_offload_and_respects_opt_out(self) -> None:
        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        stubs = self.tmp / "offload_stubs"
        stubs.mkdir()
        uci_log = self.tmp / "offload_uci.log"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f'#!/bin/sh\n'
            f'if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then cat >> "{msys_path(uci_log)}"; exit 0; fi\n'
            f'if [ "$1" = "-q" ] && [ "$2" = "get" ] && [ "$3" = "firewall.@defaults[0].flow_offloading" ]; then\n'
            f'  printf "%s" "${{TEST_FLOW_OFFLOAD:-}}"; exit 0\n'
            f'fi\n'
            f'if [ "$1" = "-q" ] && [ "$2" = "get" ] && [ "$3" = "lg6151m.offload" ]; then\n'
            f'  printf "%s" "${{TEST_OFFLOAD_SEC:-}}"; exit 0\n'
            f'fi\n'
            f'exit 0\n',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        # Fresh boot sets software+hardware flow offloading on and wed_mode='tx'.
        r_fresh = self._run_sh(defaults_script, env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}"})
        self.assertEqual(r_fresh.returncode, 0, r_fresh.stderr)
        txt = uci_log.read_text(encoding="utf-8")
        self.assertIn("set firewall.@defaults[0].flow_offloading='1'", txt)
        self.assertIn("set firewall.@defaults[0].flow_offloading_hw='1'", txt)
        self.assertIn("set lg6151m.offload.wed_mode='tx'", txt)

        # Post-restore with absent option seeds defaults.
        uci_log.write_text("", encoding="utf-8")
        r_empty = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1", "TEST_FLOW_OFFLOAD": ""},
        )
        self.assertEqual(r_empty.returncode, 0, r_empty.stderr)
        txt_empty = uci_log.read_text(encoding="utf-8")
        self.assertIn("set firewall.@defaults[0].flow_offloading='1'", txt_empty)
        self.assertIn("set firewall.@defaults[0].flow_offloading_hw='1'", txt_empty)
        self.assertIn("set lg6151m.offload.wed_mode='tx'", txt_empty)

        # Post-restore with explicit user opt-out ('0') and existing offload section preserves them.
        uci_log.write_text("", encoding="utf-8")
        r_optout = self._run_sh(
            defaults_script,
            env_extra={
                "PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}",
                "LG_POST_RESTORE": "1",
                "TEST_FLOW_OFFLOAD": "0",
                "TEST_OFFLOAD_SEC": "offload",
            },
        )
        self.assertEqual(r_optout.returncode, 0, r_optout.stderr)
        txt_optout = uci_log.read_text(encoding="utf-8")
        self.assertNotIn("flow_offloading", txt_optout)
        self.assertNotIn("lg6151m.offload.wed_mode", txt_optout)

    def test_offload_apply_preinit_status_and_set(self) -> None:
        script = BASE_FILES / "usr" / "sbin" / "lg6151m-offload-apply"
        root = self.tmp / "offload_apply"
        root.mkdir()
        uci_cfg = root / "lg6151m"
        offload_conf = root / "etc" / "offload.conf"
        modconf = root / "modules.d" / "mt7996e"
        wed_rx = root / "mt6990_wed_rx"
        wed_en = root / "wed_enable"
        debugfs = root / "debug"
        (debugfs / "ppe0").mkdir(parents=True)
        (debugfs / "ppe1").mkdir(parents=True)
        (debugfs / "wed1").mkdir(parents=True)
        (debugfs / "ppe0" / "bind").write_text("0001 BND IPv4\n0002 BND IPv4\n", encoding="utf-8")
        (debugfs / "ppe1" / "bind").write_text("0010 BND IPv6\n", encoding="utf-8")
        (debugfs / "wed1" / "ap_rro").write_text(
            "rx_pkts=12345 free_mpdu=8192 coh_wait=0 fdbk_full=0\n", encoding="utf-8"
        )
        wed_rx.write_text("0\n", encoding="utf-8")
        wed_en.write_text("Y\n", encoding="utf-8")
        uci_state = root / "uci_state.env"
        uci_state.write_text("SW=1\nHW=1\nWM=tx\n", encoding="utf-8")
        fw_calls = root / "fw.log"
        fw_stub = root / "firewall"
        fw_stub.write_text(f'#!/bin/sh\necho "$1" >> "{msys_path(fw_calls)}"\n', encoding="utf-8", newline="\n")
        fw_stub.chmod(0o755)
        nft_stub = root / "nft"
        nft_stub.write_text(
            '#!/bin/sh\n'
            f'. "{msys_path(uci_state)}"\n'
            'if [ "$HW" = "1" ]; then echo "table inet fw4 { flowtable ft { flags offload; } }"; fi\n',
            encoding="utf-8", newline="\n",
        )
        nft_stub.chmod(0o755)
        uci_stub = root / "uci"
        uci_stub.write_text(
            '#!/bin/sh\n'
            f'SF="{msys_path(uci_state)}"\n'
            '. "$SF"\n'
            'if [ "$1" = "-q" ] && [ "$2" = "get" ]; then\n'
            '  case "$3" in\n'
            '    *flow_offloading) echo "$SW" ;;\n'
            '    *flow_offloading_hw) echo "$HW" ;;\n'
            '    lg6151m.offload.wed_mode) echo "$WM" ;;\n'
            '  esac\n'
            '  exit 0\n'
            'fi\n'
            'if [ "$1" = "-q" ] && [ "$2" = "set" ]; then\n'
            '  case "$3" in\n'
            '    *flow_offloading=*) SW="${3#*=}" ;;\n'
            '    *flow_offloading_hw=*) HW="${3#*=}" ;;\n'
            '    lg6151m.offload.wed_mode=*) WM="${3#*=}" ;;\n'
            '  esac\n'
            '  printf "SW=%s\\nHW=%s\\nWM=%s\\n" "$SW" "$HW" "$WM" > "$SF"\n'
            '  exit 0\n'
            'fi\n'
            'exit 0\n',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        env = {
            "LG_UCI_CONFIG": msys_path(uci_cfg),
            "LG_OFFLOAD_CONF": msys_path(offload_conf),
            "LG_MT7996_MODCONF": msys_path(modconf),
            "LG_WED_RX_PARAM": msys_path(wed_rx),
            "LG_MT7996_WED_PARAM": msys_path(wed_en),
            "LG_DEBUGFS": msys_path(debugfs),
            "LG_FW_INIT": msys_path(fw_stub),
            "LG_NFT_BIN": msys_path(nft_stub),
            "LG_UCI_BIN": msys_path(uci_stub),
        }

        # --preinit across off / tx / full
        for mode, want_rx, want_mc in (
            ("off", "0", "mt7996e"),
            ("tx", "0", "mt7996e wed_enable=1"),
            ("full", "3", "mt7996e wed_enable=1"),
        ):
            uci_cfg.write_text(f"config offload 'offload'\n\toption wed_mode '{mode}'\n", encoding="utf-8")
            r = self._run_sh(script, "--preinit", env_extra=env)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(wed_rx.read_text(encoding="utf-8").strip(), want_rx)
            self.assertEqual(modconf.read_text(encoding="utf-8").strip(), want_mc)

        # status in full active mode
        wed_rx.write_text("3\n", encoding="utf-8")
        r_st = self._run_sh(script, "status", env_extra=env)
        self.assertEqual(r_st.returncode, 0, r_st.stderr)
        st = json.loads(r_st.stdout)
        self.assertTrue(st["ok"])
        self.assertTrue(st["hw_flow_active"])
        self.assertEqual(st["wed_mode_configured"], "full")
        self.assertEqual(st["wed_mode_active"], "full")
        self.assertFalse(st["reboot_required"])
        self.assertEqual(st["ppe0_bound"], 2)
        self.assertEqual(st["ppe1_bound"], 1)
        self.assertEqual(st["ap_rro_rx_pkts"], 12345)
        self.assertEqual(st["ap_rro_free_mpdu"], 8192)
        self.assertEqual(st["ap_rro_coh_wait"], 0)
        self.assertEqual(st["ap_rro_fdbk_full"], 0)

        # set 0 tx toggles both sw_flow and hw_flow off immediately (SQM/CAKE safe)
        uci_cfg.write_text("", encoding="utf-8")
        r_set = self._run_sh(script, "set", "0", "tx", env_extra=env)
        self.assertEqual(r_set.returncode, 0, r_set.stderr)
        st2 = json.loads(r_set.stdout)
        self.assertTrue(st2["ok"])
        self.assertFalse(st2["sw_flow_configured"])
        self.assertFalse(st2["hw_flow_configured"])
        self.assertFalse(st2["hw_flow_active"])
        self.assertEqual(st2["wed_mode_configured"], "tx")
        self.assertEqual(st2["wed_mode_active"], "full")
        self.assertTrue(st2["reboot_required"])
        self.assertEqual(offload_conf.read_text(encoding="utf-8").strip(), "wed_mode=tx")
        self.assertEqual(modconf.read_text(encoding="utf-8").strip(), "mt7996e wed_enable=1")
        self.assertIn("reload", fw_calls.read_text(encoding="utf-8"))

        # --preinit peeks pending sysupgrade.tgz when overlay offload.conf is not yet restored
        import io
        import tarfile

        upd_dir = root / "upd"
        upd_dir.mkdir()
        (upd_dir / "pending").write_text("mode=ab-apply\ntarget_slot=b\n", encoding="utf-8")
        cmdline = root / "cmdline"
        cmdline.write_text("root=/dev/mmcblk0p39 bootslot=b\n", encoding="utf-8")
        with tarfile.open(upd_dir / "sysupgrade.tgz", "w:gz") as tf:
            data = b"wed_mode=full\n"
            info = tarfile.TarInfo("etc/lg6151m/offload.conf")
            info.size = len(data)
            tf.addfile(info, io.BytesIO(data))
        missing_conf = root / "missing_offload.conf"
        env_peek = dict(env, LG_OFFLOAD_CONF=msys_path(missing_conf), LG_UPDATE_DIR=msys_path(upd_dir), LG_CMDLINE=msys_path(cmdline))
        r_pk = self._run_sh(script, "--preinit", env_extra=env_peek)
        self.assertEqual(r_pk.returncode, 0, r_pk.stderr)
        self.assertEqual(wed_rx.read_text(encoding="utf-8").strip(), "3")

        # invalid set rejected
        for bad_args in (("2", "tx"), ("1", "wo")):
            r_bad = self._run_sh(script, "set", *bad_args, env_extra=env)
            self.assertNotEqual(r_bad.returncode, 0)
            self.assertFalse(json.loads(r_bad.stdout)["ok"])

    def test_uci_defaults_bumps_apk_db_mtime_deterministically_per_ui_change(self) -> None:
        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        bust_script = BASE_FILES / "usr" / "sbin" / "lg6151m-luci-cache-bust"
        ui_root = self.tmp / "ui_root"
        (ui_root / "etc").mkdir(parents=True)
        (ui_root / "usr" / "share" / "luci" / "menu.d").mkdir(parents=True)
        (ui_root / "www" / "luci-static" / "resources" / "lg6151m").mkdir(parents=True)
        (ui_root / "www" / "luci-static" / "resources" / "view" / "lg6151m").mkdir(parents=True)
        (ui_root / "usr" / "lib" / "lua" / "luci" / "i18n").mkdir(parents=True)
        apk_db = self.tmp / "installed"
        apk_db.write_text("pkg\n", encoding="utf-8")
        stamp_file = self.tmp / "luci-asset-stamp"
        tmp_cache = self.tmp / "luci_tmp"
        tmp_cache.mkdir()
        rel = ui_root / "etc" / "lg6151m-release"
        menu = ui_root / "usr" / "share" / "luci" / "menu.d" / "lg6151m.json"
        rpc = ui_root / "www" / "luci-static" / "resources" / "lg6151m" / "rpc.js"
        css = ui_root / "www" / "luci-static" / "resources" / "lg6151m" / "lg6151m.css"
        lmo = ui_root / "usr" / "lib" / "lua" / "luci" / "i18n" / "lg6151m.zh-cn.lmo"
        rel.write_text('{"version":"6.0.0-alpha.9"}\n', encoding="utf-8")
        menu.write_text("{}\n", encoding="utf-8")
        rpc.write_text("v1\n", encoding="utf-8")
        css.write_text("body{}\n", encoding="utf-8")
        lmo.write_bytes(b"lmo-v1")

        # Restricted PATH deliberately omits cksum (absent in BusyBox).
        import shutil
        rpath = self.tmp / "busybox_path"
        rpath.mkdir()
        for tool in ("sh", "cat", "sha256sum", "awk", "touch", "date", "rm", "mkdir", "dirname", "sort", "grep", "sed", "mv", "mktemp", "chmod", "tr"):
            found = shutil.which(tool)
            if found:
                link = rpath / tool
                if not link.exists():
                    link.symlink_to(found)
        for stub_name in ("uci", "logger"):
            st = rpath / stub_name
            st.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
            st.chmod(0o755)
        self.assertFalse((rpath / "cksum").exists())

        env = {
            "PATH": msys_path(rpath),
            "LG_APK_DB": msys_path(apk_db),
            "LG_UI_ROOT": msys_path(ui_root),
            "LG_LUCI_CACHE_BUST": msys_path(bust_script),
            "LG_LUCI_STAMP_FILE": msys_path(stamp_file),
            "LG_LUCI_TMP_DIR": msys_path(tmp_cache),
            "LG_POST_RESTORE": "1",
        }

        stale_idx = tmp_cache / "luci-indexcache.deadbeef.json"
        stale_idx.write_text("{}", encoding="utf-8")
        r1 = self._run_sh(defaults_script, env_extra=env)
        self.assertEqual(r1.returncode, 0, r1.stderr)
        m1 = int(apk_db.stat().st_mtime)
        self.assertGreater(m1, 1800000001)
        self.assertFalse(stale_idx.exists())

        seen = {m1}
        for target_file, payload in (
            (rpc, b"v2-with-callWifiwanStatus\n"),
            (css, b"body{color:red}\n"),
            (lmo, b"lmo-v2"),
            (rel, b'{"version":"6.0.0-alpha.10"}\n'),
        ):
            target_file.write_bytes(payload)
            stale_idx.write_text("{}", encoding="utf-8")
            r = self._run_sh(bust_script, "--apply", env_extra=env)
            self.assertEqual(r.returncode, 0, r.stderr)
            mt = int(apk_db.stat().st_mtime)
            self.assertGreater(mt, 1800000001)
            self.assertNotIn(mt, seen, f"mtime did not change after editing {target_file.name}")
            self.assertFalse(stale_idx.exists())
            seen.add(mt)

        # Simulate apk resetting mtime back to SOURCE_DATE_EPOCH; helper restores exact content hash.
        expected = int(self._run_sh(bust_script, "--print", env_extra=env).stdout.strip())
        os.utime(apk_db, (1700000000, 1700000000))
        r_fix = self._run_sh(bust_script, "--apply", env_extra=env)
        self.assertEqual(r_fix.returncode, 0, r_fix.stderr)
        self.assertEqual(int(apk_db.stat().st_mtime), expected)

    def test_target_feed_scripts_never_call_missing_busybox_cksum(self) -> None:
        feed_root = ROOT / "openwrt" / "feed"
        offenders: list[str] = []
        for path in sorted(feed_root.rglob("*")):
            if not path.is_file() or path.suffix in {".c", ".h", ".js", ".css", ".po", ".json", ".md"}:
                continue
            head = path.read_bytes()[:64]
            if not head.startswith(b"#!/bin/sh"):
                continue
            txt = path.read_text(encoding="utf-8", errors="replace")
            for lineno, line in enumerate(txt.splitlines(), 1):
                stripped = line.strip()
                if stripped.startswith("#"):
                    continue
                if re.search(r"\bcksum\b", stripped):
                    offenders.append(f"{path.relative_to(ROOT)}:{lineno}")
        self.assertEqual(offenders, [], f"target shell scripts call cksum (missing in BusyBox): {offenders}")

    def test_wanprobe_sync_dns_and_v6_and_on_switch(self) -> None:
        stubs = self.tmp / "wp2_stubs"
        stubs.mkdir()
        wp_state = self.tmp / "wp2.state"
        resolv_auto = self.tmp / "resolv.conf.auto"
        resolv_up = self.tmp / "resolv.conf.upstream"
        wan6_routes = self.tmp / "wan6.routes"
        ip_log = self.tmp / "wp2_ip.log"
        nft_log = self.tmp / "wp2_nft.log"

        uci_stub = stubs / "uci"
        uci_stub.write_text(
            """#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
  case "$3" in
    lg6151m.wanprobe.enabled) printf '1' ;;
    lg6151m.wanprobe.primary_iface) printf 'wan' ;;
    lg6151m.wanprobe.backup_iface) printf 'wwan' ;;
    lg6151m.wanprobe.target) printf 'auto' ;;
    lg6151m.wanprobe.interval) printf '1' ;;
    lg6151m.wanprobe.timeout) printf '1' ;;
    lg6151m.wanprobe.fail_threshold) printf '3' ;;
    lg6151m.wanprobe.recover_threshold) printf '5' ;;
    lg6151m.wanprobe.demote_metric) printf '250' ;;
    network.wan.metric) printf '10' ;;
  esac
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        ubus_stub = stubs / "ubus"
        ubus_stub.write_text(
            """#!/bin/sh
if [ "$2" = "network.interface.wan" ]; then
  printf 'WAN|1|eth1|192.0.2.1|192.0.2.10\\n'
else
  printf 'WWAN|1|wwan0||10.0.0.5\\n'
fi
""",
            encoding="utf-8", newline="\n",
        )
        ubus_stub.chmod(0o755)

        jf_stub = stubs / "jsonfilter"
        jf_stub.write_text(
            """#!/bin/sh
line=$(cat)
rest=${line#*|}
up=${rest%%|*}; rest=${rest#*|}
dev=${rest%%|*}; rest=${rest#*|}
gw=${rest%%|*}; ip4=${rest#*|}
case "$2" in
  "@.up") [ "$up" = "1" ] && printf 'true' || printf 'false' ;;
  "@.l3_device"|"@.device") printf '%s' "$dev" ;;
  *'ipv4-address'*) printf '%s' "$ip4" ;;
  *) printf '%s' "$gw" ;;
esac
""",
            encoding="utf-8", newline="\n",
        )
        jf_stub.chmod(0o755)

        ip_stub = stubs / "ip"
        ip_stub.write_text(
            f"""#!/bin/sh
echo "$*" >> "{msys_path(ip_log)}"
if [ "$1" = "-6" ] && [ "$2" = "route" ] && [ "$3" = "show" ]; then
  echo "default from 2001:db8::/64 via fe80::1 proto static metric 12 pref medium"
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        ip_stub.chmod(0o755)

        nft_stub = stubs / "nft"
        nft_stub.write_text(f'#!/bin/sh\necho "$*" >> "{msys_path(nft_log)}"\nexit 0\n', encoding="utf-8", newline="\n")
        nft_stub.chmod(0o755)

        pidof_stub = stubs / "pidof"
        pidof_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        pidof_stub.chmod(0o755)

        logger_stub = stubs / "logger"
        logger_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        logger_stub.chmod(0o755)

        env = {
            "LG_UCI_BIN": msys_path(uci_stub),
            "LG_UBUS_BIN": msys_path(ubus_stub),
            "LG_JSONFILTER_BIN": msys_path(jf_stub),
            "LG_IP_BIN": msys_path(ip_stub),
            "LG_NFT_BIN": msys_path(nft_stub),
            "LG_PIDOF_BIN": msys_path(pidof_stub),
            "LG_LOGGER_BIN": msys_path(logger_stub),
            "LG_WANPROBE_STATE": msys_path(wp_state),
            "LG_RESOLV_AUTO": msys_path(resolv_auto),
            "LG_RESOLV_UPSTREAM": msys_path(resolv_up),
            "LG_WAN6_ROUTES": msys_path(wan6_routes),
        }

        resolv_auto.write_text(
            "# Interface wan\n"
            "nameserver 192.0.2.53\n"
            "nameserver 192.0.2.53\n"
            "# Interface wwan\n"
            "nameserver 198.51.100.53\n"
            "nameserver 198.51.100.54\n",
            encoding="utf-8", newline="\n",
        )
        wp_state.write_text("primary_iface=wan\nprimary_state=demoted\nactive_uplink=wwan\n", encoding="utf-8", newline="\n")

        r1 = self._run_sh(WANPROBE_BIN, "on-switch", "wwan", "wan", "eth1", "192.0.2.10", "probe_timeout", env_extra=env)
        self.assertEqual(r1.returncode, 0, r1.stderr)
        self.assertIn("flush flowtable inet fw4 ft", nft_log.read_text(encoding="utf-8"))
        # Upstream snapshot saved & active DNS filtered to wwan only.
        self.assertIn("# Interface wan", resolv_up.read_text(encoding="utf-8"))
        auto_txt = resolv_auto.read_text(encoding="utf-8")
        self.assertIn("# lg6151m-wanprobe active=wwan", auto_txt)
        self.assertIn("nameserver 198.51.100.53", auto_txt)
        self.assertNotIn("192.0.2.53", auto_txt)
        # IPv6 default route deleted with explicit dev eth1.
        self.assertIn("-6 route del default from 2001:db8::/64 via fe80::1 proto static metric 12 pref medium dev eth1",
                      ip_log.read_text(encoding="utf-8"))

        # Recovery restores wan DNS from preserved upstream snapshot and restores IPv6 route.
        wp_state.write_text("primary_iface=wan\nprimary_state=healthy\nactive_uplink=wan\n", encoding="utf-8", newline="\n")
        r2 = self._run_sh(WANPROBE_BIN, "on-switch", "wan", "wwan", "wwan0", "10.0.0.5", "probe_ok", env_extra=env)
        self.assertEqual(r2.returncode, 0, r2.stderr)
        auto_rec = resolv_auto.read_text(encoding="utf-8")
        self.assertIn("# lg6151m-wanprobe active=wan", auto_rec)
        self.assertEqual(auto_rec.count("192.0.2.53"), 1)
        self.assertNotIn("198.51.100.53", auto_rec)
        self.assertIn("-6 route replace default from 2001:db8::/64 via fe80::1 proto static metric 12 pref medium dev eth1",
                      ip_log.read_text(encoding="utf-8"))
        self.assertFalse(wan6_routes.exists())

    def test_uci_defaults_upgrades_legacy_wanprobe_and_preserves_custom(self) -> None:
        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        stubs = self.tmp / "wp_upg_stubs"
        stubs.mkdir()
        uci_log = self.tmp / "wp_upg.log"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f"""#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then cat >> "{msys_path(uci_log)}"; exit 0; fi
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
  case "$3" in
    lg6151m.wanprobe) printf 'wanprobe' ;;
    lg6151m.wanprobe.target) printf '%s' "${{WP_T:-gateway}}" ;;
    lg6151m.wanprobe.interval) printf '%s' "${{WP_I:-5}}" ;;
    lg6151m.wanprobe.timeout) printf '%s' "${{WP_TO:-2}}" ;;
    lg6151m.wanprobe.fail_threshold) printf '%s' "${{WP_FT:-3}}" ;;
    lg6151m.wanprobe.recover_threshold) printf '%s' "${{WP_RT:-2}}" ;;
  esac
  exit 0
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        r_upg = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1"},
        )
        self.assertEqual(r_upg.returncode, 0, r_upg.stderr)
        upg_txt = uci_log.read_text(encoding="utf-8")
        self.assertIn("set lg6151m.wanprobe.target='auto'", upg_txt)
        self.assertIn("set lg6151m.wanprobe.interval='1'", upg_txt)
        self.assertIn("set lg6151m.wanprobe.recover_threshold='5'", upg_txt)

        # Custom user interval is preserved untouched.
        uci_log.write_text("", encoding="utf-8")
        r_cust = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1", "WP_I": "10"},
        )
        self.assertEqual(r_cust.returncode, 0, r_cust.stderr)
        self.assertNotIn("lg6151m.wanprobe", uci_log.read_text(encoding="utf-8"))

    def test_uci_defaults_migrates_legacy_egress_mode(self) -> None:
        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        stubs = self.tmp / "eg_mig_stubs"
        stubs.mkdir()
        uci_log = self.tmp / "eg_mig.log"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f"""#!/bin/sh
if [ "$1" = "-q" ] && [ "$2" = "batch" ]; then cat >> "{msys_path(uci_log)}"; exit 0; fi
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
  case "$3" in
    lg6151m.egress) printf 'egress' ;;
    lg6151m.egress.mode) printf '%s' "${{EG_MODE:-wan_failover}}" ;;
    lg6151m.egress.weight_wan) printf '%s' "${{EG_WWAN:-2}}" ;;
    lg6151m.egress.weight_wwan) printf '%s' "${{EG_WWWAN:-0}}" ;;
    lg6151m.egress.weight_wifiwan) printf '%s' "${{EG_WWIFI:-1}}" ;;
    lg6151m.egress.role_*) printf '' ;;
    lg6151m.wanprobe) printf 'wanprobe' ;;
    lg6151m.wanprobe.target) printf 'auto' ;;
  esac
  exit 0
fi
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        r1 = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1", "EG_MODE": "wan_failover"},
        )
        self.assertEqual(r1.returncode, 0, r1.stderr)
        t1 = uci_log.read_text(encoding="utf-8")
        self.assertIn("set lg6151m.egress.role_wan='active'", t1)
        self.assertIn("set lg6151m.egress.role_wwan='standby'", t1)
        self.assertIn("set lg6151m.egress.role_wifiwan='standby'", t1)
        self.assertIn("delete lg6151m.egress.mode", t1)

        uci_log.write_text("", encoding="utf-8")
        r2 = self._run_sh(
            defaults_script,
            env_extra={"PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}", "LG_POST_RESTORE": "1", "EG_MODE": "balance"},
        )
        self.assertEqual(r2.returncode, 0, r2.stderr)
        t2 = uci_log.read_text(encoding="utf-8")
        self.assertIn("set lg6151m.egress.role_wan='active'", t2)
        self.assertIn("set lg6151m.egress.role_wwan='disabled'", t2)
        self.assertIn("set lg6151m.egress.weight_wwan='1'", t2)
        self.assertIn("set lg6151m.egress.role_wifiwan='active'", t2)
        self.assertIn("delete lg6151m.egress.mode", t2)

    def test_egress_balance_apply_and_clear(self) -> None:
        egress_bin = BASE_FILES / "usr" / "sbin" / "lg6151m-egress"
        stubs = self.tmp / "eg_stubs"
        stubs.mkdir()
        eg_cfg = self.tmp / "eg_cfg.env"
        eg_cfg.write_text(
            "MODE=\nPOLICY=flow\nRWAN=active\nRWWAN=active\nRWIFI=active\n"
            "WWAN=2\nWWWAN=1\nWWIFI=1\nPWAN=1\nPWWAN=2\nPWIFI=3\n",
            encoding="utf-8", newline="\n",
        )
        ip_log = self.tmp / "eg_ip.log"
        nft_log = self.tmp / "eg_nft.log"
        resolv_up = self.tmp / "eg_resolv.up"
        resolv_up.write_text(
            "# Interface wan\nnameserver 192.0.2.53\n"
            "# Interface wwan\nnameserver 198.51.100.53\n"
            "# Interface wifiwan\nnameserver 203.0.113.53\n",
            encoding="utf-8", newline="\n",
        )

        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f'''#!/bin/sh
. "{msys_path(eg_cfg)}"
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
  case "$3" in
    lg6151m.egress.mode) printf '%s' "$MODE" ;;
    lg6151m.egress.policy) printf '%s' "$POLICY" ;;
    lg6151m.egress.role_wan) printf '%s' "$RWAN" ;;
    lg6151m.egress.role_wwan) printf '%s' "$RWWAN" ;;
    lg6151m.egress.role_wifiwan) printf '%s' "$RWIFI" ;;
    lg6151m.egress.weight_wan) printf '%s' "$WWAN" ;;
    lg6151m.egress.weight_wwan) printf '%s' "$WWWAN" ;;
    lg6151m.egress.weight_wifiwan) printf '%s' "$WWIFI" ;;
    lg6151m.egress.priority_wan) printf '%s' "$PWAN" ;;
    lg6151m.egress.priority_wwan) printf '%s' "$PWWAN" ;;
    lg6151m.egress.priority_wifiwan) printf '%s' "$PWIFI" ;;
  esac
fi
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        ubus_stub = stubs / "ubus"
        ubus_stub.write_text(
            '''#!/bin/sh
case "$2" in
  network.interface.wan) printf '1|eth1|192.0.2.1|192.0.2.2|24\\n' ;;
  network.interface.wwan) printf '1|wwan0|0.0.0.0|10.0.0.2|29\\n' ;;
  network.interface.wifiwan) printf '1|phy1-sta0|203.0.113.1|203.0.113.2|24\\n' ;;
  network.interface.lan) printf '1|br-lan||192.168.9.1|24\\n' ;;
  network.interface.guest) printf '1|br-guest||192.168.10.1|24\\n' ;;
esac
''',
            encoding="utf-8", newline="\n",
        )
        ubus_stub.chmod(0o755)

        jf_stub = stubs / "jsonfilter"
        jf_stub.write_text(
            '''#!/bin/sh
IFS='|' read -r up dev gw ip4 mask
case "$2" in
  "@.up") [ "$up" = "1" ] && printf 'true' || printf 'false' ;;
  "@.l3_device"|"@.device") printf '%s' "$dev" ;;
  '@.route[@.target="0.0.0.0" && @.mask=0].nexthop') printf '%s' "$gw" ;;
  '@["ipv4-address"][0].address') printf '%s' "$ip4" ;;
  '@["ipv4-address"][0].mask') printf '%s' "$mask" ;;
esac
''',
            encoding="utf-8", newline="\n",
        )
        jf_stub.chmod(0o755)

        ip_stub = stubs / "ip"
        ip_stub.write_text(
            f'''#!/bin/sh
echo "$*" >> "{msys_path(ip_log)}"
if [ "$1" = "rule" ] && [ "$2" = "del" ]; then exit 1; fi
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        ip_stub.chmod(0o755)

        nft_stub = stubs / "nft"
        nft_stub.write_text(
            f'''#!/bin/sh
echo "nft $*" >> "{msys_path(nft_log)}"
if [ "$1" = "-f" ]; then
  cat >> "{msys_path(nft_log)}"
fi
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        nft_stub.chmod(0o755)

        logger_stub = stubs / "logger"
        logger_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        logger_stub.chmod(0o755)

        env = {
            "LG_UCI_BIN": msys_path(uci_stub),
            "LG_UBUS_BIN": msys_path(ubus_stub),
            "LG_JSONFILTER_BIN": msys_path(jf_stub),
            "LG_IP_BIN": msys_path(ip_stub),
            "LG_NFT_BIN": msys_path(nft_stub),
            "LG_LOGGER_BIN": msys_path(logger_stub),
            "LG_RESOLV_UPSTREAM": msys_path(resolv_up),
            "LG_RESOLV_AUTO": msys_path(resolv_up),
        }

        # 3-way active weighted aggregation (numgen).
        r = self._run_sh(egress_bin, "apply", "wan,wwan,wifiwan", env_extra=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        ip_txt = ip_log.read_text(encoding="utf-8")
        self.assertIn("rule add pref 100 from all lookup main suppress_prefixlength 0", ip_txt)
        self.assertIn("route replace default via 192.0.2.1 dev eth1 onlink table 101", ip_txt)
        self.assertIn("route replace default dev wwan0 scope link src 10.0.0.2 table 102", ip_txt)
        self.assertNotIn("via 0.0.0.0", ip_txt)
        self.assertIn("route replace default via 203.0.113.1 dev phy1-sta0 onlink table 103", ip_txt)
        self.assertIn("to 192.0.2.53/32 lookup 101", ip_txt)
        self.assertIn("to 198.51.100.53/32 lookup 102", ip_txt)
        self.assertIn("to 203.0.113.53/32 lookup 103", ip_txt)
        self.assertIn("rule add pref 201 fwmark 0x00000100/0x00000f00 lookup 101", ip_txt)

        nft_txt = nft_log.read_text(encoding="utf-8")
        self.assertIn("table inet lg6151m_egress", nft_txt)
        # Critical ordering: ct mark restore MUST precede iifname filter.
        self.assertLess(nft_txt.index("ct mark & 0x00000f00 != 0"), nft_txt.index("iifname !="))
        self.assertIn("numgen inc mod 4 map { 0 : 0x00000100, 1 : 0x00000200, 2 : 0x00000300, 3 : 0x00000100 }", nft_txt)

        # Sticky policy with 2-way active + 1 disabled emits jhash and excludes disabled.
        nft_log.write_text("", encoding="utf-8")
        eg_cfg.write_text(
            "MODE=\nPOLICY=sticky\nRWAN=active\nRWWAN=active\nRWIFI=disabled\n"
            "WWAN=2\nWWWAN=1\nWWIFI=1\nPWAN=1\nPWWAN=2\nPWIFI=3\n",
            encoding="utf-8", newline="\n",
        )
        r_st = self._run_sh(egress_bin, "apply", "wan,wwan,wifiwan", env_extra=env)
        self.assertEqual(r_st.returncode, 0, r_st.stderr)
        nft_st = nft_log.read_text(encoding="utf-8")
        self.assertIn("jhash ip saddr . ip daddr mod 3 map", nft_st)
        self.assertNotIn("0x00000300", nft_st)

        # Legacy mode=balance fallback when role_* are empty.
        nft_log.write_text("", encoding="utf-8")
        eg_cfg.write_text(
            "MODE=balance\nPOLICY=flow\nRWAN=\nRWWAN=\nRWIFI=\n"
            "WWAN=2\nWWWAN=1\nWWIFI=0\nPWAN=1\nPWWAN=2\nPWIFI=3\n",
            encoding="utf-8", newline="\n",
        )
        r_leg = self._run_sh(egress_bin, "apply", env_extra=env)
        self.assertEqual(r_leg.returncode, 0, r_leg.stderr)
        nft_leg = nft_log.read_text(encoding="utf-8")
        self.assertIn("numgen inc mod 3 map", nft_leg)
        self.assertNotIn("0x00000300", nft_leg)

        # Single selected uplink clears nft table & flushes tables 101/102/103 (zero mangle overhead).
        ip_log.write_text("", encoding="utf-8")
        nft_log.write_text("", encoding="utf-8")
        r_one = self._run_sh(egress_bin, "apply", "wwan", env_extra=env)
        self.assertEqual(r_one.returncode, 0, r_one.stderr)
        self.assertIn("delete table inet lg6151m_egress", nft_log.read_text(encoding="utf-8"))
        self.assertNotIn("meta mark set", nft_log.read_text(encoding="utf-8"))
        clr_one = ip_log.read_text(encoding="utf-8")
        self.assertIn("route flush table 101", clr_one)
        self.assertIn("route flush table 102", clr_one)
        self.assertIn("route flush table 103", clr_one)

        # Clear flushes tables 101/102/103.
        ip_log.write_text("", encoding="utf-8")
        r_clr = self._run_sh(egress_bin, "clear", env_extra=env)
        self.assertEqual(r_clr.returncode, 0, r_clr.stderr)
        clr_txt = ip_log.read_text(encoding="utf-8")
        self.assertIn("route flush table 101", clr_txt)
        self.assertIn("route flush table 102", clr_txt)
        self.assertIn("route flush table 103", clr_txt)

    def test_wanprobe_on_balance_change_merges_healthy_dns(self) -> None:
        stubs = self.tmp / "wpbal_stubs"
        stubs.mkdir()
        wp_state = self.tmp / "wpbal.state"
        resolv_up = self.tmp / "wpbal_resolv.up"
        resolv_auto = self.tmp / "wpbal_resolv.auto"
        wan6_routes = self.tmp / "wpbal_wan6.routes"
        eg_log = self.tmp / "wpbal_eg.log"
        nft_log = self.tmp / "wpbal_nft.log"
        ip_log = self.tmp / "wpbal_ip.log"

        resolv_up.write_text(
            "# Interface wan\nnameserver 192.0.2.53\n"
            "# Interface wwan\nnameserver 198.51.100.53\n"
            "# Interface wifiwan\nnameserver 203.0.113.53\n",
            encoding="utf-8", newline="\n",
        )
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            '''#!/bin/sh
case "$3" in
  lg6151m.egress.role_wan) printf 'active' ;;
  lg6151m.egress.role_wwan) printf 'standby' ;;
  lg6151m.egress.role_wifiwan) printf 'disabled' ;;
  lg6151m.egress.weight_*) printf '1' ;;
  lg6151m.egress.priority_*) printf '1' ;;
esac
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        ubus_stub = stubs / "ubus"
        ubus_stub.write_text('#!/bin/sh\n[ "$2" = "network.interface.wan" ] && printf "1|eth1|192.0.2.1|192.0.2.2\\n"\n', encoding="utf-8", newline="\n")
        ubus_stub.chmod(0o755)
        jf_stub = stubs / "jsonfilter"
        jf_stub.write_text(
            '#!/bin/sh\nIFS="|" read -r up dev gw ip4\ncase "$2" in @.up) echo true;; @.l3_device|@.device) echo "$dev";; esac\n',
            encoding="utf-8", newline="\n",
        )
        jf_stub.chmod(0o755)
        ip_stub = stubs / "ip"
        ip_stub.write_text(
            f'''#!/bin/sh
echo "$*" >> "{msys_path(ip_log)}"
if [ "$1" = "-6" ] && [ "$2" = "route" ] && [ "$3" = "show" ]; then
  echo "default from 2001:db8::/64 via fe80::1 proto static metric 10 pref medium"
fi
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        ip_stub.chmod(0o755)
        eg_stub = stubs / "egress"
        eg_stub.write_text(f'#!/bin/sh\necho "$*" >> "{msys_path(eg_log)}"\nexit 0\n', encoding="utf-8", newline="\n")
        eg_stub.chmod(0o755)
        nft_stub = stubs / "nft"
        nft_stub.write_text(f'#!/bin/sh\necho "$*" >> "{msys_path(nft_log)}"\nexit 0\n', encoding="utf-8", newline="\n")
        nft_stub.chmod(0o755)
        logger_stub = stubs / "logger"
        logger_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        logger_stub.chmod(0o755)
        pidof_stub = stubs / "pidof"
        pidof_stub.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8", newline="\n")
        pidof_stub.chmod(0o755)

        env = {
            "LG_UCI_BIN": msys_path(uci_stub),
            "LG_UBUS_BIN": msys_path(ubus_stub),
            "LG_JSONFILTER_BIN": msys_path(jf_stub),
            "LG_IP_BIN": msys_path(ip_stub),
            "LG_EGRESS_BIN": msys_path(eg_stub),
            "LG_NFT_BIN": msys_path(nft_stub),
            "LG_LOGGER_BIN": msys_path(logger_stub),
            "LG_PIDOF_BIN": msys_path(pidof_stub),
            "LG_WANPROBE_STATE": msys_path(wp_state),
            "LG_RESOLV_UPSTREAM": msys_path(resolv_up),
            "LG_RESOLV_AUTO": msys_path(resolv_auto),
            "LG_WAN6_ROUTES": msys_path(wan6_routes),
        }
        # Failover to wwan: excludes wan & disabled wifiwan DNS, demotes wan6.
        r = self._run_sh(WANPROBE_BIN, "on-balance-change", "wwan", "wan", "", "", "probe_timeout", env_extra=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("apply wwan", eg_log.read_text(encoding="utf-8"))
        self.assertIn("flush flowtable inet fw4 ft", nft_log.read_text(encoding="utf-8"))
        auto_txt = resolv_auto.read_text(encoding="utf-8")
        self.assertIn("198.51.100.53", auto_txt)
        self.assertNotIn("192.0.2.53", auto_txt)
        self.assertNotIn("203.0.113.53", auto_txt)
        self.assertIn("-6 route del default from 2001:db8::/64 via fe80::1 proto static metric 10 pref medium dev eth1",
                      ip_log.read_text(encoding="utf-8"))

        # Recovery to wan: restores wan DNS & wan6 route.
        r2 = self._run_sh(WANPROBE_BIN, "on-balance-change", "wan", "wwan", "", "", "probe_ok", env_extra=env)
        self.assertEqual(r2.returncode, 0, r2.stderr)
        auto_rec = resolv_auto.read_text(encoding="utf-8")
        self.assertIn("192.0.2.53", auto_rec)
        self.assertNotIn("198.51.100.53", auto_rec)
        self.assertNotIn("203.0.113.53", auto_rec)
        self.assertIn("-6 route replace default from 2001:db8::/64 via fe80::1 proto static metric 10 pref medium dev eth1",
                      ip_log.read_text(encoding="utf-8"))

    def test_wifi_relay_apply_mlo_guard_and_firstboot_gate(self) -> None:
        relay_bin = BASE_FILES / "usr" / "sbin" / "lg6151m-wifi-relay"
        stubs = self.tmp / "wr_stubs"
        stubs.mkdir()
        wr_env = self.tmp / "wr.env"
        wr_state = self.tmp / "wifi-relay.state"
        uci_log = self.tmp / "wr_uci.log"
        wifi_log = self.tmp / "wr_wifi.log"
        fb_flag = self.tmp / "wr_fb.pending"

        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f'''#!/bin/sh
. "{msys_path(wr_env)}"
if [ "$1" = "-q" ] && [ "$2" = "get" ]; then
  case "$3" in
    lg6151m.wifi_relay.enabled) printf '%s' "$EN" ;;
    lg6151m.wifi_relay.device) printf '%s' "$DEV" ;;
    lg6151m.wifi_relay.ssid) printf '%s' "$SSID" ;;
    lg6151m.wifi_relay.bssid) printf '' ;;
    lg6151m.wifi_relay.encryption) printf 'psk2' ;;
    lg6151m.wifi_relay.key) printf 'TestPass1234' ;;
    lg6151m.wifi_relay.watchdog) printf '1' ;;
    lg6151m.wifi_relay.saved_device) printf '%s' "${{SAVED_DEV:-}}" ;;
    lg6151m.wifi_relay.saved_channel) printf '%s' "${{SAVED_CH:-}}" ;;
    wireless.radio1.channel) printf '%s' "${{CH:-auto}}" ;;
    wireless.wifi_relay_sta) printf 'wifi-iface' ;;
    network.wifiwan) printf 'interface' ;;
  esac
  exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "show" ] && [ "$3" = "wireless" ]; then
  if [ "$MLO" = "1" ]; then
    printf "wireless.ap0=wifi-iface\\nwireless.ap0.device='radio0 radio1'\\nwireless.ap0.mode='ap'\\nwireless.ap0.mlo='1'\\nwireless.ap0.disabled='0'\\n"
  elif [ "$SHARED" = "1" ]; then
    printf "wireless.ap0=wifi-iface\\nwireless.ap0.device='radio1'\\nwireless.ap0.mode='ap'\\nwireless.ap0.disabled='0'\\n"
  fi
  exit 0
fi
if [ "$1" = "-q" ] && [ "$2" = "set" ]; then
  echo "set $3" >> "{msys_path(uci_log)}"
elif [ "$1" = "-q" ] && [ "$2" = "delete" ]; then
  echo "delete $3" >> "{msys_path(uci_log)}"
fi
exit 0
''',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)
        wifi_stub = stubs / "wifi"
        wifi_stub.write_text(f'#!/bin/sh\necho "$*" >> "{msys_path(wifi_log)}"\n', encoding="utf-8", newline="\n")
        wifi_stub.chmod(0o755)
        if_stub = stubs / "ifcmd"
        if_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        if_stub.chmod(0o755)
        logger_stub = stubs / "logger"
        logger_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        logger_stub.chmod(0o755)

        env = {
            "LG_UCI_BIN": msys_path(uci_stub),
            "LG_WIFI_BIN": msys_path(wifi_stub),
            "LG_IFUP_BIN": msys_path(if_stub),
            "LG_IFDOWN_BIN": msys_path(if_stub),
            "LG_LOGGER_BIN": msys_path(logger_stub),
            "LG_WIFI_RELAY_STATE": msys_path(wr_state),
            "LG_FIRSTBOOT_FLAG": msys_path(fb_flag),
        }

        # 1. First-boot gate blocks enabling relay.
        fb_flag.write_text("", encoding="utf-8")
        wr_env.write_text("EN=1\nDEV=radio1\nSSID=TestAP\nMLO=0\nSHARED=0\n", encoding="utf-8", newline="\n")
        r_fb = self._run_sh(relay_bin, "apply", env_extra=env)
        self.assertNotEqual(r_fb.returncode, 0)
        self.assertIn("first-boot", wr_state.read_text(encoding="utf-8"))
        fb_flag.unlink()

        # 2. MLO coexistence allowed: saves fixed channel, follows auto, reports mlo_shared=1.
        wr_env.write_text("EN=1\nDEV=radio1\nSSID=TestAP\nMLO=1\nSHARED=1\nCH=36\n", encoding="utf-8", newline="\n")
        r_mlo = self._run_sh(relay_bin, "apply", env_extra=env)
        self.assertEqual(r_mlo.returncode, 0, r_mlo.stderr)
        mlo_state = wr_state.read_text(encoding="utf-8")
        self.assertIn("mlo_shared=1", mlo_state)
        self.assertIn("state=connecting", mlo_state)
        ut = uci_log.read_text(encoding="utf-8")
        self.assertIn("set lg6151m.wifi_relay.saved_device=radio1", ut)
        self.assertIn("set lg6151m.wifi_relay.saved_channel=36", ut)
        self.assertIn("set wireless.radio1.channel=auto", ut)
        self.assertIn("set wireless.wifi_relay_sta.mode=sta", ut)
        self.assertIn("set wireless.wifi_relay_sta.network=wifiwan", ut)
        self.assertIn("reload radio1", wifi_log.read_text(encoding="utf-8"))

        # 3. Disabling relay restores saved fixed channel and clears saved keys.
        uci_log.write_text("", encoding="utf-8", newline="\n")
        wr_env.write_text("EN=0\nDEV=radio1\nSSID=TestAP\nMLO=1\nSHARED=1\nSAVED_DEV=radio1\nSAVED_CH=36\n", encoding="utf-8", newline="\n")
        r_dis = self._run_sh(relay_bin, "apply", env_extra=env)
        self.assertEqual(r_dis.returncode, 0, r_dis.stderr)
        ut_dis = uci_log.read_text(encoding="utf-8")
        self.assertIn("set wireless.radio1.channel=36", ut_dis)
        self.assertIn("delete lg6151m.wifi_relay.saved_channel", ut_dis)
        self.assertIn("delete lg6151m.wifi_relay.saved_device", ut_dis)
        self.assertIn("state=disabled", wr_state.read_text(encoding="utf-8"))

        # 4. Shared non-MLO AP succeeds with mlo_shared=0, shared_ap=1.
        wr_env.write_text("EN=1\nDEV=radio1\nSSID=TestAP\nMLO=0\nSHARED=1\nCH=auto\n", encoding="utf-8", newline="\n")
        r_ok = self._run_sh(relay_bin, "apply", env_extra=env)
        self.assertEqual(r_ok.returncode, 0, r_ok.stderr)
        ok_state = wr_state.read_text(encoding="utf-8")
        self.assertIn("shared_ap=1", ok_state)
        self.assertIn("mlo_shared=0", ok_state)
        self.assertIn("state=connecting", ok_state)

    def test_wifi_relay_probe_and_scan_helpers(self) -> None:
        relay_bin = BASE_FILES / "usr" / "sbin" / "lg6151m-wifi-relay"
        stubs = self.tmp / "wr_help_stubs"
        stubs.mkdir()
        iw_out_file = self.tmp / "iw.out"
        iwinfo_out_file = self.tmp / "iwinfo.out"
        iw_stub = stubs / "iw"
        iw_stub.write_text(f'#!/bin/sh\ncat "{msys_path(iw_out_file)}"\n', encoding="utf-8", newline="\n")
        iw_stub.chmod(0o755)
        iwinfo_stub = stubs / "iwinfo"
        iwinfo_stub.write_text(f'#!/bin/sh\ncat "{msys_path(iwinfo_out_file)}"\n', encoding="utf-8", newline="\n")
        iwinfo_stub.chmod(0o755)
        runner = self.tmp / "wr_helper_run.sh"
        runner.write_text(
            f'#!/bin/sh\nLG_WIFI_RELAY_SOURCE_ONLY=1 . "{msys_path(relay_bin)}"\n"$@"\n',
            encoding="utf-8", newline="\n",
        )
        runner.chmod(0o755)
        env = {
            "LG_IW_BIN": msys_path(iw_stub),
            "LG_IWINFO_BIN": msys_path(iwinfo_stub),
        }

        mac_a = "06:16:26:36:46:56"
        mac_b = ":".join(("06", "16", "26", "36", "46", "57"))
        mac_c = ":".join(("06", "16", "26", "36", "46", "58"))

        # 1. MT7992 unassociated false-positive guard: iw says Not connected., iwinfo prints local MAC + Channel 0.
        iw_out_file.write_text("Not connected.\n", encoding="utf-8", newline="\n")
        iwinfo_out_file.write_text(
            f"phy0.1-sta0 ESSID: \"X\"\n         Access Point: {mac_a}\n         Channel: 0 (unknown GHz)\n         Signal: 0 dBm\n         Bit Rate: unknown\n",
            encoding="utf-8", newline="\n",
        )
        r1 = self._run_sh(runner, "probe_sta_assoc", "phy0.1-sta0", env_extra=env)
        self.assertNotEqual(r1.returncode, 0)

        # 2. iw Connected to parses BSSID and signal, and rejects cross-band association when radio is given.
        iw_out_file.write_text(
            f"Connected to {mac_b.lower()} (on phy0.1-sta0)\n\tSSID: TestAP\n\tfreq: 5785.0\n\tsignal: -48 dBm\n",
            encoding="utf-8", newline="\n",
        )
        r2 = self._run_sh(runner, "probe_sta_assoc", "phy0.1-sta0", "radio1", env_extra=env)
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertEqual(r2.stdout.strip(), f"{mac_b.lower()}|-48")
        # 5 GHz freq on 2.4 GHz radio0 must be rejected.
        self.assertNotEqual(self._run_sh(runner, "probe_sta_assoc", "phy0.1-sta0", "radio0", env_extra=env).returncode, 0)
        # 2.4 GHz freq on 5 GHz radio1 (single-wiphy cross-band roam) must be rejected.
        iw_out_file.write_text(
            f"Connected to {mac_b.lower()} (on phy0.1-sta0)\n\tSSID: TestAP\n\tfreq: 2412.0\n\tsignal: -50 dBm\n",
            encoding="utf-8", newline="\n",
        )
        self.assertNotEqual(self._run_sh(runner, "probe_sta_assoc", "phy0.1-sta0", "radio1", env_extra=env).returncode, 0)
        self.assertEqual(self._run_sh(runner, "probe_sta_assoc", "phy0.1-sta0", "radio0", env_extra=env).returncode, 0)

        # 3. Fallback when iw output is empty: Channel 0 fails, Channel 157 succeeds on radio1 and fails on radio0.
        iw_out_file.write_text("", encoding="utf-8", newline="\n")
        r3a = self._run_sh(runner, "probe_sta_assoc", "phy0.1-sta0", "radio1", env_extra=env)
        self.assertNotEqual(r3a.returncode, 0)
        iwinfo_out_file.write_text(
            f"phy0.1-sta0 ESSID: \"TestAP\"\n         Access Point: {mac_b.upper()}\n         Channel: 157 (5.785 GHz)\n         Signal: -51 dBm\n         Bit Rate: 360.0 MBit/s\n",
            encoding="utf-8", newline="\n",
        )
        r3b = self._run_sh(runner, "probe_sta_assoc", "phy0.1-sta0", "radio1", env_extra=env)
        self.assertEqual(r3b.returncode, 0, r3b.stderr)
        self.assertEqual(r3b.stdout.strip(), f"{mac_b.upper()}|-51")
        self.assertNotEqual(self._run_sh(runner, "probe_sta_assoc", "phy0.1-sta0", "radio0", env_extra=env).returncode, 0)

        # 4. Band- and BSSID-filtered scan on MLO AP netdev.
        iwinfo_out_file.write_text(
            f"Cell 01 - Address: {mac_a}\n"
            "\t  ESSID: \"TestAP\" \t  Mode: Master  Frequency: 2.412 GHz  Band: 2.4 GHz  Channel: 1\n"
            f"Cell 02 - Address: {mac_c}\n"
            "\t  ESSID: \"OtherAP\"\n"
            "\t  Mode: Master  Frequency: 5.785 GHz  Band: 5 GHz  Channel: 157\n",
            encoding="utf-8", newline="\n",
        )
        self.assertNotEqual(self._run_sh(runner, "scan_sees_ssid", "ap-mld0", "TestAP", "radio1", env_extra=env).returncode, 0)
        self.assertEqual(self._run_sh(runner, "scan_sees_ssid", "ap-mld0", "TestAP", "radio0", env_extra=env).returncode, 0)
        iwinfo_out_file.write_text(
            f"Cell 01 - Address: {mac_b.upper()}\n"
            "\t  ESSID: \"TestAP\" \t  Mode: Master  Frequency: 5.785 GHz  Band: 5 GHz  Channel: 157\n",
            encoding="utf-8", newline="\n",
        )
        self.assertEqual(self._run_sh(runner, "scan_sees_ssid", "ap-mld0", "TestAP", "radio1", env_extra=env).returncode, 0)
        self.assertNotEqual(self._run_sh(runner, "scan_sees_ssid", "ap-mld0", "TestAP", "radio1", mac_c, env_extra=env).returncode, 0)
        self.assertEqual(self._run_sh(runner, "scan_sees_ssid", "ap-mld0", "TestAP", "radio1", mac_b.lower(), env_extra=env).returncode, 0)

        # 5. reassoc_mlo_clients deauths MLD stations only when >=2 links are active.
        ubus_log = self.tmp / "wr_ubus.log"
        iw_mode_file = self.tmp / "wr_iw_mode"
        iw_reassoc_stub = stubs / "iw_reassoc"
        iw_reassoc_stub.write_text(
            f'''#!/bin/sh
mode=$(cat "{msys_path(iw_mode_file)}")
if [ "$3" = "info" ]; then
  if [ "$mode" = "2links" ]; then
    printf " - link ID 0\\n   channel 1 (2412 MHz)\\n - link ID 1\\n   channel 157 (5785 MHz)\\n"
  else
    printf " - link ID 0\\n   channel 1 (2412 MHz)\\n"
  fi
elif [ "$3" = "station" ]; then
  printf "Station {mac_a} (on ap-mld0)\\n\\tauthorized: yes\\n"
fi
''',
            encoding="utf-8", newline="\n",
        )
        iw_reassoc_stub.chmod(0o755)
        ubus_stub = stubs / "ubus_reassoc"
        ubus_stub.write_text(f'#!/bin/sh\necho "$*" >> "{msys_path(ubus_log)}"\n', encoding="utf-8", newline="\n")
        ubus_stub.chmod(0o755)
        jf_stub = stubs / "jf_reassoc"
        jf_stub.write_text('#!/bin/sh\necho ap-mld0\n', encoding="utf-8", newline="\n")
        jf_stub.chmod(0o755)
        logger_stub = stubs / "logger_reassoc"
        logger_stub.write_text('#!/bin/sh\nexit 0\n', encoding="utf-8", newline="\n")
        logger_stub.chmod(0o755)
        re_env = {
            "LG_IW_BIN": msys_path(iw_reassoc_stub),
            "LG_UBUS_BIN": msys_path(ubus_stub),
            "LG_JSONFILTER_BIN": msys_path(jf_stub),
            "LG_LOGGER_BIN": msys_path(logger_stub),
            "LG_MLO_REASSOC_WAIT_S": "0",
            "CFG_DEVICE": "radio1",
        }
        iw_mode_file.write_text("1link", encoding="utf-8", newline="\n")
        ubus_log.write_text("", encoding="utf-8", newline="\n")
        self.assertEqual(self._run_sh(runner, "reassoc_mlo_clients", "sta-associated", env_extra=re_env).returncode, 0)
        self.assertNotIn("del_client", ubus_log.read_text(encoding="utf-8"))

        iw_mode_file.write_text("2links", encoding="utf-8", newline="\n")
        ubus_log.write_text("", encoding="utf-8", newline="\n")
        self.assertEqual(self._run_sh(runner, "reassoc_mlo_clients", "sta-associated", env_extra=re_env).returncode, 0)
        self.assertIn(
            f'call hostapd.ap-mld0 del_client {{"addr":"{mac_a}","reason":3,"deauth":true,"ban_time":1000}}',
            ubus_log.read_text(encoding="utf-8"),
        )

    def test_health_accepts_balanced_and_wifiwan(self) -> None:
        stubs = self.tmp / "hl2_stubs"
        stubs.mkdir()
        hl_run = self.tmp / "hl2_run"
        hl_run.mkdir()
        hl_wdt = self.tmp / "hl2_wdt"
        hl_wdt.mkdir()
        hl_leds = self.tmp / "hl2_leds"
        hl_leds.mkdir()
        (hl_leds / "green:wan").mkdir()
        (hl_wdt / "state").write_text("active\n", encoding="utf-8", newline="\n")
        (hl_run / "lg6151m-hwmon.state").write_text("hw.temp_max=50000\nhw.zones=13\nhw.temp_ok=1\n", encoding="utf-8", newline="\n")
        ubus_stub = stubs / "ubus"
        ubus_stub.write_text("#!/bin/sh\necho OK\n", encoding="utf-8", newline="\n")
        ubus_stub.chmod(0o755)
        jf_stub = stubs / "jsonfilter"
        jf_stub.write_text(
            '#!/bin/sh\ncase "$2" in @.instances[*].running|@.up) echo true;; @.instances[*].pid) echo 1;; @.instances[*].command[0]) echo /x;; @.status) echo running;; esac\n',
            encoding="utf-8", newline="\n",
        )
        jf_stub.chmod(0o755)
        time_stub = stubs / "lg6151m-time"
        time_stub.write_text("#!/bin/sh\nprintf 'state=synced\\nntpd_running=1\\nenable_server=0\\n'\n", encoding="utf-8", newline="\n")
        time_stub.chmod(0o755)
        hl_env = {
            "LG_COMMON_SH": msys_path(ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files" / "lib" / "lg6151m" / "common.sh"),
            "LG_UBUS_BIN": msys_path(ubus_stub),
            "LG_JSONFILTER_BIN": msys_path(jf_stub),
            "LG_RUN_DIR": msys_path(hl_run),
            "LG_WATCHDOG_ROOT": msys_path(hl_wdt),
            "LG_LEDS_ROOT": msys_path(hl_leds),
            "LG_TIME_BIN": msys_path(time_stub),
        }
        for uplink in ("balanced", "wifiwan"):
            (hl_run / "wanprobe.state").write_text(f"primary_state=healthy\nactive_uplink={uplink}\n", encoding="utf-8", newline="\n")
            doc = json.loads(self._run_sh(HEALTH_BIN, "json", env_extra=hl_env).stdout)
            self.assertEqual(doc["checks"]["net.wanprobe"]["value"], "ok", uplink)

    def test_batch1_perf_defaults_sysctl_and_event_driven_usb(self) -> None:
        sysctl_entries: dict[str, str] = {}
        for line in (BASE_FILES / "etc" / "sysctl.d" / "99-lg6151m-perf.conf").read_text(encoding="utf-8").splitlines():
            stripped = line.strip()
            if not stripped or stripped.startswith("#") or "=" not in stripped:
                continue
            k, v = stripped.split("=", 1)
            sysctl_entries[k.strip()] = v.strip()
        self.assertEqual(sysctl_entries.get("net.ipv4.tcp_slow_start_after_idle"), "0")

        usb_init = BASE_FILES / "etc" / "init.d" / "lg6151m_usb"
        usb_log = self.tmp / "usb_init.log"
        usb_setup_stub = self.tmp / "usb_setup_stub"
        usb_setup_stub.write_text(
            f'#!/bin/sh\nprintf "setup\\n" >> "{msys_path(usb_log)}"\n',
            encoding="utf-8", newline="\n",
        )
        usb_setup_stub.chmod(0o755)
        usb_apply_stub = self.tmp / "usb_apply_stub"
        usb_apply_stub.write_text(
            f'#!/bin/sh\nprintf "apply\\n" >> "{msys_path(usb_log)}"\n',
            encoding="utf-8", newline="\n",
        )
        usb_apply_stub.chmod(0o755)

        init_harness = (
            f'procd_open_instance() {{ printf "spawn:%s\\n" "$*" >> "{msys_path(usb_log)}"; }}\n'
            f'procd_add_interface_trigger() {{ printf "trigger:%s\\n" "$*" >> "{msys_path(usb_log)}"; }}\n'
            f'. "{msys_path(usb_init)}"\n'
            f'start_service\n'
            f'reload_service\n'
            f'service_triggers\n'
        )
        r_init = subprocess.run(
            [SH, "-c", init_harness],
            env={
                **os.environ,
                "LG_USB_SETUP_BIN": msys_path(usb_setup_stub),
                "LG_USB_APPLY_BIN": msys_path(usb_apply_stub),
            },
            capture_output=True, text=True, timeout=15,
        )
        self.assertEqual(r_init.returncode, 0, r_init.stderr)
        events = usb_log.read_text(encoding="utf-8").splitlines()
        self.assertEqual(events[:3], ["setup", "apply", "apply"])
        self.assertFalse(any(e.startswith("spawn:") for e in events), f"unexpected polling daemon: {events}")
        self.assertIn("trigger:interface.* lan /usr/sbin/lg6151m-usb-apply", events)

        usb_hotplug = BASE_FILES / "etc" / "hotplug.d" / "net" / "20-lg6151m-usb"
        hp_text = usb_hotplug.read_text(encoding="utf-8")
        self.assertFalse(hp_text.startswith("#!"), "hotplug.d script must be sourced without a shebang")

        hp_log = self.tmp / "usb_hp.log"
        hp_apply_stub = self.tmp / "usb_hp_apply_stub"
        hp_apply_stub.write_text(
            f'#!/bin/sh\nprintf "applied\\n" >> "{msys_path(hp_log)}"\n',
            encoding="utf-8", newline="\n",
        )
        hp_apply_stub.chmod(0o755)

        for action, iface, expect in (
            ("add", "eth0", 0),
            ("remove", "usb0", 0),
            ("add", "usb0", 1),
        ):
            hp_log.unlink(missing_ok=True)
            res = subprocess.run(
                [SH, "-c", f'. "{msys_path(usb_hotplug)}"; printf "continued\\n"'],
                env={
                    **os.environ,
                    "ACTION": action,
                    "INTERFACE": iface,
                    "LG_USB_APPLY_BIN": msys_path(hp_apply_stub),
                },
                capture_output=True, text=True, timeout=15,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stdout.strip(), "continued", f"{action}:{iface} exited caller shell")
            hits = len(hp_log.read_text(encoding="utf-8").splitlines()) if hp_log.exists() else 0
            self.assertEqual(hits, expect, f"{action}:{iface}")

        defaults_script = BASE_FILES / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        stubs = self.tmp / "cache_stubs"
        stubs.mkdir()
        uci_log = self.tmp / "cache_uci.log"
        uci_stub = stubs / "uci"
        uci_stub.write_text(
            f'#!/bin/sh\n'
            f'if [ "$1" = "-q" ] && [ "$2" = "set" ]; then printf "%s\\n" "$3" >> "{msys_path(uci_log)}"; exit 0; fi\n'
            f'if [ "$1" = "-q" ] && [ "$2" = "get" ] && [ "$3" = "dhcp.@dnsmasq[0].cachesize" ]; then\n'
            f'  printf "%s" "${{TEST_CACHESIZE:-}}"; exit 0\n'
            f'fi\n'
            f'exit 0\n',
            encoding="utf-8", newline="\n",
        )
        uci_stub.chmod(0o755)

        for cur, should_set in (("", True), ("150", True), ("1000", True), ("2048", False), ("0", False)):
            uci_log.unlink(missing_ok=True)
            res = self._run_sh(
                defaults_script,
                env_extra={
                    "PATH": f"{msys_path(stubs)}:{os.environ.get('PATH', '')}",
                    "LG_POST_RESTORE": "1",
                    "TEST_CACHESIZE": cur,
                },
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            applied = uci_log.read_text(encoding="utf-8") if uci_log.exists() else ""
            if should_set:
                self.assertIn("dhcp.@dnsmasq[0].cachesize=8192", applied, f"cur={cur!r}")
            else:
                self.assertNotIn("dhcp.@dnsmasq[0].cachesize", applied, f"cur={cur!r}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
