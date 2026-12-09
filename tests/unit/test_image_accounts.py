"""The image's account files are the tree's: passwd, shadow and group.

The layered image starts from the base image and takes a tracked file only
when the build names it (rootfs_release.overlay_files). passwd and shadow
were named there and group was not, so the plugin account's group (ADR-0054)
never reached the box: on alpha.43.dev.7 `id v5plug` printed `gid=940` with no
name, and the image's /etc/group was the base image's two lines (found
2026-12-05, on the first on-box drill that read the group).

The tests run the overlay into a venue of their own and read what it
installed there; the host's own account files are never asked.
"""
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
ACCOUNT_FILES = {"passwd": 0o644, "shadow": 0o600, "group": 0o644}


def groups_of(text):
    """{name: gid} for every line, the way libc's getgrnam reads one:
    name, password, gid - and the members after, which do not matter here."""
    out = {}
    for line in text.splitlines():
        fields = line.split(":")
        if len(fields) >= 3 and fields[2].isdigit():
            out[fields[0]] = int(fields[2])
    return out


def users_of(text):
    """[(name, uid, gid)] for every account libc's getpwnam answers."""
    out = []
    for line in text.splitlines():
        fields = line.split(":")
        if len(fields) >= 4 and fields[2].isdigit() and fields[3].isdigit():
            out.append((fields[0], int(fields[2]), int(fields[3])))
    return out


class AccountsInstalledTest(unittest.TestCase):
    def setUp(self):
        sys.path.insert(0, str(REPO / "tools" / "build"))
        import rootfs_release as rr

        self.calls = []
        real = rr.copy_file

        def spy(src, dst, mode=None):
            self.calls.append((Path(src), Path(dst), mode))
            return real(src, dst, mode)

        self._tmp = tempfile.TemporaryDirectory()
        self.out = Path(self._tmp.name) / "image"
        rr.copy_file = spy
        try:
            rr.overlay_files(self.out, REPO)
        finally:
            rr.copy_file = real

    def tearDown(self):
        self._tmp.cleanup()

    def test_the_layered_build_installs_the_three_account_files(self):
        for name, mode in ACCOUNT_FILES.items():
            self.assertIn((REPO / "rootfs/etc" / name, self.out / "etc" / name, mode),
                          self.calls, "%s was not installed, or not as %o" % (name, mode))
            self.assertEqual((self.out / "etc" / name).read_bytes(),
                             (REPO / "rootfs/etc" / name).read_bytes(), name)

    def test_every_primary_group_the_accounts_name_resolves_in_the_installed_files(self):
        """A uid's group is a line of the installed group file. An account
        whose gid nobody names is what dev.7 shipped: `ls -l` showed a
        number, and the drill read an empty string for the plugin's gid."""
        installed = self.out / "etc"
        for name in ACCOUNT_FILES:
            self.assertTrue((installed / name).is_file(),
                            "the image installed no /etc/%s" % name)
        groups = groups_of((installed / "group").read_text(encoding="utf-8"))
        users = users_of((installed / "passwd").read_text(encoding="utf-8"))
        named = {gid for gid in groups.values()}
        for user, _, gid in users:
            self.assertIn(gid, named, "account %s: gid %d has no line in /etc/group"
                         % (user, gid))
        # The plugin account is one account, and its group carries its own
        # name and its own number: the sandbox enters both before it execs.
        plugin = [user for user in users if user[0] == "v5plug"]
        self.assertEqual(len(plugin), 1, "one account is named v5plug")
        self.assertEqual(groups.get("v5plug"), plugin[0][2],
                         "the group v5plug and the account v5plug disagree on the gid")


if __name__ == "__main__":
    unittest.main()
