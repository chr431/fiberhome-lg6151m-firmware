"""configs/update/update-init.sh - phase 2, executed for real on the host.

The /init of the update kernel runs with nothing mounted, so these tests
execute it under the host POSIX sh against the _update_harness venue and
judge exactly what ADR-0025 promises: targets re-verified before any write,
p26 before p25 (the commit point), both verified by read-back, TRY_A
cleared with S98v5boot's own ten bytes, the job marked done, and every
failure path putting a known-good pair back instead of rebooting into a
hole.
"""
from __future__ import annotations

import unittest

import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _update_harness import (ROOT, UPDATE_INIT, UpdateScriptTests, find_sh,
                             msys_path, run_sh, sha256_file)

SH = find_sh()
CLEAR = "0f000100000e00010000"


def bootctrl_hex(part) -> str:
    blob = part.read_bytes()
    return "".join("%02x" % b for b in blob[2060:2070])


class UpdateInitTextContract(unittest.TestCase):
    """What the venue cannot see, because a read leaves no trace in it."""

    def setUp(self):
        self.text = (ROOT / "configs/update/update-init.sh").read_text(encoding="utf-8")

    def test_the_two_boot_time_writers_clear_try_a_at_p1_2061(self):
        # update-init.sh still writes slot A's 10 bytes (until Phase 2 retires
        # it); S98v5boot (ADR-0050) clears only the active slot's TRY byte at
        # offset 2061 (slot A) / 2066 (slot B) with 0x00.
        s98 = (ROOT / "rootfs/etc/rc.d/S98v5boot").read_text(encoding="utf-8")
        self.assertIn("CLEAR=0f000100000e00010000", self.text)  # v5t: text-ok legacy phase-2 writer until Stage 3
        self.assertIn("TRY_OFFSET=2061", s98)  # v5t: text-ok slot-A TRY byte offset (ADR-0050)
        self.assertIn("TRY_OFFSET=2066", s98)  # v5t: text-ok slot-B TRY byte offset (ADR-0050)

    def test_it_mounts_data_before_reading_the_job(self):
        # With no job visible, a /init that read the job first would reboot
        # with nothing applied - a dead end, which is what ADR-0025 forbids.
        self.assertLess(self.text.index("mount -t ext4"),  # v5t: text-ok a read leaves no trace in the venue
                        self.text.index("PENDING=$UPD/pending"))


class UpdateInitExecution(UpdateScriptTests):
    def setUp(self):
        super().setUp()
        self.p25 = self.mk_part("mmcblk0p25", 33554432, b"\x11")
        self.p26 = self.mk_part("mmcblk0p26", 128 * 1024 * 1024, b"\x22")
        self.p1 = self.mk_part("mmcblk0p1", 4096, b"\x00")
        # a stale TRY_A, exactly what LK leaves behind after three failed boots
        blob = bytearray(self.p1.read_bytes())
        blob[2061] = 0x03
        self.p1.write_bytes(bytes(blob))

    def run_init(self, **env):
        return run_sh(UPDATE_INIT, [], self.env_for(**env), self.stubs)

    def stage_job(self, mode="apply", version="5.0.0-alpha.32.dev.1",
                  corrupt_rootfs=False):
        """A bundle + pending job exactly as phase 1 leaves them."""
        self.bundle_tar = self.make_bundle(version)
        upd = self.data / "v5/update"
        # make_bundle staged at bundle-src; /init expects it at $UPD/bundle
        import shutil
        shutil.rmtree(upd / "bundle", ignore_errors=True)
        shutil.copytree(self.venue / "bundle-src", upd / "bundle")
        boot = (upd / "bundle/boot.img").read_bytes()
        kernel = (upd / "bundle/boot-update.img").read_bytes()
        rootfs = (upd / "bundle/rootfs.squashfs").read_bytes()
        # the hashes phase 1 recorded, i.e. of the artifact it verified;
        # a corruption lands after them so phase 2 catches the difference
        good_rootfs = sha256_file(upd / "bundle/rootfs.squashfs")
        if corrupt_rootfs:
            blob = bytearray((upd / "bundle/rootfs.squashfs").read_bytes())
            blob[-1] ^= 0xFF
            (upd / "bundle/rootfs.squashfs").write_bytes(bytes(blob))
        # the pre-update pair on the partitions: a shaped running rootfs
        from _update_harness import fake_rootfs
        fake_rootfs(self.p26, b"running-rootfs")
        old25 = sha256_file(self.p25)
        rb = self.data / "v5/rollback"
        (rb / "p25.bin").write_bytes(self.p25.read_bytes())
        (rb / "p26.bin").write_bytes(self.p26.read_bytes()[:8192])
        old26 = sha256_file(rb / "p26.bin")
        if mode == "apply":
            new_boot, new_rootfs = boot, rootfs
            nbsha, nrsha = sha256_file(upd / "bundle/boot.img"), good_rootfs
        else:
            new_boot, new_rootfs = (rb / "p25.bin").read_bytes(), (rb / "p26.bin").read_bytes()
            nbsha, nrsha = old25, old26
        pending = [
            "mode=%s" % mode,
            "version=%s" % (version if mode == "apply" else "unknown"),
            "new_boot_size=%d" % len(new_boot),
            "new_boot_sha256=%s" % nbsha,
            "new_rootfs_size=%d" % len(new_rootfs),
            "new_rootfs_sha256=%s" % nrsha,
            "old_boot_sha256=%s" % old25,
            "old_rootfs_size=8192",
            "old_rootfs_sha256=%s" % old26,
            "phase=staged",
        ]
        (upd / "pending").write_text("\n".join(pending) + "\n",
                                     encoding="utf-8", newline="\n")
        return upd

    def test_apply_writes_both_partitions_and_marks_the_job_done(self):
        upd = self.stage_job()
        boot = (upd / "bundle/boot.img").read_bytes()
        rootfs = (upd / "bundle/rootfs.squashfs").read_bytes()
        result = self.run_init()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.p26.read_bytes()[:len(rootfs)], rootfs)
        self.assertEqual(self.p25.read_bytes()[:len(boot)], boot)
        # the job is done and TRY_A is cleared with S98v5boot's bytes
        self.assertIn("phase=done", (upd / "pending").read_text(encoding="utf-8"))
        self.assertEqual(bootctrl_hex(self.p1), CLEAR)
        self.assertIn("reboot", self.events())

    def test_corrupt_staged_rootfs_restores_the_backup_pair(self):
        upd = self.stage_job(corrupt_rootfs=True)
        old25 = (self.data / "v5/rollback/p25.bin").read_bytes()
        old26 = (self.data / "v5/rollback/p26.bin").read_bytes()
        result = self.run_init()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.p25.read_bytes()[:len(old25)], old25)
        self.assertEqual(self.p26.read_bytes()[:len(old26)], old26)
        # a failed job is not marked done: phase 1's status still shows it staged
        self.assertIn("phase=staged", (upd / "pending").read_text(encoding="utf-8"))
        self.assertIn("reboot", self.events())

    def test_rollback_mode_restores_the_backup_pair(self):
        upd = self.stage_job(mode="rollback")
        old25 = (self.data / "v5/rollback/p25.bin").read_bytes()
        old26 = (self.data / "v5/rollback/p26.bin").read_bytes()
        result = self.run_init()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.p25.read_bytes()[:len(old25)], old25)
        self.assertEqual(self.p26.read_bytes()[:len(old26)], old26)
        self.assertIn("phase=done", (upd / "pending").read_text(encoding="utf-8"))
        self.assertEqual(bootctrl_hex(self.p1), CLEAR)

    def test_no_pending_job_still_clears_try_a(self):
        (self.data / "v5/update/pending").unlink(missing_ok=True)
        result = self.run_init()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(bootctrl_hex(self.p1), CLEAR)
        self.assertIn("nothing to apply", result.stdout + result.stderr)

    def test_a_reboot_into_phase_2_is_idempotent(self):
        upd = self.stage_job()
        boot = (upd / "bundle/boot.img").read_bytes()
        rootfs = (upd / "bundle/rootfs.squashfs").read_bytes()
        # "power loss" after p26 was written: p26 new, p25 still the old bytes
        self.p26.write_bytes(rootfs + self.p26.read_bytes()[len(rootfs):])
        result = self.run_init()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.p26.read_bytes()[:len(rootfs)], rootfs)
        self.assertEqual(self.p25.read_bytes()[:len(boot)], boot)
        self.assertIn("phase=done", (upd / "pending").read_text(encoding="utf-8"))
        # p26 already held the rootfs, so that write was skipped, not redone
        self.assertIn("skipping the write", result.stdout)

    # -- what the writes themselves say (the harness records every dd) ----

    def test_p26_is_written_before_p25_the_commit_point(self):
        # ADR-0025: the commit point is the p25 write, so the longer window -
        # the one a retry after a power loss heals - lies before it.
        self.stage_job()
        result = self.run_init()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        targets = [write.split()[0] for write in self.dd_writes()]
        self.assertLess(targets.index("of=mmcblk0p26"), targets.index("of=mmcblk0p25"),
                        "the order of the writes was %s" % targets)

    def test_every_write_targets_a_partition_and_bootctrl_only_its_ten_bytes(self):
        # AGENTS.md invariant 2: bootctrl only through /dev/mmcblk0p1 at
        # offset 2060, never the raw device - where offset 2061 is GPT.
        self.stage_job()
        before = self.p1.read_bytes()
        result = self.run_init()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        writes = self.dd_writes()
        self.assertTrue(writes, "nothing was written")
        for write in writes:
            self.assertIn(write.split()[0], ("of=mmcblk0p26", "of=mmcblk0p25", "of=mmcblk0p1"), write)
        bootctrl = [write for write in writes if write.startswith("of=mmcblk0p1 ")]
        self.assertEqual(len(bootctrl), 1, "bootctrl is written once: %s" % writes)
        self.assertIn("seek=2060", bootctrl[0])
        # and only the ten bytes from there: the rest of the partition, the
        # GPT at 2061 included, is what it was
        after = self.p1.read_bytes()
        self.assertEqual(after[:2060], before[:2060])
        self.assertEqual(after[2070:], before[2070:])

    def test_the_job_is_marked_done_before_try_a_is_cleared(self):
        # ADR-0014: a cleared TRY_A with a job still open is a boot that
        # counts as good while the pair is uncommitted. The harness copies
        # the job file into its record at the moment of the bootctrl write.
        self.stage_job()
        result = self.run_init()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("phase=done", self.bootctrl_write_job(),
                      "the job when TRY_A was cleared: %r" % self.bootctrl_write_job())

    def test_the_hasher_tool_is_believed_and_its_absence_survived(self):
        # /init carries its own copy of hash_extent (it runs before any
        # rootfs): a tool that answers is judged, never second-guessed by a
        # fallback, and a kernel without the tool is only slower (2026-11-20).
        wrong = self.stubs / "sha-wrong"
        wrong.write_text("#!/bin/sh\nprintf '%064d\\n' 0\n", encoding="utf-8", newline="\n")
        wrong.chmod(0o755)
        upd = self.stage_job()
        old25 = sha256_file(self.p25)
        old26 = sha256_file(self.p26)
        result = self.run_init(V5_SHA256=msys_path(wrong))
        self.assertEqual(sha256_file(self.p25), old25, result.stdout + result.stderr)
        self.assertEqual(sha256_file(self.p26), old26, result.stdout + result.stderr)
        self.assertIn("phase=staged", (upd / "pending").read_text(encoding="utf-8"))

        refusing = self.stubs / "sha-none"
        refusing.write_text("#!/bin/sh\nexit 3\n", encoding="utf-8", newline="\n")
        refusing.chmod(0o755)
        upd = self.stage_job()
        result = self.run_init(V5_SHA256=msys_path(refusing))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("phase=done", (upd / "pending").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
