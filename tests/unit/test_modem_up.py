"""Runtime contract for the shipped V6 base-files modem bring-up script.

These tests execute openwrt/feed/lg6151m-modem/files/lg6151m-modem-up with
temp paths and stub modem/IP tools. No device path is read or written.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import pytest

pytestmark = pytest.mark.needs('sh')

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "openwrt/feed/lg6151m-modem/files/lg6151m-modem-up"
SH = shutil.which("sh")

PLAN = (
    "dial.ifname={ifname}\n"
    "dial.v4_addr=10.9.8.2\n"
    "dial.v4_prefix=30\n"
    "dial.v4_gw=10.9.8.3\n"
    "dial.mtu=1500\n"
    "dial.v4_dns1=10.9.8.4\n"
    "dial.v4_dns2=\n"
    "dial.apn=operator.apn\n"
)


@unittest.skipIf(SH is None, "requires a POSIX sh")
class ModemUpTest(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="modem-up-test-")
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.stubs = self.tmp / "stubs"
        self.stubs.mkdir()
        self.calls = self.tmp / "calls"
        self.run_dir = self.tmp / "run"
        self.log_dir = self.tmp / "logs"
        self.sys_net = self.tmp / "sys_net"
        (self.sys_net / "wwan0").mkdir(parents=True)
        self.conf = self.tmp / "modem.conf"
        self.conf.write_text("apn=operator.apn\nip_type=1\n", encoding="utf-8")
        self.modemd = self._exe("modemd", self._modemd_script())
        self.ip = self._exe("ip", '#!/bin/sh\nprintf "ip %s\\n" "$*" >> "$LG_TEST_CALLS"\nexit 0\n')

    def _exe(self, name: str, text: str) -> Path:
        path = self.stubs / name
        path.write_text(text, encoding="utf-8", newline="\n")
        path.chmod(0o755)
        return path

    def _modemd_script(self, *, plan_ifname: str = "wwan0", fail_all: bool = False,
                       contexts: bool = True) -> str:
        plan = PLAN.format(ifname=plan_ifname)
        fail = "0" if fail_all else "1"
        extra_contexts = (
            '    printf "at.rsp=+CGDCONT: 2,\\\"IP\\\",\\\"operator.apn\\\",\\\"\\\",\\\"\\\",0,0\\n"\n'
            '    printf "at.rsp=+CGDCONT: 3,\\\"IP\\\",\\\"other.apn\\\",\\\"\\\",\\\"\\\",0,0\\n" ;;\n'
            if contexts else '    printf "at.rsp=+CGDCONT: 2,\\\"IP\\\",\\\"\\\",\\\"\\\",\\\"\\\",0,0\\n" ;;\n'
        )
        # A failing dial is always available to the stub; tests that expect a
        # successful dial choose the mode file.
        return (
            "#!/bin/sh\n"
            'printf "%s\\n" "$*" >> "$LG_TEST_CALLS"\n'
            'case " $* " in\n'
            '  *" --query at --at-cmd AT+CGDCONT? "*)\n'
            '    printf "at.rsp=+CGDCONT: 1,\\\"IPV4V6\\\",\\\"ims\\\",\\\"\\\",\\\"\\\",0,0\\n"\n'
            + extra_contexts +
            '  *" --query at --at-cmd AT+CGPADDR=2 "*)\n'
            '    printf "at.rsp=+CGPADDR: 2,\\\"10.9.8.2\\\"\\n" ;;\n'
            '  *" --query at --at-cmd AT+CGPADDR="*)\n'
            '    printf "at.rsp=+CME ERROR: 100\\n" ;;\n'
            '  *" --dial "*)\n'
            f'    if [ -f "$LG_TEST_FAIL_DIAL" ]; then exit 3; fi\n'
            '    case " $* " in *" --apn  --ip-type "*) exit 3 ;; esac\n'
            f"    if [ {fail!r} = 0 ]; then exit 3; fi\n"
            f"    cat <<\'EOF\'\n{plan}EOF\n"
            '    exit 0 ;;\n'
            "esac\n"
            "exit 0\n"
        )

    def env(self, **overrides: str) -> dict[str, str]:
        env = os.environ.copy()
        env.update({
            "PATH": f"{self.stubs}:{env.get('PATH', '/usr/bin:/bin')}",
            "LG_RUN_DIR": str(self.run_dir),
            "LG_LOG_DIR": str(self.log_dir),
            "LG_MODEM_CONF": str(self.conf),
            "LG_MODEMD": str(self.modemd),
            "LG_SYS_NET": str(self.sys_net),
            "LG_TEST_CALLS": str(self.calls),
            "LG_SKIP_NVRAM_MOUNTS": "1",
            "LG_SKIP_CCCI_BOOT": "1",
            "LG_MODEM_SETTLE": "0",
            # The explicit reconnect path is under test; netifd owns the
            # route when the box is running normally.
            "LG_NETIFD_MANAGED": "1",
        })
        env.update(overrides)
        return env

    def run_script(self, **overrides: str) -> subprocess.CompletedProcess[str]:
        env = self.env(**overrides)
        return subprocess.run([SH, str(SCRIPT)], env=env, capture_output=True, text=True, timeout=15)

    def calls_text(self) -> str:
        return self.calls.read_text(encoding="utf-8") if self.calls.exists() else ""

    def log_text(self) -> str:
        return (self.log_dir / "modem-up.log").read_text(encoding="utf-8")

    def test_shell_syntax(self) -> None:
        self.assertEqual(subprocess.run([SH, "-n", str(SCRIPT)], capture_output=True, text=True, timeout=10).returncode, 0)

    def test_successful_dial_writes_map_state_and_keep_marker(self) -> None:
        res = self.run_script()
        self.assertEqual(res.returncode, 0, res.stderr + self.log_text())
        self.assertIn("--state-dir " + str(self.run_dir), self.calls_text())
        self.assertIn("--wan-map " + str(self.run_dir / "wan.map"), self.calls_text())
        self.assertIn("--dial --apn operator.apn --ip-type 1", self.calls_text())
        self.assertEqual((self.run_dir / "wan.map").read_text(encoding="utf-8").split(), ["wwan0", "wwan0"])
        state = (self.run_dir / "bearer.state").read_text(encoding="utf-8")
        self.assertIn("ADDR=10.9.8.2", state)
        self.assertIn("GW=10.9.8.3", state)
        self.assertIn("MTU=1500", state)
        self.assertTrue((self.run_dir / "modem.keep").exists())
        self.assertIn("== done", self.log_text())
        self.assertIn("ip link set wwan0 mtu 1500 up", self.calls_text())

    def test_direct_path_applies_address_only_when_netifd_does_not_manage(self) -> None:
        res = self.run_script(LG_NETIFD_MANAGED="0")
        self.assertEqual(res.returncode, 0, res.stderr + self.log_text())
        calls = self.calls_text()
        self.assertIn("ip route flush dev wwan0", calls)
        self.assertIn("ip addr replace 10.9.8.2/30 dev wwan0", calls)

    def test_auto_apn_queries_once_and_dials_the_first_usable_context(self) -> None:
        self.conf.write_text("apn=auto\nip_type=9\n", encoding="utf-8")
        res = self.run_script()
        self.assertEqual(res.returncode, 0, res.stderr + self.log_text())
        calls = self.calls_text()
        self.assertEqual(calls.count("--dial "), 3)
        self.assertIn("--dial --apn  --ip-type 3", calls)
        self.assertIn("--dial --apn  --ip-type 1", calls)
        self.assertIn("AT+CGDCONT?", calls)
        self.assertIn("--dial --apn operator.apn --ip-type 1", calls)

    def test_manual_apn_is_not_retried_after_refusal(self) -> None:
        self.calls.write_text("", encoding="utf-8")
        fail = self.tmp / "fail"
        fail.write_text("1", encoding="utf-8")
        res = self.run_script(LG_TEST_FAIL_DIAL=str(fail))
        self.assertEqual(res.returncode, 3, res.stderr + self.log_text())
        self.assertEqual(self.calls_text().count("--dial "), 1)
        self.assertIn("FAIL dial failed", self.log_text())

    def test_auto_apn_without_a_candidate_fails_closed(self) -> None:
        self.conf.write_text("apn=\n", encoding="utf-8")
        self.modemd = self._exe("modemd", self._modemd_script(fail_all=True, contexts=False))
        res = self.run_script(LG_TEST_FAIL_DIAL=str(self.calls))
        self.assertEqual(res.returncode, 1, res.stderr + self.log_text())
        self.assertIn("FAIL no apn available", self.log_text())
        self.assertEqual(self.calls_text().count("--dial "), 2)

    def test_missing_bearer_netdev_is_exit_four(self) -> None:
        self.modemd = self._exe("modemd", self._modemd_script(plan_ifname="ccmni9"))
        shutil.rmtree(self.sys_net / "wwan0")
        res = self.run_script()
        self.assertEqual(res.returncode, 4, res.stderr + self.log_text())
        self.assertIn("FAIL dial answered ccmni9 but no bearer netdev exists", self.log_text())
        self.assertFalse((self.run_dir / "bearer.state").exists())

    def test_missing_planned_interface_falls_back_to_wwan0(self) -> None:
        self.modemd = self._exe("modemd", self._modemd_script(plan_ifname="ccmni0"))
        res = self.run_script()
        self.assertEqual(res.returncode, 0, res.stderr + self.log_text())
        self.assertEqual((self.run_dir / "wan.map").read_text(encoding="utf-8").split(), ["ccmni0", "wwan0"])
        self.assertIn("IF=wwan0", (self.run_dir / "bearer.state").read_text(encoding="utf-8"))

    def test_active_bearer_state_is_reused_after_a_refused_dial(self) -> None:
        self.run_dir.mkdir()
        self.conf.write_text("apn=auto\n", encoding="utf-8")
        self.modemd = self._exe("modemd", self._modemd_script(fail_all=True))
        (self.run_dir / "bearer.state").write_text(
            "IF=wwan0\nORIG=ccmni2\nADDR=10.9.8.2\nPREFIX=30\nGW=10.9.8.3\nDNS1=10.9.8.4\nDNS2=\nMTU=1400\n",
            encoding="utf-8",
        )
        res = self.run_script()
        self.assertEqual(res.returncode, 0, res.stderr + self.log_text())
        self.assertIn("reusing active bearer wwan0 10.9.8.2/30", self.log_text())
        self.assertIn("ip link set wwan0 mtu 1400 up", self.calls_text())
        self.assertTrue((self.run_dir / "modem.keep").exists())

    def test_log_budget_keeps_only_the_tail(self) -> None:
        self.log_dir.mkdir(parents=True)
        old = self.log_dir / "lg6151m-mdfs.log"
        old.write_text("0123456789ABCDEFGHIJ", encoding="utf-8")
        res = self.run_script(LG_LOG_MAX="10", LG_LOG_KEEP="5")
        self.assertEqual(res.returncode, 0, res.stderr + self.log_text())
        self.assertEqual(old.read_text(encoding="utf-8"), "")
        self.assertEqual((self.log_dir / "lg6151m-mdfs.log.1").read_text(encoding="utf-8"), "FGHIJ")


if __name__ == "__main__":
    unittest.main()
