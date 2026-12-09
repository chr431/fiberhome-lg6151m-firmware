"""install.sh stages exactly one start path (inittab XOR rc.d).

install.sh lives in the untracked work directory (_local/work/p2-core/), so
this is the nightly tier's, on a workstation that has it; CI never runs it,
and tests/TESTS.tsv names the need (local-install) instead of a skip at run
time. tests/unit/p2_install_check.sh is the check.
"""
import subprocess
import unittest

from _p2_host import ROOT


class InstallStagesTest(unittest.TestCase):
    def test_one_start_mode(self):
        done = subprocess.run(["bash", "tests/unit/p2_install_check.sh"], cwd=str(ROOT),
                              capture_output=True, text=True, encoding="utf-8", errors="replace")
        output = (done.stdout or "") + (done.stderr or "")
        if done.returncode == 77 or "SKIP install.sh absent" in output:
            self.skipTest("install.sh work artifact is not present")
        self.assertEqual(done.returncode, 0, output[-4000:])
        for line in ("MODE-INITTAB ok", "MODE-RCD ok", "MODE-FAILCLOSED ok", "MODE-IDEMPOTENT ok"):
            self.assertIn(line, output)


if __name__ == "__main__":
    unittest.main()
