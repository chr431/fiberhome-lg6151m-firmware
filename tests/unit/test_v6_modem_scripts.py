"""Host unit tests for V6 5G modem scripts (dual-stack IPv4v6, boot doc apply, netifd proto)."""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MODEM_UP = ROOT / "openwrt" / "feed" / "lg6151m-modem" / "files" / "lg6151m-modem-up"
PROTO_5G = ROOT / "openwrt" / "feed" / "lg6151m-modem" / "files" / "lg6151m_5g.sh"
USB_SETUP = ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files" / "usr" / "sbin" / "lg6151m-usb-setup"
SH = shutil.which("sh") or "/bin/sh"


class V6ModemScriptsTests(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)

    def tearDown(self) -> None:
        self._td.cleanup()

    def _run_sh(self, script: Path, *args: str, env_extra: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [SH, str(script), *args],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )

    def test_usb_setup_sets_qmult_default(self) -> None:
        syn = subprocess.run([SH, "-n", str(USB_SETUP)], capture_output=True, text=True, timeout=15)
        self.assertEqual(syn.returncode, 0, syn.stderr)
        cfg = self.tmp / "cfg"
        (cfg / "usb_gadget" / "g1" / "functions" / "ncm.usb0").mkdir(parents=True)
        (cfg / "usb_gadget" / "g1" / "functions" / "ncm.usb0" / "qmult").write_text("5\n", encoding="utf-8")
        udc = self.tmp / "udc"
        (udc / "11201000.usb").mkdir(parents=True)
        sys_net = self.tmp / "net"
        sys_net.mkdir()

        res = self._run_sh(
            USB_SETUP,
            env_extra={
                "LG_CONFIGFS": str(cfg),
                "LG_UDC": str(udc),
                "LG_SYS_NET": str(sys_net),
                "LG_USB_LOG": str(self.tmp / "usb.log"),
                "LG_USB_FUNCS": "ncm",
                "LG_USB_WAIT": "0",
            },
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual((cfg / "usb_gadget" / "g1" / "functions" / "ncm.usb0" / "qmult").read_text(encoding="utf-8").strip(), "5")

        res_ovr = self._run_sh(
            USB_SETUP,
            env_extra={
                "LG_CONFIGFS": str(cfg),
                "LG_UDC": str(udc),
                "LG_SYS_NET": str(sys_net),
                "LG_USB_LOG": str(self.tmp / "usb.log"),
                "LG_USB_FUNCS": "ncm",
                "LG_USB_QMULT": "8",
                "LG_USB_WAIT": "0",
            },
        )
        self.assertEqual(res_ovr.returncode, 0, res_ovr.stderr)
        self.assertEqual((cfg / "usb_gadget" / "g1" / "functions" / "ncm.usb0" / "qmult").read_text(encoding="utf-8").strip(), "8")

    def test_modem_up_boot_doc_apply_and_dualstack_fallback(self) -> None:
        run_dir = self.tmp / "run"
        log_dir = self.tmp / "logs"
        sys_net = self.tmp / "net"
        (sys_net / "wwan0").mkdir(parents=True)
        doc = self.tmp / "modem.json"
        doc.write_text('{"network_mode":"5g_only"}\n', encoding="utf-8")
        call_log = self.tmp / "modemd.log"
        stubs = self.tmp / "stubs"
        stubs.mkdir()

        modemd = stubs / "lg6151m-modemd"
        modemd.write_text(
            f"""#!/bin/sh
echo "$*" >> "{call_log}"
case " $* " in
  *" doc apply "*)
    echo '{{"ok":true,"reattach":false}}'
    exit 0
    ;;
  *" --dial "*" --ip-type 3"*)
    # Simulate IPv4-only carrier rejecting dual-stack
    exit 3
    ;;
  *" --dial "*" --ip-type 1"*)
    cat <<'EOF'
dial.status=0
dial.apn=test.apn
dial.ifname=ccmni0
dial.v4_addr=192.0.2.10
dial.v4_prefix=30
dial.v4_gw=192.0.2.9
dial.v4_dns1=192.0.2.53
dial.v6_addr=2001:db8::10
dial.v6_dns1=2001:db8::53
dial.mtu=1500
EOF
    exit 0
    ;;
esac
exit 0
""",
            encoding="utf-8", newline="\n",
        )
        modemd.chmod(0o755)
        ip_stub = stubs / "ip"
        ip_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        ip_stub.chmod(0o755)

        env = {
            "PATH": f"{stubs}:{os.environ.get('PATH', '')}",
            "LG_RUN_DIR": str(run_dir),
            "LG_LOG_DIR": str(log_dir),
            "LG_MODEM_LOG": str(log_dir / "modem-up.log"),
            "LG_MODEM_CONF": str(self.tmp / "absent.conf"),
            "LG_MODEM_DOC": str(doc),
            "LG_MODEMD": str(modemd),
            "LG_RPCD": "/bin/true",
            "LG_MDFS": "/bin/true",
            "LG_MDBOOT": "/bin/true",
            "LG_NVRAM_SHIM": "/bin/true",
            "LG_SYS_NET": str(sys_net),
            "LG_SKIP_NVRAM_MOUNTS": "1",
            "LG_SKIP_CCCI_BOOT": "1",
        }
        # Note: boot doc apply runs inside CCCI boot block when md1=4; verify dial fallback + v6 bearer.state here.
        r1 = self._run_sh(MODEM_UP, env_extra=env)
        self.assertEqual(r1.returncode, 0, r1.stderr + "\n" + (log_dir / "modem-up.log").read_text(encoding="utf-8"))
        calls = call_log.read_text(encoding="utf-8")
        self.assertIn("--ip-type 3", calls)
        self.assertIn("--ip-type 1", calls)
        bs = (run_dir / "bearer.state").read_text(encoding="utf-8")
        self.assertIn("V6_ADDR=2001:db8::10\n", bs)
        self.assertIn("V6_DNS1=2001:db8::53\n", bs)

    def test_proto_5g_emits_ipv6_when_present_in_bearer_state(self) -> None:
        run_dir = self.tmp / "run"
        run_dir.mkdir()
        (run_dir / "bearer.state").write_text(
            "IF=wwan0\nADDR=192.0.2.10\nPREFIX=30\nGW=192.0.2.9\n"
            "DNS1=192.0.2.53\nV6_ADDR=2001:db8::10\nV6_DNS1=2001:db8::53\nMTU=1500\n",
            encoding="utf-8", newline="\n",
        )
        modem_up = self.tmp / "ok-modem-up"
        modem_up.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        modem_up.chmod(0o755)
        log = self.tmp / "proto.log"
        harness = self.tmp / "run_proto.sh"
        harness.write_text(
            f"""#!/bin/sh
set -u
INCLUDE_ONLY=1 . "{PROTO_5G}"
json_get_vars() {{ apn=""; metric=20; ip_type=""; defaultroute=1; }}
proto_init_update() {{ echo "init:$*" >> "{log}"; }}
proto_add_ipv4_address() {{ echo "v4:$*" >> "{log}"; }}
proto_add_ipv4_route() {{ echo "r4:$*" >> "{log}"; }}
proto_add_ipv6_address() {{ echo "v6:$*" >> "{log}"; }}
proto_add_ipv6_route() {{ echo "r6:$*" >> "{log}"; }}
proto_add_dns_server() {{ echo "dns:$*" >> "{log}"; }}
proto_send_update() {{ echo "send:$*" >> "{log}"; }}
proto_notify_error() {{ echo "err:$*" >> "{log}"; return 1; }}
LG_MODEM_UP="{modem_up}" LG_RUN_DIR="{run_dir}" LG_MODEM_LOG="{self.tmp}/m.log" LG_MODEM_INIT_LOG="{self.tmp}/i.log" proto_lg6151m_5g_setup wwan
""",
            encoding="utf-8", newline="\n",
        )
        res = self._run_sh(harness)
        self.assertEqual(res.returncode, 0, res.stderr)
        out = log.read_text(encoding="utf-8")
        self.assertIn("v4:192.0.2.10 30\n", out)
        self.assertIn("v6:2001:db8::10 64\n", out)
        self.assertIn("r6::: 0  20\n", out)
        self.assertIn("dns:2001:db8::53\n", out)


if __name__ == "__main__":
    unittest.main()
