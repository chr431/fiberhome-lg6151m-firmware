"""Compile, V6-sink link, DNS-policy, and runtime tests for lg6151m-hw and lg6151m-modem."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.needs('cc', 'sh')


import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HW_FEED = ROOT / "openwrt" / "feed" / "lg6151m-hw" / "files"
MODEM_FEED = ROOT / "openwrt" / "feed" / "lg6151m-modem" / "files"
LED_BIN = HW_FEED / "lg6151m-led"
MODEM_UP = MODEM_FEED / "lg6151m-modem-up"
PROTO_5G = MODEM_FEED / "lg6151m_5g.sh"
SH = shutil.which("sh")


def msys_path(path: Path | str) -> str:
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return f"/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


class V6HwModemTests(unittest.TestCase):
    def test_modem_stack_compiles_and_links_with_v6_sink(self) -> None:
        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
        if cc is None:
            self.skipTest("requires host C compiler (cc/gcc)")
        with tempfile.TemporaryDirectory(prefix="v6-modem-cc-") as td:
            out = Path(td)
            inc = [
                f"-I{ROOT / 'src' / 'common'}",
                f"-I{ROOT / 'src' / 'libmipc'}",
                f"-I{ROOT / 'src' / 'lg6151m-modemd'}",
                f"-I{ROOT / 'src' / 'lg6151m-mdboot'}",
                f"-I{ROOT / 'src' / 'lg6151m-rpcd'}",
                f"-I{ROOT / 'src' / 'lg6151m-mdfs'}",
                f"-I{ROOT / 'src' / 'lg6151m-keyd'}",
                f"-I{ROOT / 'src' / 'lg6151m-led'}",
            ]
            targets = {
                "lg6151m-keyd": [
                    str(ROOT / "src" / "common" / "lg_sink_v6.c"),
                    str(ROOT / "src" / "common" / "lg_util.c"),
                    str(ROOT / "src" / "lg6151m-keyd" / "key_core.c"),
                    str(ROOT / "src" / "lg6151m-keyd" / "lg6151m-keyd.c"),
                ],
                "lg6151m-modemd": [
                    str(ROOT / "src" / "common" / "lg_sink_v6.c"),
                    str(ROOT / "src" / "common" / "lg_util.c"),
                    str(ROOT / "src" / "common" / "lg_json.c"),
                    str(ROOT / "src" / "libmipc" / "mipc_ccci.c"),
                    str(ROOT / "src" / "libmipc" / "mipc_chan.c"),
                    str(ROOT / "src" / "libmipc" / "mipc_datacall.c"),
                    str(ROOT / "src" / "libmipc" / "mipc_frame.c"),
                    str(ROOT / "src" / "libmipc" / "mipc_port.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "lg6151m-modemd.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "modemd_doc_cli.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "modemd_sms.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "modemd_query.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "modem_fsm.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "modemdoc.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "netagent.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "netagent_run.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "mdsvc.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "sms.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "sms_pdu.c"),
                ],
                "lg6151m-modem-nvram": [
                    str(ROOT / "src" / "lg6151m-modemd" / "nvram_ready.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "nvram_ready_main.c"),
                ],
                "lg6151m-mdboot": [
                    str(ROOT / "src" / "lg6151m-mdboot" / "mdboot.c"),
                    str(ROOT / "src" / "lg6151m-mdboot" / "ccb.c"),
                    str(ROOT / "src" / "lg6151m-mdboot" / "monitor.c"),
                    str(ROOT / "src" / "lg6151m-mdboot" / "lg6151m-mdboot.c"),
                ],
                "lg6151m-rpcd": [
                    str(ROOT / "src" / "common" / "lg_ccci.c"),
                    str(ROOT / "src" / "common" / "port_write.c"),
                    str(ROOT / "src" / "lg6151m-rpcd" / "rpc_msg.c"),
                    str(ROOT / "src" / "lg6151m-rpcd" / "drdi.c"),
                    str(ROOT / "src" / "lg6151m-rpcd" / "lg6151m-rpcd.c"),
                ],
                "lg6151m-mdfs": [
                    str(ROOT / "src" / "common" / "lg_ccci.c"),
                    str(ROOT / "src" / "lg6151m-mdfs" / "fs_msg.c"),
                    str(ROOT / "src" / "lg6151m-mdfs" / "fs_serve.c"),
                    str(ROOT / "src" / "lg6151m-mdfs" / "fs_serve_dir.c"),
                    str(ROOT / "src" / "lg6151m-mdfs" / "fs_serve_find.c"),
                    str(ROOT / "src" / "lg6151m-mdfs" / "fs_binregion.c"),
                    str(ROOT / "src" / "common" / "port_write.c"),
                    str(ROOT / "src" / "lg6151m-mdfs" / "lg6151m-mdfs.c"),
                ],
            }
            import concurrent.futures

            def _compile_one(item: tuple[str, list[str]]) -> tuple[str, subprocess.CompletedProcess[str]]:
                name, srcs = item
                bin_path = out / name
                res = subprocess.run(
                    [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-DLG_SINK_V6", *inc, *srcs, "-o", str(bin_path)],
                    capture_output=True, text=True, timeout=45,
                )
                return name, res

            with concurrent.futures.ThreadPoolExecutor(max_workers=5) as pool:
                for name, res in pool.map(_compile_one, targets.items()):
                    self.assertEqual(res.returncode, 0, f"{name} V6 compile/link failed:\n{res.stderr}")
            fail_res = subprocess.run(
                [str(out / "lg6151m-modemd")],
                capture_output=True, text=True, timeout=10,
                env={k: v for k, v in os.environ.items() if k != "LG_RUN_DIR"},
            )
            self.assertEqual(fail_res.returncode, 2)
            self.assertIn("missing run directory", fail_res.stderr)

    @unittest.skipIf(SH is None, "no POSIX sh available")
    def test_5g_proto_adds_only_modem_dns_and_none_when_absent(self) -> None:
        with tempfile.TemporaryDirectory(prefix="v6-5g-proto-") as td:
            tmp = Path(td)
            stubs = tmp / "stubs"
            stubs.mkdir()
            ip_stub = stubs / "ip"
            ip_stub.write_text('#!/bin/sh\necho "2: wwan0    inet 10.20.30.2/29 scope global wwan0"\n', encoding="utf-8", newline="\n")
            ip_stub.chmod(0o755)
            up_stub = stubs / "modem-up"
            up_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
            up_stub.chmod(0o755)

            for label, log_line, want_dns in (
                ("with_modem_dns", "12:00:00 bearer ccmni0 10.20.30.2/29 gw=10.20.30.1 mtu=1500 dns=10.99.88.77\n", ["dns:10.99.88.77"]),
                ("without_modem_dns", "12:00:00 bearer ccmni0 10.20.30.2/29 gw=10.20.30.1 mtu=1500 dns=\n", []),
                ("slash30_bcast_gw", "12:00:00 bearer ccmni2 10.64.195.30/30 gw=10.64.195.31 mtu=1500 dns=43.239.172.1\n", ["dns:43.239.172.1"]),
            ):
                with self.subTest(label):
                    ev = tmp / f"ev-{label}.log"
                    mlog = tmp / f"modem-{label}.log"
                    mlog.write_text(log_line, encoding="utf-8", newline="\n")
                    ip_cidr = "10.64.195.30/30" if label == "slash30_bcast_gw" else "10.20.30.2/29"
                    ip_stub.write_text(
                        f'#!/bin/sh\necho "2: wwan0    inet {ip_cidr} scope global wwan0"\n',
                        encoding="utf-8", newline="\n",
                    )
                    script = (
                        f"INCLUDE_ONLY=1\n. '{msys_path(PROTO_5G)}'\n"
                        f"json_get_vars() {{ apn='auto'; metric='20'; }}\n"
                        f"proto_notify_error() {{ printf 'err:%s:%s\\n' \"$1\" \"$2\" >> '{msys_path(ev)}'; }}\n"
                        f"proto_init_update() {{ printf 'init:%s:%s\\n' \"$1\" \"$2\" >> '{msys_path(ev)}'; }}\n"
                        f"proto_add_ipv4_address() {{ printf 'ip:%s/%s\\n' \"$1\" \"$2\" >> '{msys_path(ev)}'; }}\n"
                        f"proto_add_ipv4_route() {{ printf 'route:%s/%s gw=%s src=%s metric=%s\\n' \"$1\" \"$2\" \"$3\" \"$4\" \"$5\" >> '{msys_path(ev)}'; }}\n"
                        f"proto_add_dns_server() {{ printf 'dns:%s\\n' \"$1\" >> '{msys_path(ev)}'; }}\n"
                        f"proto_send_update() {{ printf 'send:%s\\n' \"$1\" >> '{msys_path(ev)}'; }}\n"
                        f"proto_lg6151m_5g_setup wwan\n"
                    )
                    env = os.environ.copy()
                    env.update({
                        "PATH": f"{msys_path(stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
                        "LG_MODEM_UP": msys_path(up_stub),
                        "LG_MODEM_LOG": msys_path(mlog),
                        "LG_MODEM_INIT_LOG": msys_path(tmp / "init.log"),
                        "LG_RUN_DIR": msys_path(tmp / "run"),
                        "LG_DIAL_RETRIES": "1",
                        "LG_DIAL_RETRY_SLEEP": "0",
                    })
                    res = subprocess.run([SH, "-c", script], env=env, capture_output=True, text=True, timeout=15)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    lines = ev.read_text(encoding="utf-8").splitlines()
                    dns_lines = [ln for ln in lines if ln.startswith("dns:")]
                    self.assertEqual(dns_lines, want_dns)
                    self.assertIn(f"ip:{ip_cidr}", lines)
                    want_src = ip_cidr.split("/")[0]
                    self.assertIn(f"route:0.0.0.0/0 gw= src={want_src} metric=20", lines)

    @unittest.skipIf(SH is None, "no POSIX sh available")
    def test_modem_up_passes_state_dir_and_led_maps_csq(self) -> None:
        with tempfile.TemporaryDirectory(prefix="v6-hw-mod-rt-") as td:
            tmp = Path(td)
            stubs = tmp / "stubs"
            stubs.mkdir()
            calls = tmp / "calls.log"
            modemd_stub = stubs / "modemd"
            modemd_stub.write_text(
                "#!/bin/sh\n"
                'printf "modemd %s\\n" "$*" >> "$LG_TEST_CALLS"\n'
                'printf "dial.ifname=wwan0\\ndial.v4_addr=10.1.0.2\\ndial.v4_prefix=29\\ndial.v4_gw=10.1.0.1\\ndial.mtu=1500\\ndial.v4_dns1=\\n"\n',
                encoding="utf-8", newline="\n",
            )
            modemd_stub.chmod(0o755)
            ip_stub = stubs / "ip"
            ip_stub.write_text('#!/bin/sh\nexit 0\n', encoding="utf-8", newline="\n")
            ip_stub.chmod(0o755)

            sys_net = tmp / "sys_net"
            (sys_net / "wwan0").mkdir(parents=True)
            (sys_net / "wwan0" / "flags").write_text("0x1\n", encoding="utf-8")
            run_dir = tmp / "run"
            log_dir = tmp / "logs"
            mlog = log_dir / "modem-up.log"
            conf = tmp / "modem.conf"
            conf.write_text("apn=test.apn\nip_type=1\n", encoding="utf-8", newline="\n")

            env = os.environ.copy()
            env.update({
                "PATH": f"{msys_path(stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
                "LG_RUN_DIR": msys_path(run_dir),
                "LG_LOG_DIR": msys_path(log_dir),
                "LG_MODEM_LOG": msys_path(mlog),
                "LG_MODEM_CONF": msys_path(conf),
                "LG_MODEMD": msys_path(modemd_stub),
                "LG_SYS_NET": msys_path(sys_net),
                "LG_SKIP_NVRAM_MOUNTS": "1",
                "LG_SKIP_CCCI_BOOT": "1",
                "LG_MODEM_SETTLE": "0",
                "LG_TEST_CALLS": msys_path(calls),
            })
            r_up = subprocess.run([SH, msys_path(MODEM_UP)], env=env, capture_output=True, text=True, timeout=15)
            self.assertEqual(r_up.returncode, 0, r_up.stderr)
            self.assertIn(f"--state-dir {msys_path(run_dir)}", calls.read_text(encoding="utf-8"))
            self.assertTrue((run_dir / "wan.map").is_file())
            self.assertTrue((run_dir / "modem.keep").is_file())

            # LED controller mapping: down -> red; CSQ 20 -> green; CSQ 10 -> amber;
            # green:wan tracks L3 wanprobe.state (healthy -> 1, down/demoted -> 0).
            leds = tmp / "leds"
            for name in ("green:5g", "amber:5g", "red:5g", "green:wan"):
                (leds / name).mkdir(parents=True)
                (leds / name / "brightness").write_text("0\n", encoding="utf-8")
            (leds / "green:wan" / "trigger").write_text("none [netdev] timer\n", encoding="utf-8")
            wp_state = tmp / "wanprobe.state"
            wp_state.write_text("enabled=1\nprimary_state=down\nprimary_up=0\n", encoding="utf-8")
            led_env = os.environ.copy()
            led_env.update({
                "LG_LED_SYSFS": msys_path(leds),
                "LG_SYS_NET": msys_path(sys_net),
                "LG_MODEM_LOG": msys_path(mlog),
                "LG_WANPROBE_STATE": msys_path(wp_state),
                "LG_LED_ONCE": "1",
            })
            mlog.write_text("12:00:00 csq=+CSQ: 20,99\n", encoding="utf-8", newline="\n")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "green:5g" / "brightness").read_text(encoding="utf-8").strip(), "1")
            self.assertEqual((leds / "red:5g" / "brightness").read_text(encoding="utf-8").strip(), "0")
            self.assertEqual((leds / "green:wan" / "trigger").read_text(encoding="utf-8").strip(), "none")
            self.assertEqual((leds / "green:wan" / "brightness").read_text(encoding="utf-8").strip(), "0")

            (leds / "green:wan" / "trigger").write_text("[none] netdev timer\n", encoding="utf-8")
            wp_state.write_text("enabled=1\nprimary_state=healthy\nprimary_up=1\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "green:wan" / "brightness").read_text(encoding="utf-8").strip(), "1")

            wp_state.write_text("enabled=1\nprimary_state=demoted\nprimary_up=1\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "green:wan" / "brightness").read_text(encoding="utf-8").strip(), "0")

            wp_state.write_text("enabled=0\nprimary_state=down\nprimary_up=1\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "green:wan" / "brightness").read_text(encoding="utf-8").strip(), "1")

            mlog.write_text("12:00:00 csq=+CSQ: 10,99\n", encoding="utf-8", newline="\n")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "amber:5g" / "brightness").read_text(encoding="utf-8").strip(), "1")

            (sys_net / "wwan0" / "flags").write_text("0x0\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "red:5g" / "brightness").read_text(encoding="utf-8").strip(), "1")

            # key.panel overrides: hold:2 (blink 1 -> red, blink 0 -> off), armed, ack, refused, idle restore
            for ch in ("green:4g", "amber:4g", "red:4g", "green:wifi"):
                (leds / ch).mkdir(parents=True, exist_ok=True)
                (leds / ch / "brightness").write_text("0\n", encoding="utf-8")
            (leds / "green:wifi" / "trigger").write_text("none [netdev] timer\n", encoding="utf-8")
            (leds / "green:wifi" / "device_name").write_text("", encoding="utf-8")
            keyd_state = tmp / "keyd.state"
            led_env["LG_KEYD_STATE"] = msys_path(keyd_state)

            keyd_state.write_text("key.panel=hold:2\n", encoding="utf-8")
            led_env["LG_LED_BLINK"] = "1"
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "red:4g" / "brightness").read_text(encoding="utf-8").strip(), "1")
            self.assertEqual((leds / "red:5g" / "brightness").read_text(encoding="utf-8").strip(), "1")

            led_env["LG_LED_BLINK"] = "0"
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "red:4g" / "brightness").read_text(encoding="utf-8").strip(), "0")
            self.assertEqual((leds / "red:5g" / "brightness").read_text(encoding="utf-8").strip(), "0")

            keyd_state.write_text("key.panel=ack\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "green:wifi" / "brightness").read_text(encoding="utf-8").strip(), "1")

            keyd_state.write_text("key.panel=refused\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "amber:4g" / "brightness").read_text(encoding="utf-8").strip(), "1")
            self.assertEqual((leds / "amber:5g" / "brightness").read_text(encoding="utf-8").strip(), "1")

            keyd_state.write_text("key.panel=idle\n", encoding="utf-8")
            del led_env["LG_LED_BLINK"]
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "red:5g" / "brightness").read_text(encoding="utf-8").strip(), "1")

            # hold:0 turns red on immediately without waiting 2-4 s when no timer trigger exists
            keyd_state.write_text("key.panel=hold:0\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            self.assertEqual((leds / "red:4g" / "brightness").read_text(encoding="utf-8").strip(), "1")
            self.assertEqual((leds / "red:5g" / "brightness").read_text(encoding="utf-8").strip(), "1")

            # When kernel timer trigger is available, hold:0 arms 250/250ms timer blink and armed resets trigger to none
            for rch in ("red:4g", "red:5g"):
                (leds / rch / "trigger").write_text("[none] timer\n", encoding="utf-8")
                (leds / rch / "delay_on").write_text("500\n", encoding="utf-8")
                (leds / rch / "delay_off").write_text("500\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            for rch in ("red:4g", "red:5g"):
                self.assertEqual((leds / rch / "trigger").read_text(encoding="utf-8").strip(), "timer")
                self.assertEqual((leds / rch / "delay_on").read_text(encoding="utf-8").strip(), "250")
                self.assertEqual((leds / rch / "delay_off").read_text(encoding="utf-8").strip(), "250")
                (leds / rch / "trigger").write_text("none [timer]\n", encoding="utf-8")

            keyd_state.write_text("key.panel=armed\n", encoding="utf-8")
            self.assertEqual(subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10).returncode, 0)
            for rch in ("red:4g", "red:5g"):
                self.assertEqual((leds / rch / "trigger").read_text(encoding="utf-8").strip(), "none")
                self.assertEqual((leds / rch / "brightness").read_text(encoding="utf-8").strip(), "1")

    @unittest.skipIf(SH is None, "no POSIX sh available")
    def test_modem_up_reuses_active_bearer_and_has_no_mountpoint_call(self) -> None:
        self.assertNotIn("mountpoint", MODEM_UP.read_text(encoding="utf-8"))
        with tempfile.TemporaryDirectory(prefix="v6-bearer-reuse-") as td:
            tmp = Path(td)
            stubs = tmp / "stubs"
            stubs.mkdir()
            modemd_stub = stubs / "modemd"
            modemd_stub.write_text(
                "#!/bin/sh\n"
                'case "$*" in\n'
                '  *"--dial"*) exit 3 ;;\n'
                '  *"AT+CGDCONT?"*) printf \'at.rsp=+CGDCONT: 1,"IPV4V6","ims","","",0,0\\n+CGDCONT: 2,"IP","","",0,0\\n\'; exit 0 ;;\n'
                '  *"AT+CGPADDR=2"*) printf \'at.rsp=+CGPADDR: 2,"10.1.0.2",""\\n\'; exit 0 ;;\n'
                '  *"AT+CGPADDR"*) printf \'at.rsp=+CME ERROR: 100\\n\'; exit 0 ;;\n'
                "esac\nexit 0\n",
                encoding="utf-8", newline="\n",
            )
            modemd_stub.chmod(0o755)
            ip_stub = stubs / "ip"
            ip_stub.write_text('#!/bin/sh\nexit 0\n', encoding="utf-8", newline="\n")
            ip_stub.chmod(0o755)

            sys_net = tmp / "sys_net"
            (sys_net / "wwan0").mkdir(parents=True)
            run_dir = tmp / "run"
            run_dir.mkdir()
            (run_dir / "bearer.state").write_text(
                "IF=wwan0\nORIG=ccmni2\nADDR=10.1.0.2\nPREFIX=29\nGW=10.1.0.1\nDNS1=10.99.88.77\nDNS2=\nMTU=1500\n",
                encoding="utf-8", newline="\n",
            )
            log_dir = tmp / "logs"
            mlog = log_dir / "modem-up.log"
            conf = tmp / "modem.conf"
            conf.write_text("apn=auto\nip_type=1\n", encoding="utf-8", newline="\n")

            env = os.environ.copy()
            env.update({
                "PATH": f"{msys_path(stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
                "LG_RUN_DIR": msys_path(run_dir),
                "LG_LOG_DIR": msys_path(log_dir),
                "LG_MODEM_LOG": msys_path(mlog),
                "LG_MODEM_CONF": msys_path(conf),
                "LG_MODEMD": msys_path(modemd_stub),
                "LG_SYS_NET": msys_path(sys_net),
                "LG_SKIP_NVRAM_MOUNTS": "1",
                "LG_SKIP_CCCI_BOOT": "1",
                "LG_MODEM_SETTLE": "0",
                "LG_NETIFD_MANAGED": "1",
            })
            res = subprocess.run([SH, msys_path(MODEM_UP)], env=env, capture_output=True, text=True, timeout=15)
            self.assertEqual(res.returncode, 0, res.stderr + mlog.read_text(encoding="utf-8"))
            self.assertIn("reusing active bearer wwan0 10.1.0.2/29", mlog.read_text(encoding="utf-8"))

    @unittest.skipIf(SH is None, "no POSIX sh available")
    def test_modem_init_command_has_valid_shell_syntax(self) -> None:
        init_file = ROOT / "openwrt/feed/lg6151m-modem/files/lg6151m_modem.init"
        with tempfile.TemporaryDirectory(prefix="v6-modem-init-") as td:
            tmp = Path(td)
            count_file = tmp / "cmd_count.txt"
            harness = tmp / "run_init.sh"
            body = "\n".join(init_file.read_text(encoding="utf-8").splitlines()[1:])
            harness.write_text(
                "#!/bin/sh\n"
                "set -eu\n"
                "mkdir() { :; }\n"
                "n=0\n"
                "procd_open_instance() { cur_inst=$1; }\n"
                "procd_close_instance() { :; }\n"
                "procd_set_param() {\n"
                '  param=$1; shift\n'
                '  if [ "$param" = "command" ]; then\n'
                "    n=$((n + 1))\n"
                f'    printf "%s\\n" "$n" > "{msys_path(count_file)}"\n'
                f'    printf "%s\\0" "$@" > "{msys_path(tmp)}/cmd_${{cur_inst}}.bin"\n'
                "  fi\n"
                "}\n"
                + body
                + "\nstart_service\n",
                encoding="utf-8",
                newline="\n",
            )
            res = subprocess.run([SH, msys_path(harness)], capture_output=True, text=True, timeout=10)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(count_file.read_text(encoding="utf-8").strip(), "2")
            watch_argv = [p.decode("utf-8") for p in (tmp / "cmd_modem_watch.bin").read_bytes().split(b"\x00")[:-1]]
            self.assertEqual(watch_argv[:2], ["/bin/sh", "-c"])
            chk = subprocess.run([SH, "-n", "-c", watch_argv[2]], capture_output=True, text=True, timeout=10)
            self.assertEqual(chk.returncode, 0, chk.stderr)
            keep_argv = [p.decode("utf-8") for p in (tmp / "cmd_modemd_keep.bin").read_bytes().split(b"\x00")[:-1]]
            self.assertEqual(keep_argv[0], "/usr/sbin/lg6151m-modemd")
            self.assertIn("--keep", keep_argv)
            self.assertIn("/usr/sbin/lg6151m-modem-redial", keep_argv)

    @unittest.skipIf(SH is None, "no POSIX sh available")
    def test_led_uses_live_modem_state_over_stale_wwan0_flags(self) -> None:
        with tempfile.TemporaryDirectory(prefix="v6-led-state-") as td:
            tmp = Path(td)
            sys_net = tmp / "sys_net"
            (sys_net / "wwan0").mkdir(parents=True)
            (sys_net / "wwan0" / "flags").write_text("0x1\n", encoding="utf-8")
            leds = tmp / "leds"
            for name in ("green:5g", "amber:5g", "red:5g", "green:wan"):
                (leds / name).mkdir(parents=True)
                (leds / name / "brightness").write_text("0\n", encoding="utf-8")
            (leds / "green:wan" / "trigger").write_text("[none] netdev\n", encoding="utf-8")
            mlog = tmp / "modem-up.log"
            mlog.write_text("12:00:00 csq=+CSQ: 25,99\n", encoding="utf-8")
            mstate = tmp / "lg6151m-modemd.state"
            wp_state = tmp / "wanprobe.state"
            wp_state.write_text("enabled=1\nprimary_state=down\nprimary_up=0\n", encoding="utf-8")
            led_env = os.environ.copy()
            led_env.update({
                "LG_LED_SYSFS": msys_path(leds),
                "LG_SYS_NET": msys_path(sys_net),
                "LG_MODEM_LOG": msys_path(mlog),
                "LG_MODEM_STATE": msys_path(mstate),
                "LG_WANPROBE_STATE": msys_path(wp_state),
                "LG_LED_ONCE": "1",
            })

            for label, content, want in (
                ("sim_absent", "modem.sim=absent\nmodem.reg=none\nmodem.registered=0\nmodem.data_if_up=1\nmodem.rssi=25\n", ("0", "0", "1")),
                ("sim_locked", "modem.sim=locked\nmodem.reg=none\nmodem.registered=0\nmodem.data_if_up=1\nmodem.rssi=25\n", ("0", "0", "1")),
                ("stale_bearer", "modem.sim=ready\nmodem.reg=home\nmodem.registered=1\nmodem.data_if_up=0\nmodem.rssi=25\n", ("0", "0", "1")),
                ("unregistered", "modem.sim=ready\nmodem.reg=searching\nmodem.registered=0\nmodem.data_if_up=1\nmodem.rssi=25\n", ("0", "0", "1")),
                ("healthy_green", "modem.sim=ready\nmodem.reg=home\nmodem.registered=1\nmodem.data_if_up=1\nmodem.rssi=22\n", ("1", "0", "0")),
                ("healthy_amber", "modem.sim=ready\nmodem.reg=home\nmodem.registered=1\nmodem.data_if_up=1\nmodem.rssi=10\n", ("0", "1", "0")),
                ("healthy_red_weak", "modem.sim=ready\nmodem.reg=home\nmodem.registered=1\nmodem.data_if_up=1\nmodem.rssi=5\n", ("0", "0", "1")),
            ):
                with self.subTest(label):
                    mstate.write_text(content, encoding="utf-8", newline="\n")
                    res = subprocess.run([SH, msys_path(LED_BIN)], env=led_env, capture_output=True, text=True, timeout=10)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    got = (
                        (leds / "green:5g" / "brightness").read_text(encoding="utf-8").strip(),
                        (leds / "amber:5g" / "brightness").read_text(encoding="utf-8").strip(),
                        (leds / "red:5g" / "brightness").read_text(encoding="utf-8").strip(),
                    )
                    self.assertEqual(got, want)

    @unittest.skipIf(SH is None, "no POSIX sh available")
    def test_modem_redial_clears_stale_state_and_cycles_wwan(self) -> None:
        redial_script = MODEM_FEED / "lg6151m-modem-redial"
        with tempfile.TemporaryDirectory(prefix="v6-modem-redial-") as td:
            tmp = Path(td)
            stubs = tmp / "stubs"
            stubs.mkdir()
            calls = tmp / "calls.log"
            for cmd in ("ubus", "ifdown", "ifup"):
                p = stubs / cmd
                p.write_text(f'#!/bin/sh\nprintf "{cmd} %s\\n" "$*" >> "{msys_path(calls)}"\n', encoding="utf-8", newline="\n")
                p.chmod(0o755)
            run_dir = tmp / "run"
            run_dir.mkdir()
            (run_dir / "modem.keep").write_text("", encoding="utf-8")
            (run_dir / "bearer.state").write_text("ADDR=10.1.1.2\n", encoding="utf-8")
            env = os.environ.copy()
            env.update({
                "PATH": f"{msys_path(stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
                "LG_RUN_DIR": msys_path(run_dir),
            })
            res = subprocess.run([SH, msys_path(redial_script)], env=env, capture_output=True, text=True, timeout=10)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertFalse((run_dir / "modem.keep").exists())
            self.assertFalse((run_dir / "bearer.state").exists())
            self.assertEqual(
                calls.read_text(encoding="utf-8").splitlines(),
                ["ubus call network.interface.wwan down", "ubus call network.interface.wwan up"],
            )

    def test_sms_pdu_gsm7_uppercase_and_ext_roundtrip(self) -> None:
        cc = shutil.which("gcc") or shutil.which("cc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="v6-sms-pdu-") as td:
            out = Path(td)
            harness = out / "test_sms_pdu.c"
            harness.write_text(
                '#include <assert.h>\n'
                '#include <stdio.h>\n'
                '#include <string.h>\n'
                '#include "sms_pdu.h"\n'
                'int main(void) {\n'
                '    const char *msg = "AZ Hello [Test] | ~";\n'
                '    struct sms_pdu_part parts[2];\n'
                '    enum sms_pdu_enc enc = SMS_PDU_ENC_UCS2;\n'
                '    char err[128] = "";\n'
                '    int n = sms_pdu_build_submit("+8613800138000", msg, parts, 2, &enc, err, sizeof err);\n'
                '    assert(n == 1 && enc == SMS_PDU_ENC_GSM7);\n'
                '    uint8_t deliver[200];\n'
                '    size_t p = 0;\n'
                '    deliver[p++] = 0x00;\n'
                '    deliver[p++] = 0x04;\n'
                '    deliver[p++] = 0x04;\n'
                '    deliver[p++] = 0x81;\n'
                '    deliver[p++] = 0x21;\n'
                '    deliver[p++] = 0x43;\n'
                '    deliver[p++] = 0x00;\n'
                '    deliver[p++] = 0x00;\n'
                '    memset(deliver + p, 0, 7); p += 7;\n'
                '    /* Copy UDL + UD directly from submit PDU (after SMSC=0, FO=0x01, MR=0, DA, PID, DCS). */\n'
                '    size_t da_len = parts[0].pdu[3];\n'
                '    size_t da_oct = (da_len + 1u) / 2u;\n'
                '    size_t ud_off = 1u + 1u + 1u + 2u + da_oct + 2u;\n'
                '    assert(ud_off < parts[0].len);\n'
                '    size_t rem = parts[0].len - ud_off;\n'
                '    memcpy(deliver + p, parts[0].pdu + ud_off, rem);\n'
                '    p += rem;\n'
                '    struct sms_raw_part raw;\n'
                '    assert(sms_pdu_parse_deliver(deliver, p, 1, 0, &raw) == 0);\n'
                '    if (strcmp(raw.body, msg) != 0) {\n'
                '        fprintf(stderr, "mismatch: got=[%s] want=[%s]\\n", raw.body, msg);\n'
                '        return 1;\n'
                '    }\n'
                '    return 0;\n'
                '}\n',
                encoding="utf-8",
                newline="\n",
            )
            bin_path = out / "test_sms_pdu"
            res = subprocess.run(
                [
                    cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(ROOT / "src" / "lg6151m-modemd"),
                    "-I", str(ROOT / "src" / "common"),
                    str(ROOT / "src" / "common" / "lg_json.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "sms.c"),
                    str(ROOT / "src" / "lg6151m-modemd" / "sms_pdu.c"),
                    str(harness),
                    "-o", str(bin_path),
                ],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(bin_path)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
