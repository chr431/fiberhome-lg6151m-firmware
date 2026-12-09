"""S40ssh publishes the port it will serve, for the probes that must find dropbear.

The operator can move the SSH port (`/data/v5/etc/ssh.conf`, `port=`), and
S40ssh honours it. Two probes did not: v5wdog's liveness probe and v5probe's
banner probe were fixed to 22, so a box on another port answered SSH where
nobody looked, read `ssh.banner` down, restarted dropbear for it, and was
reset by v5wdog three minutes into every boot (ADR-0050 audit, 2026-12-02,
finding 5). S40ssh is the one owner of the port; what it decides it writes to
`$RUN/ssh.port`, and the probes read that.

S40ssh cannot run whole on a workstation (it starts dropbear), so what runs
here is its own decision and publication: the statements from the defaults to
the line that publishes, sliced from the script by anchor and executed under
`sh` with the venue's paths in the script's own V5_* overrides.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _sh_structure import statements, with_head, with_words  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc" / "rc.d" / "S40ssh"
SH = shutil.which("sh")


def published_fragment(script: str) -> str:
    """The statements from `PORT=22` through the line that writes ssh.port."""
    steps = statements(script)
    first = with_head(steps, "PORT=22")
    last = with_words(steps, "ssh.port")
    lines = script.splitlines()
    return "\n".join(lines[first.line - 1:last.line]) + "\n"


@unittest.skipIf(SH is None, "no POSIX sh available")
class S40sshPortTest(unittest.TestCase):
    def setUp(self):
        self.script = SCRIPT.read_text(encoding="utf-8")
        self.base = Path(tempfile.mkdtemp(prefix="v5-s40ssh-"))
        self.addCleanup(shutil.rmtree, self.base, True)
        self.run_dir = self.base / "run"
        self.conf = self.base / "ssh.conf"

    def serve(self, conf: str | None) -> str:
        """Run the decision with the given ssh.conf (none when None); the port published."""
        if conf is None:
            text = "set -u\nLOG=/dev/null\nlog() { :; }\n" + published_fragment(self.script)
        else:
            self.conf.write_text(conf, encoding="utf-8", newline="\n")
            text = "set -u\nLOG=/dev/null\nlog() { :; }\n" + published_fragment(self.script)
        env = {"PATH": "/usr/bin:/bin", "V5_RUN": str(self.run_dir),
               "V5_SSH_CONF": str(self.conf) if conf is not None else str(self.base / "absent")}
        done = subprocess.run([SH, "-c", text], capture_output=True, text=True, env=env, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        return (self.run_dir / "ssh.port").read_text(encoding="utf-8").strip()

    def test_no_conf_publishes_the_default(self):
        self.assertEqual(self.serve(None), "22")

    def test_a_configured_port_is_published(self):
        self.assertEqual(self.serve("# ssh\nport=2222\nwait=10\n"), "2222")

    def test_a_port_that_is_not_a_number_publishes_the_default(self):
        self.assertEqual(self.serve("port=dropbear\n"), "22")

    def test_the_publication_precedes_the_binary_lookup(self):
        """Every path below the defaults - no address, no binary, dropbear
        already up - must leave the published port behind: the probes read it
        whatever S40ssh decides afterwards."""
        steps = statements(self.script)
        self.assertLess(with_words(steps, "ssh.port").line,
                        with_words(steps, "DBIN=/usr/sbin/dropbear").line)


if __name__ == "__main__":
    unittest.main()
