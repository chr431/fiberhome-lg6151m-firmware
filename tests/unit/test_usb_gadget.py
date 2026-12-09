"""S18usb - USB device mode, and the boundary it must not cross.

alpha.22: the kernel gained the MTU3 controller, so the gadget this image has
always carried can finally bind. These tests are host-only and run the script
against a venue - a temporary directory standing in for configfs and one for
/sys/class/udc - because the two properties that matter are cheap to state and
expensive to get wrong:

* **no controller, no change.** alpha.21 and every image whose kernel lacks
  CONFIG_USB_MTU3 must boot exactly as before, so a boot with an empty udc
  directory has to leave the tree untouched.
* **a link, not a bridge.** usb0 gets a point-to-point address and never joins
  br-lan, never enables forwarding, and is allowed through the firewall only as
  a management zone (configs/net/nft.json).

The device measurement itself is docs/investigations/usb-capability.md.
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "rootfs" / "etc" / "rc.d" / "S18usb"
NFT = ROOT / "configs" / "net" / "nft.json"


def _can_symlink():
    """Whether the *script's* `ln -s` makes a link on this host, not Python's.

    The venue runs S38usb under `sh`, so this probes that: Python's `os.symlink`
    succeeds on a Windows host that grants the unprivileged-create flag while
    MSYS `ln -s` still fails (measured 2026-11-16), and a probe that measured
    Python reported a missing link the device makes with one call.
    """
    sh = shutil.which("sh")
    if sh is None:
        return False
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp, "a").write_text("", encoding="utf-8")
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env["MSYS"] = "winsymlinks:nativestrict"
        done = subprocess.run([sh, "-c", "ln -s a b"], cwd=tmp, env=env,
                              capture_output=True, text=True, check=False)
        return done.returncode == 0 and Path(tmp, "b").is_symlink()


class UsbGadgetTest(unittest.TestCase):
    # The commands that would put usb0 on the bridge or route it. A stub PATH
    # records every one of them a reachable line calls, so a `brctl addif` or
    # an `ip ... master br-lan` added to the gadget path fails here.
    NOT_FOR_USB0 = ("brctl", "bridge", "sysctl", "iptables", "nft", "ip")

    def setUp(self):
        self.text = SCRIPT.read_text(encoding="utf-8")

    def test_shell_syntax(self):
        done = subprocess.run(["sh", "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stderr)

    def _venue(self, udc_names, stubs=False):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        base = Path(tmp.name)
        cfg = base / "config"
        (cfg / "usb_gadget").mkdir(parents=True)
        udc = base / "udc"
        udc.mkdir()
        for name in udc_names:
            (udc / name).write_text("", encoding="utf-8")
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env.update({
            "V5_USB_LOG": (base / "usb.log").as_posix(),
            "V5_CONFIGFS": cfg.as_posix(),
            "V5_UDC": udc.as_posix(),
            "V5_USB_WAIT": "0",
            # MSYS otherwise emulates `ln -s` as a copy (or fails), and the
            # venue would report a link the device makes with one call.
            "MSYS": "winsymlinks:nativestrict",
        })
        if stubs:
            self.recorder = self._stubs(base)
            env["PATH"] = os.pathsep.join([(base / "stub-bin").as_posix(), env["PATH"]])
        done = subprocess.run(["sh", str(SCRIPT)], capture_output=True, text=True,
                              env=env, check=False)
        log = (base / "usb.log").read_text(encoding="utf-8") if (base / "usb.log").exists() else ""
        return base, done, cfg, log

    def _stubs(self, base):
        """A PATH of commands that record their own invocation, then refuse."""
        stub_bin = base / "stub-bin"
        stub_bin.mkdir()
        recorder = base / "commands.log"
        for name in self.NOT_FOR_USB0:
            path = stub_bin / name
            path.write_text(
                "#!/bin/sh\n"
                'printf "%s %s\\n" "' + name + '" "$*" >> "' + recorder.as_posix() + '"\n'
                "exit 1\n", encoding="utf-8")
            os.chmod(path, 0o755)
        return recorder

    def test_without_a_controller_nothing_is_created(self):
        """An image whose kernel has no UDC must boot unchanged."""
        _, done, cfg, log = self._venue([])
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("no UDC", log)
        self.assertFalse((cfg / "usb_gadget" / "g1").exists(),
                         "nothing may be built without a controller")

    def test_with_a_controller_the_gadget_is_built_and_bound(self):
        _, done, cfg, log = self._venue(["11201000.usb"])
        self.assertEqual(done.returncode, 0, done.stderr)
        g = cfg / "usb_gadget" / "g1"
        self.assertEqual((g / "idVendor").read_text().strip(), "0x2c7c")
        self.assertEqual((g / "idProduct").read_text().strip(), "0x7006")
        self.assertEqual((g / "os_desc" / "qw_sign").read_text().strip(), "MSFT100")
        self.assertEqual((g / "os_desc" / "use").read_text().strip(), "1")
        self.assertEqual((g / "functions" / "ncm.usb0").is_dir(), True)
        self.assertEqual((g / "functions" / "ecm.usb0").is_dir(), True)
        # NCM is the default since the alpha.23 round; RNDIS stays selectable
        # through V5_USB_FUNCS and must not exist in a default build.
        self.assertFalse((g / "functions" / "rndis.usb0").exists())
        self.assertEqual((g / "UDC").read_text().strip(), "11201000.usb")
        self.assertIn("bound g1 to 11201000.usb", log)
        # The one LAN reference is a MAC read, and it may not be a dependency:
        # with no br-lan the gadget still gets a serial of its own.
        self.assertEqual((g / "strings" / "0x409" / "serialnumber").read_text().strip(),
                         "V5USB0001",
                         "a gadget needs no bridge to carry an identity")

    def test_the_configuration_is_linked_for_windows(self):
        """The two links configfs needs: function into the config, config into os_desc.

        Skipped where the host cannot create a symlink at all: MSYS without
        Developer Mode fails every `ln -s` silently, so the venue would report
        a missing link the device makes without effort.
        """
        if not _can_symlink():
            self.skipTest("this host cannot create symlinks")
        _, done, cfg, log = self._venue(["11201000.usb"])
        self.assertEqual(done.returncode, 0, done.stderr)
        g = cfg / "usb_gadget" / "g1"
        self.assertTrue((g / "os_desc" / "c.1").is_symlink())
        self.assertTrue((g / "configs" / "c.1" / "ncm.usb0").is_symlink())
        self.assertTrue((g / "configs" / "c.1" / "ecm.usb0").is_symlink())

    def test_a_boot_with_a_controller_runs_no_bridging_command(self):
        """A link, not a bridge - judged by what the boot ran, not by its text.

        The gadget is built in the venue first, so this is a boot that took the
        path under test; any reachable line that reached for the bridge, the
        forwarding knobs or the firewall is recorded by its stub.
        """
        _, done, cfg, log = self._venue(["11201000.usb"], stubs=True)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertTrue((cfg / "usb_gadget" / "g1" / "idVendor").is_file(),
                        "the gadget was built, so the boot ran the path")
        ran = self.recorder.read_text(encoding="utf-8") if self.recorder.exists() else ""
        self.assertFalse(ran, "usb0 must not be bridged or routed: " + ran)

    def test_the_interface_carries_the_point_to_point_address(self):
        # The address step needs /sys/class/net/usb0, which a host venue cannot
        # create - it is measured on the box (docs/investigations/
        # usb-capability.md). What is asserted here is the address itself,
        # because ADR-0016's third decision and the board-io-registry's USB-C
        # row fix it, and the PC-side runbook pings it.
        self.assertIn("169.254.9.1/16", self.text)  # v5t: text-ok usb0's address is fixed by ADR-0016 decision 3 and the board-io-registry USB-C row; the runbook reaches the box on it

    def test_no_boot_script_finds_a_program_with_command_v(self):
        """`command -v` is not a builtin in this image's shell.

        Measured on the alpha.22 boot (2026-11-16): `sh -c 'command -v ip'`
        answered `sh: command: not found` and exited 127, so the address step was
        skipped and `usb0` came up with no address while the log said nothing
        about it. S40ssh carried the same probe, so its `setsid` branch had never
        run either. A path test works in every shell this image has.
        """
        rc = ROOT / "rootfs" / "etc" / "rc.d"
        offenders = []
        for path in sorted(rc.glob("S*")):
            code = "\n".join(line for line in path.read_text(encoding="utf-8", errors="replace").splitlines()
                             if not line.lstrip().startswith("#"))
            if "command -v" in code:
                offenders.append(path.name)
        self.assertEqual(offenders, [], "probe with [ -x PATH ], not command -v")

    def test_the_firewall_carries_a_management_zone_for_usb0(self):
        model = json.loads(NFT.read_text(encoding="utf-8"))
        zone = model["zones"].get("usb")
        self.assertIsNotNone(zone, "nft.json needs a zone for usb0")
        self.assertEqual(zone["interfaces"], ["usb0"])
        self.assertEqual(zone["role"], "mgmt")
        self.assertNotIn("forward_to", zone)
        self.assertFalse(zone.get("masquerade", False))
        self.assertEqual(sorted(zone["services"]), ["icmp", "ssh"])


class UsbApplyTest(unittest.TestCase):
    """v5usb-apply.sh: default-ON Type-C LAN bridge with automatic OOB fallback."""

    APPLY = ROOT / "rootfs" / "usr" / "sbin" / "v5usb-apply.sh"

    def _run(self, conf_text=None, arg_path=None, has_usb=True, has_br=True, already_bridged=False):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            sys_net = base / "sys_net"
            sys_net.mkdir()
            if has_usb:
                (sys_net / "usb0").mkdir()
            if has_br:
                (sys_net / "br-lan" / "brif").mkdir(parents=True)
                if already_bridged and has_usb:
                    (sys_net / "br-lan" / "brif" / "usb0").write_text("", encoding="utf-8")

            stub_bin = base / "stub-bin"
            stub_bin.mkdir()
            rec = base / "commands.log"
            for cmd in ("ip", "brctl"):
                p = stub_bin / cmd
                p.write_text(
                    "#!/bin/sh\n"
                    'printf "%s %s\\n" "' + cmd + '" "$*" >> "' + rec.as_posix() + '"\n'
                    "exit 0\n",
                    encoding="utf-8",
                )
                os.chmod(p, 0o755)
            flock_stub = stub_bin / "flock"
            flock_stub.write_text(
                "#!/bin/sh\n"
                "shift\n"
                'exec "$@"\n',
                encoding="utf-8",
            )
            os.chmod(flock_stub, 0o755)

            conf = base / "usb.conf"
            if conf_text is not None:
                conf.write_text(conf_text, encoding="utf-8")

            env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
            env.update({
                "PATH": os.pathsep.join([stub_bin.as_posix(), env.get("PATH", "")]),
                "V5_USB_CONF": conf.as_posix(),
                "V5_SYS_NET": sys_net.as_posix(),
                "V5_NET_LOCK": (base / "net.lock").as_posix(),
                "V5_LOG": (base / "boot.log").as_posix(),
            })
            cmd = ["sh", self.APPLY.as_posix()]
            if arg_path is not None:
                cmd.append(arg_path)
            done = subprocess.run(cmd, capture_output=True, text=True, env=env, check=False)
            cmds = rec.read_text(encoding="utf-8").splitlines() if rec.exists() else []
            return done, cmds

    def test_shell_syntax(self):
        done = subprocess.run(["sh", "-n", self.APPLY.as_posix()], capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_default_without_config_bridges_usb0_to_br_lan(self):
        done, cmds = self._run(conf_text=None, has_usb=True, has_br=True)
        self.assertEqual(done.returncode, 0, done.stderr + done.stdout)
        body = json.loads(done.stdout.strip())
        self.assertEqual(body, {"ok": True, "lan_bridge": True, "present": True, "bridged": True})
        self.assertEqual(cmds, [
            "ip addr flush dev usb0",
            "brctl addif br-lan usb0",
            "ip link set usb0 up",
        ])

    def test_lan_bridge_zero_keeps_oob_and_unbridges(self):
        done, cmds = self._run(conf_text="lan_bridge=0\n", has_usb=True, has_br=True, already_bridged=True)
        self.assertEqual(done.returncode, 0, done.stderr + done.stdout)
        body = json.loads(done.stdout.strip())
        self.assertEqual(body, {
            "ok": True, "lan_bridge": False, "present": True, "bridged": False,
            "addr": "169.254.9.1/16",
        })
        self.assertEqual(cmds, [
            "brctl delif br-lan usb0",
            "ip link set usb0 up",
            "ip addr replace 169.254.9.1/16 dev usb0",
        ])

    def test_missing_bridge_keeps_oob_without_flushing(self):
        done, cmds = self._run(conf_text=None, has_usb=True, has_br=False)
        self.assertEqual(done.returncode, 0, done.stderr + done.stdout)
        body = json.loads(done.stdout.strip())
        self.assertEqual(body, {
            "ok": True, "lan_bridge": True, "present": True, "bridged": False,
            "reason": "bridge_missing",
        })
        self.assertEqual(cmds, [])

    def test_missing_usb0_exits_zero_with_present_false(self):
        done, cmds = self._run(conf_text=None, has_usb=False, has_br=True)
        self.assertEqual(done.returncode, 0, done.stderr + done.stdout)
        body = json.loads(done.stdout.strip())
        self.assertEqual(body, {"ok": True, "lan_bridge": True, "present": False, "bridged": False})
        self.assertEqual(cmds, [])

    def test_invalid_config_exits_nonzero_with_error_json(self):
        done, cmds = self._run(conf_text="lan_bridge=invalid\n", has_usb=True, has_br=True)
        self.assertNotEqual(done.returncode, 0)
        body = json.loads(done.stdout.strip())
        self.assertFalse(body["ok"])
        self.assertIn("error", body)
        self.assertEqual(cmds, [])
