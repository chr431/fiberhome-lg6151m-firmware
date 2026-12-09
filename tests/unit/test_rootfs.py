import os
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import rootfs  # noqa: E402


class RootfsTests(unittest.TestCase):
    def test_applet_list(self):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "applets"
            p.write_text("\n".join(f"applet{i}" for i in range(401)) + "\n", encoding="utf-8")
            applets = rootfs.read_applets(p)
            self.assertEqual(len(applets), 401)
            self.assertEqual(applets, sorted(applets))

    def test_applet_path_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "applets"
            p.write_text("\n".join([f"a{i}" for i in range(400)] + ["../bad"]), encoding="utf-8")
            with self.assertRaises(ValueError):
                rootfs.read_applets(p)

    def test_kernel_init_shims_hand_pid_one_to_an_absolute_binary(self):
        """The kernel's init= names /init (lab DTB) or /etc/preinit (stock DTB).

        Whichever it names, that file is PID 1 before anything else exists: it
        has to hand over with an exec to an absolute path (PID 1 has no PATH
        and gets no second chance), stay executable in the image (the
        checkout's mode is restored by tools/build/rootfs.py), and hold no
        second command.
        """
        for rel in ("init", "etc/preinit"):
            with self.subTest(rel=rel):
                path = ROOT / "rootfs" / rel
                self.assertTrue(path.is_file(), rel)
                self.assertTrue(path.stat().st_mode & 0o111,
                                "%s must be executable in the image" % rel)
                commands = [line.split() for line in
                            path.read_text(encoding="utf-8").splitlines()
                            if line.strip() and not line.lstrip().startswith("#")]
                self.assertEqual(len(commands), 1,
                                 "%s runs one command: %r" % (rel, commands))
                self.assertLessEqual({commands[0][0]}, {"exec"},
                                     "%s must hand PID 1 over, not fork: %r"
                                     % (rel, commands[0]))
                self.assertEqual(len(commands[0]), 2,
                                 "%s takes no argument it cannot see: %r"
                                 % (rel, commands[0]))
                self.assertTrue(os.path.isabs(commands[0][1]),
                                "%s names an absolute binary: %r"
                                % (rel, commands[0]))

    def test_short_list_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "applets"
            p.write_text("ash\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                rootfs.read_applets(p)


if __name__ == "__main__":
    unittest.main()
