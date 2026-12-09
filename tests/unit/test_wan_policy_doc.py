#!/usr/bin/env python3
"""The egress document as the boot script reads it (ADR-0032).

S36wan is the one writer of /run/v5/wan.policy at boot; v5netd watches that
file and the control's applier rewrites it when a page saves a mode. The test
builds the script's own venue - a fake sysfs, data root and run dir under a
temp tree - and asserts the runtime policy it renders from the document.
"""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "rootfs" / "etc" / "rc.d" / "S36wan"


def run(args, env):
    return subprocess.run(args, env=env, capture_output=True, text=True, timeout=60)


class WanPolicyDocumentTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.data = self.root / "data"
        self.run_dir = self.root / "run"
        self.sys = self.root / "sys"
        (self.data / "v5" / "etc").mkdir(parents=True)
        self.run_dir.mkdir()
        (self.sys / "class" / "net" / "eth1").mkdir(parents=True)

    def env(self, **extra):
        env = {
            "PATH": os.environ.get("PATH", ""),
            "V5_DATA": str(self.data),
            "V5_RUN": str(self.run_dir),
            "V5_SYSFS": str(self.sys),
            "V5_LOG": str(self.root / "boot.log"),
            # The script addresses the port after the policy; none of that can
            # work in a temp tree, and none of it is this test's subject.
            "WAN_ENABLE": "0",
        }
        env.update(extra)
        return env

    def policy(self):
        path = self.run_dir / "wan.policy"
        self.assertTrue(path.is_file(), "S36wan wrote no runtime policy")
        out = {}
        for line in path.read_text(encoding="utf-8").splitlines():
            if "=" in line and not line.startswith("#"):
                k, _, v = line.partition("=")
                out[k] = v
        return out

    def write_doc(self, text):
        (self.data / "v5" / "etc" / "wan.policy").write_text(text, encoding="utf-8", newline="\n")

    def test_document_mode_and_weight_reach_the_runtime_policy(self):
        self.write_doc("mode=split\nweight=35\n")
        proc = run(["sh", str(SCRIPT)], self.env())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        pol = self.policy()
        self.assertEqual(pol["mode"], "split")
        self.assertEqual(pol["weight"], "35")
        self.assertEqual(pol["wire"], "eth1")
        self.assertEqual(pol["bearer"], "wwan0")
        self.assertEqual(pol["prefer"], "bearer")

    def test_no_document_means_wan_prefer_decides(self):
        # WAN_PREFER is the operator's wan.env (ADR-0020), not process env:
        # the script sets it from that file before the egress document is read.
        (self.data / "v5" / "etc" / "wan.env").write_text("WAN_PREFER=wire\n", encoding="utf-8", newline="\n")
        proc = run(["sh", str(SCRIPT)], self.env())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        pol = self.policy()
        self.assertEqual(pol["mode"], "ethernet_preferred")
        self.assertEqual(pol["prefer"], "wire")

    def test_cellular_only_turns_the_wired_default_off(self):
        self.write_doc("mode=cellular_only\n")
        proc = run(["sh", str(SCRIPT)], self.env())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        log = (self.root / "boot.log").read_text(encoding="utf-8")
        self.assertIn("wired default off", log)
        self.assertEqual(self.policy()["mode"], "cellular_only")

    def test_an_unknown_mode_falls_back_and_says_so(self):
        self.write_doc("mode=teleport\nweight=999\n")
        proc = run(["sh", str(SCRIPT)], self.env())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        pol = self.policy()
        self.assertEqual(pol["mode"], "cellular_preferred")
        self.assertEqual(pol["weight"], "50", "an out-of-range weight clamps to the default")
        log = (self.root / "boot.log").read_text(encoding="utf-8")
        self.assertIn("is not one of the five", log)

    def test_the_document_is_read_as_data_and_never_executed(self):
        """A value another writer stored must never run as a command.

        The document belongs to the GUI; the boot script is a reader. Sourcing
        it (or evaluating a value) would run whatever a page - or a hand edit -
        put there, as root, at boot. The proof is a document whose lines leave
        a file behind if anything executes them: the run has to succeed, the
        mode has to be the one the reader parsed, and the marker has to be
        absent.
        """
        marker = self.root / "executed"
        self.write_doc("mode=split\ntouch %s\nweight=$(touch %s)\n" % (marker, marker))
        proc = run(["sh", str(SCRIPT)], self.env())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertFalse(marker.exists(), "the egress document was executed, not read")
        pol = self.policy()
        self.assertEqual(pol["mode"], "split")
        self.assertEqual(pol["weight"], "50",
                         "a value that is not a number is the default, not an expansion")


if __name__ == "__main__":
    unittest.main()
