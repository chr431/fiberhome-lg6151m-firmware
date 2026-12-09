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

# Every tracked file in these directories is run by its own path: the box's rc
# scripts, its init scripts, its /usr/sbin tools, and the update kernel's /init.
EXECUTABLE_DIRS = ("rootfs/etc/rc.d/", "rootfs/etc/init.d/", "rootfs/usr/sbin/")
EXECUTABLE_FILES = ("configs/update/update-init.sh",)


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

    @staticmethod
    def runs_by_path(path):
        return path.startswith(EXECUTABLE_DIRS) or path in EXECUTABLE_FILES

    def test_a_script_that_runs_by_path_is_executable_in_git(self):
        wrong = sorted(path for path, mode in self.modes.items()
                       if self.runs_by_path(path) and not mode & 0o111)
        self.assertEqual(wrong, [], "these run by path but are stored 100644")

    def test_the_four_directories_are_not_empty(self):
        # A rename that moved these scripts elsewhere would leave the test above
        # judging an empty set and calling it a pass.
        covered = [p for p in self.modes if self.runs_by_path(p)]
        self.assertGreaterEqual(len(covered), 19, covered)


if __name__ == "__main__":
    unittest.main()
