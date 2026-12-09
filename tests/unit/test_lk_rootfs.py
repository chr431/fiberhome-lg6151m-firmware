import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import lk_rootfs  # noqa: E402


class LKRootfsTests(unittest.TestCase):
    def test_selftest(self):
        self.assertEqual(lk_rootfs.selftest(), 0)

    def test_only_p26(self):
        self.assertEqual(lk_rootfs.safe_target("/dev/mmcblk0p26"), "/dev/mmcblk0p26")
        for bad in ["/dev/mmcblk0p25", "/dev/mmcblk0p39", "/dev/mmcblk0"]:
            with self.assertRaises(ValueError):
                lk_rootfs.safe_target(bad)

    def test_backup_path(self):
        good = "/data/v5/rollback/rootfs_a.bin"
        self.assertEqual(lk_rootfs.safe_backup(good), good)
        for bad in ["/tmp/rootfs.bin", "/data/v5/rollback/../x", "/data/v5/rollback/"]:
            with self.assertRaises(ValueError):
                lk_rootfs.safe_backup(bad)

    def test_commands(self):
        self.assertIn("count=1", lk_rootfs.corrupt_command("/dev/mmcblk0p26"))
        cmd = lk_rootfs.restore_command("/dev/mmcblk0p26", "/data/v5/rollback/x.bin")
        self.assertIn("of=/dev/mmcblk0p26", cmd)
        self.assertNotIn("p39", cmd)

    def test_parse_hash(self):
        text = "ba6da0b4f43dd1919240b83def2b833b24417d7e5640c410eb93b9a6e69b0c5b  x\n"
        self.assertEqual(lk_rootfs.parse_hash(text), text.split()[0])
        self.assertIsNone(lk_rootfs.parse_hash("not a hash"))

    def test_a_marker_must_be_its_own_line(self):
        # The gate asks for "<MARKER>_0" exactly. The raw shell echoes the
        # command line, so "echo PW_$?" itself must not pass, and a previous
        # check's marker still in the buffer must not pass this check.
        text = "~ # grep -q '^toor:' /mnt/p26mnt/etc/passwd; echo PW_$?\r\nPW_0\r\n~ # "
        self.assertTrue(lk_rootfs.marker_ok(text, "PW"))
        self.assertFalse(lk_rootfs.marker_ok("~ # echo PW_$?\r\n", "PW"))
        stale = "RCS_0\r\nPW_1\r\n"
        self.assertTrue(lk_rootfs.marker_ok(stale, "RCS"))
        self.assertFalse(lk_rootfs.marker_ok(stale, "PW"))
        self.assertFalse(lk_rootfs.marker_ok("PW_00\r\n", "PW"))
        self.assertFalse(lk_rootfs.marker_ok("PW_0 trailing\r\n", "PW"))


if __name__ == "__main__":
    unittest.main()
