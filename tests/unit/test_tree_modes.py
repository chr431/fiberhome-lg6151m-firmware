import pytest

pytestmark = pytest.mark.needs('git')

# A script that runs by its own path needs its exec bit in *git*, not on the
# disk that added it: Windows cannot record one, so a file added there is stored
# 100644 and a Linux clone - CI, or anyone's checkout - gets EACCES/126 when it
# runs it. That is how `make check` failed on a Linux clone on 2026-11-20:
# twenty assertions across test_v5update_script, test_update_init_script and
# test_deploy, every one of them `Permission denied` on
# rootfs/usr/sbin/v5update and configs/update/update-init.sh, while the same
# gate was green on the workstation.
#
# The index is what a clone gets, so the index is what this reads
# (`git ls-files -s`), not the working tree.
import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

# What runs by its own path is what OpenWrt installs out of a feed's `files/`
# tree into the rootfs - an init script, a /usr/sbin tool, a uci-defaults
# hook, a CGI - and the base tree's own scripts. A shebang is what says a
# file is one of them: `etc/config/*` (UCI) and a sourced `lib/preinit/*`
# hook are not, and both are stored 100644 on purpose.
INSTALLED_ROOTS = ("openwrt/feed/", "openwrt/target/base-files/")


class IndexModes(unittest.TestCase):
    def setUp(self):
        git = shutil.which("git")
        if not git or not (ROOT / ".git").exists():
            self.skipTest("no git checkout to read the index from")
        out = subprocess.run([git, "-C", str(ROOT), "ls-files", "-s"],
                             check=True, capture_output=True, text=True).stdout
        self.modes = {}
        for line in out.splitlines():
            mode, _, _, path = line.split(maxsplit=3)
            self.modes[path] = int(mode, 8)

    def runs_by_path(self, path):
        """Installed into the rootfs and carrying a shebang: run by its path."""
        if not path.startswith(INSTALLED_ROOTS):
            return False
        try:
            with (ROOT / path).open("rb") as handle:
                return handle.read(2) == b"#!"
        except OSError:
            return False

    def test_a_script_that_runs_by_path_is_executable_in_git(self):
        wrong = sorted(path for path, mode in self.modes.items()
                       if self.runs_by_path(path) and not mode & 0o111)
        self.assertEqual(wrong, [], "these run by path but are stored 100644")

    def test_the_installed_scripts_are_still_found(self):
        # A rename that moved these scripts elsewhere would leave the test above
        # judging an empty set and calling it a pass.
        covered = [path for path in self.modes if self.runs_by_path(path)]
        self.assertTrue(covered, "no installed script carries a shebang")


if __name__ == "__main__":
    unittest.main()
