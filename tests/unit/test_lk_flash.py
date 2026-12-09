import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import lk_flash  # noqa: E402

MD5 = "c" * 32
SHA = "a" * 64
BOOT = "f89eae670874bda9d332dcdc77410b0d1c648b354d9a92eacda9e581201f69d8"


class LKFlashTests(unittest.TestCase):
    def test_selftest(self):
        self.assertEqual(lk_flash.selftest(), 0)

    def test_part_names(self):
        self.assertEqual(lk_flash.part_name("p25"), "p25")
        self.assertEqual(lk_flash.part_name("/dev/mmcblk0p26"), "p26")
        self.assertEqual(lk_flash.part_name("p38"), "p38")
        self.assertEqual(lk_flash.part_name("/dev/mmcblk0p39"), "p39")
        for bad in ["p1", "p23", "p36", "p46", "mmcblk0", "p0", "p99"]:
            with self.assertRaises(ValueError):
                lk_flash.part_name(bad)

    def test_source_must_be_under_data(self):
        with self.assertRaises(ValueError):
            lk_flash.check_dev_path("/tmp/boot.img")
        with self.assertRaises(ValueError):
            lk_flash.check_dev_path("/data/../../etc/passwd")

    def test_plan_gates_before_bootctrl(self):
        plan = lk_flash.build_plan({"p25": "/data/boot.img"}, {"p25": {"sha256": BOOT}},
                                   "a", True, "t")
        write = plan.index("dd if=\"$S\"")
        boot = plan.index("seek=2060")
        self.assertLess(write, boot, "bootctrl must be written after the image")
        self.assertIn("cmp -s - /mnt/bc", plan)

    def test_rootfs_written_before_boot_image(self):
        plan = lk_flash.build_plan({"p25": "/data/b.img", "p26": "/data/r.squashfs"},
                                   {"p25": {"md5": MD5}, "p26": {"md5": MD5}}, None, False, "t")
        self.assertLess(plan.index("mmcblk0p26"), plan.index("mmcblk0p25"))

    def test_gate_never_depends_on_dev_null(self):
        # A failed ">/dev/null" redirection cancels the && chain and skipped the
        # hash gate on 2026-11-10; the plan must not contain one at all.
        plan = lk_flash.build_plan({"p25": "/data/b.img"}, {"p25": {"md5": MD5}}, None, False, "t")
        self.assertNotIn("/dev/null", plan)
        self.assertIn('[ "$CK" -gt 0 ]', plan)
        # The vendor raw shell has no "command" builtin: the probe runs the tool on
        # a tiny file that always exists (observed 2026-11-11, p25 write refused).
        self.assertIn('T=$(md5sum /proc/uptime', plan)
        self.assertNotIn("command -v", plan)

    def test_plan_requires_a_sum(self):
        with self.assertRaises(ValueError):
            lk_flash.build_plan({"p25": "/data/boot.img"}, {}, None, False, "t")

    def test_plan_size_gate_and_no_raw_device(self):
        plan = lk_flash.build_plan({"p26": "/data/r.squashfs"}, {"p26": {"md5": MD5}},
                                   None, False, "t")
        self.assertIn('"$FS" -le "$SZ"', plan)
        self.assertNotIn('"$FS" = "$SZ"', plan, "only p25 may require an exact size")
        self.assertNotIn("/dev/mmcblk0p", plan)
        self.assertNotIn("/dev/mmcblk0 ", plan)

    def test_reboot_only_on_request(self):
        quiet = lk_flash.build_plan({"p25": "/data/b.img"}, {"p25": {"md5": MD5}}, None, False, "t")
        loud = lk_flash.build_plan({"p25": "/data/b.img"}, {"p25": {"md5": MD5}}, None, True, "t")
        self.assertNotIn("reboot", quiet)
        self.assertIn("reboot -f", loud)

    def test_parse_sum(self):
        self.assertEqual(lk_flash.parse_sum("p25=sha256:" + SHA), ("p25", "sha256", SHA))
        self.assertEqual(lk_flash.parse_sum("p39=sha256:" + SHA), ("p39", "sha256", SHA))
        with self.assertRaises(ValueError):
            lk_flash.parse_sum("p25=sha1:" + "a" * 40)

    def test_slot_b_plan_writes_p39_before_p38_and_selects_b(self):
        plan = lk_flash.build_plan({"p38": "/data/boot.img", "p39": "/data/r.squashfs"},
                                   {"p38": {"sha256": BOOT}, "p39": {"sha256": SHA}},
                                   "b", False, "t")
        self.assertLess(plan.index("mmcblk0p39"), plan.index("mmcblk0p38"))
        self.assertIn('p38 must be exactly $SZ bytes', plan)
        self.assertIn('head -c $FS /mnt/np39', plan)
        self.assertNotIn('head -c $FS /mnt/np38', plan)
        self.assertIn("\\016\\000\\001\\000\\000\\017\\000\\001\\000\\000", plan)
        with self.assertRaises(ValueError):
            lk_flash.build_plan({"p38": "/data/boot.img"}, {"p38": {"sha256": BOOT}}, "a", False, "t")
        with self.assertRaises(ValueError):
            lk_flash.build_plan({"p25": "/data/boot.img"}, {"p25": {"sha256": BOOT}}, "b", False, "t")


class LKFlashSkipIfMatchTests(unittest.TestCase):
    """--skip-if-match pre-reads with the verify reader; a skip is the proof."""

    def _plan(self):
        return lk_flash.build_plan(
            {"p25": "/data/boot.img", "p26": "/data/r.squashfs"},
            {"p25": {"sha256": BOOT}, "p26": {"sha256": SHA}},
            None, False, "t", skip_if_match=frozenset(("p25", "p26")))

    def test_pre_read_precedes_the_dd_and_skips_per_partition(self):
        plan = self._plan()
        self.assertIn('if [ "$SK_N" -gt 0 ] && [ "$SK_OK" = "$SK_N" ]; then', plan)
        self.assertIn("p25 skip already-matching", plan)
        self.assertIn("p26 skip already-matching", plan)
        for part in ("p25", "p26"):
            block = plan.index("== %s ==" % part)
            pre = plan.index("SK_N=0; SK_OK=0", block)
            dd = plan.index('dd if="$S" of=/mnt/n%s' % part, block)
            self.assertLess(pre, dd, "%s pre-read must come before its dd" % part)

    def test_a_skip_plan_keeps_the_write_gates(self):
        # The skip branch must degrade, not bypass: a digest that differs, or a
        # hash tool that never answered, takes the normal write path and its
        # CK refusal unchanged.
        plan = self._plan()
        self.assertIn("no hash tool available", plan)
        self.assertIn('gate "p25 sha256 mismatch"', plan)
        self.assertIn('VERIFIED="$VERIFIED p25"', plan)
        self.assertIn('VERIFIED="$VERIFIED p26"', plan)

    def test_skip_needs_every_supplied_digest_matched(self):
        # SK_N counts the probes that ran, SK_OK the matches: with two --sum
        # digests both must have been checked and matched before a skip.
        plan = lk_flash.build_plan(
            {"p26": "/data/r.squashfs"}, {"p26": {"md5": MD5, "sha256": SHA}},
            None, False, "t", skip_if_match=frozenset(("p26",)))
        self.assertEqual(plan.count("SK_OK=$((SK_OK+1))"), 2)
        self.assertIn('[ "$SK_OK" = "$SK_N" ]', plan)

    def test_p25_is_still_written_last_with_skips(self):
        # Skipping is not reordering: p25 remains the final partition touched.
        plan = self._plan()
        self.assertLess(plan.index("mmcblk0p26"), plan.index("mmcblk0p25"))


if __name__ == "__main__":
    unittest.main()
