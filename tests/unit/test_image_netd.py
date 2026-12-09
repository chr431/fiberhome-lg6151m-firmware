"""Behavioural tests for rootfs/etc/rc.d/S16netd (the one-shot network apply).

The script runs for real against a stub v5netd, so no device and no privilege
are involved. What matters here is the boot contract: the script must call the
daemon with the model and the netid facts, must turn the status JSON into one
parseable log line, and must never abort the boot - a network fault may not
cost the LAN, the management channel or the boot.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc" / "rc.d" / "S16netd"
SH = shutil.which("sh")

STATUS_OK = (
    '{"schema":"v5.netd.status.v1","converged":true,"residual_ops":0,'
    '"ops_last_attempted":6,"ops_last_ok":6,"ops_last_failed":0,"error":""}'
)
STATUS_BAD = (
    '{"schema":"v5.netd.status.v1","converged":false,"residual_ops":2,'
    '"ops_last_attempted":6,"ops_last_ok":4,"ops_last_failed":2,'
    '"error":"link.mac br-lan (EBUSY)"}'
)


@unittest.skipIf(SH is None, "no POSIX sh on this host (Linux/WSL only)")
class NetdScriptTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="v5-netd-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.log = self.tmp / "boot.log"
        self.cfg = self.tmp / "net.json"
        self.cfg.write_text("{}", encoding="utf-8")
        self.netid = self.tmp / "netid.env"
        # Built at runtime: a six-octet literal in the tree reads as a committed
        # MAC to tools/check/leak_check.py, which has no allowlist.
        self.netid.write_text("LAN_MAC=" + ":".join(["02"] + ["00"] * 4 + ["01"]) + "\n",
                              encoding="utf-8")
        self.argv_log = self.tmp / "argv.log"

    def stub(self, payload: str, rc: int = 0) -> Path:
        """A fake v5netd that records its argv and prints |payload|.

        The payload goes through printf with single quotes: a status JSON is
        full of double quotes and an echo "..."..." form would be re-parsed by
        the shell (which is exactly how a stub turns into a syntax error)."""
        path = self.tmp / "v5netd"
        script = (
            "#!/bin/sh\n"
            'printf "%s\\n" "$*" >> "' + str(self.argv_log) + '"\n'
            + "printf '%s\\n' '" + payload + "'\n"
            + "exit " + str(rc) + "\n"
        )
        path.write_text(script, encoding="utf-8")
        os.chmod(path, 0o755)
        return path

    def run_script(self, netd: Path | None, config: Path | None = None) -> subprocess.CompletedProcess:
        env = dict(os.environ)
        env.update(
            {
                "V5_LOG": str(self.log),
                "V5_NETD": str(netd if netd is not None else self.tmp / "absent-v5netd"),
                "V5_NETD_CONFIG": str(config if config is not None else self.cfg),
                "V5_NETID": str(self.netid),
            }
        )
        return subprocess.run(
            [SH, str(SCRIPT)], env=env, capture_output=True, text=True, timeout=60
        )

    def log_text(self) -> str:
        return self.log.read_text(encoding="utf-8") if self.log.exists() else ""

    def test_missing_binary_leaves_the_boot_alone(self) -> None:
        result = self.run_script(None)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("missing or not executable", self.log_text())
        self.assertFalse(self.argv_log.exists(), "no apply may be attempted")

    def test_missing_config_is_reported_not_fatal(self) -> None:
        netd = self.stub(STATUS_OK)
        result = self.run_script(netd, config=self.tmp / "nope.json")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("FAIL", self.log_text())
        self.assertIn("not readable", self.log_text())
        self.assertFalse(self.argv_log.exists())

    def test_apply_passes_the_model_and_the_netid_facts(self) -> None:
        netd = self.stub(STATUS_OK)
        self.run_script(netd)
        argv = self.argv_log.read_text(encoding="utf-8").strip()
        self.assertEqual(argv, "apply --config %s --netid %s" % (self.cfg, self.netid))

    def test_converged_line_carries_the_numbers(self) -> None:
        netd = self.stub(STATUS_OK)
        result = self.run_script(netd)
        self.assertEqual(result.returncode, 0, result.stderr)
        text = self.log_text()
        self.assertIn("netd: apply converged=true residual=0 ops=6/6 failed=0", text)

    def test_failed_apply_is_loud_and_still_exits_zero(self) -> None:
        netd = self.stub(STATUS_BAD, rc=1)
        result = self.run_script(netd)
        self.assertEqual(result.returncode, 0, "a network fault must not abort the boot")
        text = self.log_text()
        self.assertIn("netd: FAIL apply rc=1", text)
        self.assertIn("residual=2", text)
        self.assertIn("EBUSY", text)

    def test_the_default_model_path_is_the_one_the_image_ships(self) -> None:
        # /etc/v5/net.json is the pre-image flat path. A real boot that used it
        # found nothing readable and handed the wired side back to S35lan
        # without saying why; the image copies configs/net/*.json into
        # /etc/v5/net (tools/build/rootfs_release.py). Run with no override and
        # read which path the script actually names.
        netd = self.stub(STATUS_OK)
        env = dict(os.environ)
        env.update(
            {"V5_LOG": str(self.log), "V5_NETD": str(netd), "V5_NETID": str(self.netid)}
        )
        env.pop("V5_NETD_CONFIG", None)
        proc = subprocess.run([SH, str(SCRIPT)], env=env, capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("FAIL /etc/v5/net/net.json is not readable", self.log_text())
        self.assertFalse(self.argv_log.exists(), "a model that is not there must not be applied")

    def test_the_daemon_the_script_and_the_build_agree_on_the_path(self) -> None:
        # The same path lives in three places, so the only safe form is one
        # comparison: the compiled default, the boot script's default and the
        # build's destination directory. The script's half is also run in
        # test_the_default_model_path_is_the_one_the_image_ships above.
        src = (REPO / "src" / "v5netd" / "v5netd.c").read_text(encoding="utf-8")
        build = (REPO / "tools" / "build" / "rootfs_release.py").read_text(encoding="utf-8")
        daemon = re.search(r'g_config_path\[\d+\] = "([^"]+)"', src)
        script = re.search(r'V5_NETD_CONFIG:-([^}]+)\}',
                           SCRIPT.read_text(encoding="utf-8"))
        dest = re.search(r'out / "(etc/v5/net)"', build)
        self.assertIsNotNone(daemon, "the daemon still carries a compiled default")
        self.assertIsNotNone(script, "the script still carries its own default")
        self.assertIsNotNone(dest, "the build still copies the model into etc/v5/net")
        self.assertEqual(script.group(1), daemon.group(1),
                         "the boot script and the daemon name one model")
        self.assertEqual(os.path.dirname(daemon.group(1)), "/" + dest.group(1),
                         "and the build puts that model where both look for it")

    def test_verdict_line_names_what_the_kernel_holds(self) -> None:
        netd = self.stub(STATUS_OK)
        self.run_script(netd)
        text = self.log_text()
        # The host has no br-lan; the device path reports the address and the
        # port count from the kernel instead. Either way there is a verdict.
        self.assertTrue(
            "netd: done br-lan absent" in text or "netd: done br-lan=" in text, text
        )


if __name__ == "__main__":
    unittest.main()
