"""/usr/sbin/v5update - phase 1 of the update chain, executed for real.

The script is busybox sh, so these tests run it end to end under the host
POSIX sh in the _update_harness venue: file-backed partitions, a fake usign,
recording stubs for reboot, mount and every dd. What is judged is the
script's own decision - signature and hashes before anything, the floor
before any write, the backup before the p25 write, the read-back before the
reboot, and what each write targeted and when - because that is the whole
safety argument of ADR-0025, and the venue records it.
"""
from __future__ import annotations

import hashlib
import unittest
from pathlib import Path

import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _shell_venue import path_stub_shadows
from _update_harness import V5UPDATE, UpdateScriptTests, fake_rootfs, msys_path, run_sh, sha256_file

class V5updateExecution(UpdateScriptTests):
    def setUp(self):
        super().setUp()
        self.p25 = self.mk_part("mmcblk0p25", 33554432, b"\x55")
        self.p26 = self.mk_part("mmcblk0p26", 128 * 1024 * 1024, b"\x00")
        self.p1 = self.mk_part("mmcblk0p1", 4096, b"\x00")
        self.p46 = self.mk_part("mmcblk0p46", 1024 * 1024, b"\x00")
        # the running rootfs is a real-shaped squashfs (8192 B extent)
        fake_rootfs(self.p26, b"running-alpha.31-rootfs")

    def run_update(self, *argv, **env):
        return run_sh(V5UPDATE, list(argv), self.env_for(**env), self.stubs)

    def test_verify_accepts_a_good_bundle_and_writes_nothing(self):
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        before25 = sha256_file(self.p25)
        result = self.run_update("verify", msys_path(bundle))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("verify ok: 5.0.0-alpha.32.dev.1 (floor 5.0.0-alpha.31)", result.stdout)
        self.assertEqual(sha256_file(self.p25), before25)
        self.assertNotIn("reboot", self.events())

    def test_verify_refuses_a_tampered_artifact(self):
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1", tamper_rootfs=True)
        result = self.run_update("verify", msys_path(bundle))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("hash mismatch", result.stderr)

    def test_verify_refuses_a_forged_signature(self):
        self.make_bundle("5.0.0-alpha.32.dev.1")
        # re-sign the manifest with a different seed: a key that is not ours
        from _update_harness import make_stub_dir, sign_with_fake, tar_bundle
        other_stubs = make_stub_dir(self.venue / "other", "attacker-seed")
        staging = self.venue / "bundle-src"
        sign_with_fake(other_stubs, staging / "manifest")
        tar_bundle(self.venue / "update-forged.v5u", staging)
        result = self.run_update("verify", msys_path(self.venue / "update-forged.v5u"))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("signature verification failed", result.stderr)

    def test_apply_dry_run_leaves_the_partitions_and_pending_alone(self):
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        before25 = sha256_file(self.p25)
        before26 = sha256_file(self.p26)
        result = self.run_update("apply", msys_path(bundle), "--dry-run")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(Path(str(bundle)).exists())
        self.assertEqual(sha256_file(self.p25), before25)
        self.assertEqual(sha256_file(self.p26), before26)
        self.assertFalse((self.data / "v5/update/pending").exists())
        self.assertFalse((self.data / "v5/rollback/p25.bin").exists())
        self.assertNotIn("reboot", self.events())
        self.assertEqual(self.dd_writes(), [], "a dry run ran dd")

    def test_apply_backs_up_then_writes_the_update_kernel_and_reboots(self):
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        old25 = sha256_file(self.p25)
        old26 = sha256_file(self.p26)
        kernel = (self.venue / "bundle-src/boot-update.img").read_bytes()
        result = self.run_update("apply", msys_path(bundle))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("reboot", self.events())
        # the tar is transport: once its extraction verified, apply drops it
        # so the update class stays under its cap at the next boot
        self.assertFalse(Path(str(bundle)).exists())
        # p25 now holds the update kernel, verified by read-back
        self.assertEqual(self.p25.read_bytes()[:len(kernel)], kernel)
        # the backup captured the old p25 whole and the running p26 extent
        self.assertEqual(sha256_file(self.data / "v5/rollback/p25.bin"), old25)
        self.assertEqual((self.data / "v5/rollback/p25.bin").stat().st_size, 33554432)
        self.assertEqual((self.data / "v5/rollback/p26.bin").read_bytes(),
                         self.p26.read_bytes()[:8192])
        # phase 1 never wrote p26, and never bootctrl: TRY_A belongs to phase
        # 2 and S98v5boot (ADR-0014) - the live system's writer would fight
        # the handshake. Every dd it ran went elsewhere.
        self.assertEqual(sha256_file(self.p26), old26)
        self.assertEqual(self.p1.read_bytes(), bytes(4096))
        targets = {write.split()[0] for write in self.dd_writes()}
        self.assertFalse({"of=mmcblk0p26", "of=mmcblk0p1"} & targets, targets)
        # the pending job records both pairs: what ran, and what will
        pending = (self.data / "v5/update/pending").read_text(encoding="utf-8")
        rootfs_file = self.venue / "bundle-src/rootfs.squashfs"
        for token in ("mode=apply", "version=5.0.0-alpha.32.dev.1",
                      "old_boot_sha256=" + old25, "old_rootfs_size=8192",
                      "old_rootfs_sha256=" + hashlib.sha256(self.p26.read_bytes()[:8192]).hexdigest(),
                      "new_boot_sha256=" + sha256_file(self.venue / "bundle-src/boot.img"),
                      "new_rootfs_sha256=" + sha256_file(rootfs_file),
                      "phase=staged"):
            self.assertIn(token, pending)

    def test_apply_refuses_a_version_below_the_floor(self):
        upd = self.data / "v5/update"
        upd.mkdir(parents=True, exist_ok=True)
        (upd / "state").write_text(
            "floor=5.0.0-alpha.32.dev.2\ncommitted=5.0.0-alpha.32.dev.2\n",
            encoding="utf-8", newline="\n")
        older = self.make_bundle("5.0.0-alpha.32.dev.1")
        result = self.run_update("verify", msys_path(older))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("below the floor", result.stderr)
        # a refused verify must not leave its 83 MB scratch extraction
        # behind - the leak pushed the update class over its cap on the box
        # and the boot trim ate the live job's files (2026-11-19)
        self.assertFalse((upd / "bundle.check").exists())
        dry = self.run_update("apply", msys_path(older), "--dry-run")
        self.assertEqual(dry.returncode, 1, dry.stdout)
        self.assertNotIn("reboot", self.events())
        # and a real apply is refused before any write, not only described so
        before25 = sha256_file(self.p25)
        refused_apply = self.run_update("apply", msys_path(older))
        self.assertEqual(refused_apply.returncode, 1, refused_apply.stdout)
        self.assertEqual(sha256_file(self.p25), before25)
        self.assertNotIn("reboot", self.events())
        self.assertFalse((upd / "pending").exists())

    @unittest.skipUnless(
        path_stub_shadows(),
        "this host resolves `dd` to the real tool, so the no-op stub cannot "
        "simulate a dying block")
    def test_apply_restores_p25_when_the_read_back_fails(self):
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        old25 = sha256_file(self.p25)
        # a p25 that refuses to keep what was written: writes to p25 become
        # no-ops, reads still work - the shape of a dying block
        bad = self.stubs / "dd"
        bad.write_text(
            "#!/bin/sh\n"
            "case \" $* \" in\n"
            "  *\"of=$V5_P25\"*) exit 0 ;;\n"
            "  *) exec /bin/dd \"$@\" 2>/dev/null || /usr/bin/dd \"$@\" ;;\n"
            "esac\n",
            encoding="utf-8", newline="\n")
        bad.chmod(0o755)
        result = self.run_update("apply", msys_path(bundle))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("job cancelled", result.stderr)
        self.assertEqual(sha256_file(self.p25), old25)
        self.assertFalse((self.data / "v5/update/pending").exists())
        self.assertNotIn("reboot", self.events())

    def test_status_and_commit_raise_the_floor(self):
        upd = self.data / "v5/update"
        (upd / "pending").write_text(
            "mode=apply\nversion=5.0.0-alpha.32.dev.2\nphase=done\n",
            encoding="utf-8", newline="\n")
        status = self.run_update("status")
        self.assertIn("running=5.0.0-alpha.31", status.stdout)
        self.assertIn("phase=done", status.stdout)
        commit = self.run_update("commit")
        self.assertEqual(commit.returncode, 0, commit.stderr)
        state = (upd / "state").read_text(encoding="utf-8")
        self.assertIn("floor=5.0.0-alpha.32.dev.2", state)
        self.assertFalse((upd / "pending").exists())
        # and the raised floor now refuses the older bundle
        older = self.make_bundle("5.0.0-alpha.32.dev.1")
        refused = self.run_update("verify", msys_path(older))
        self.assertEqual(refused.returncode, 1, refused.stdout)

    def test_commit_after_rollback_seeds_the_floor_from_the_running_image(self):
        upd = self.data / "v5/update"
        (upd / "pending").write_text(
            "mode=rollback\nversion=unknown\nphase=done\n",
            encoding="utf-8", newline="\n")
        result = self.run_update("commit")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = (upd / "state").read_text(encoding="utf-8")
        # running image is 5.0.0-alpha.31 -> that is the new floor
        self.assertIn("floor=5.0.0-alpha.31", state)

    def test_rollback_stages_the_backup_pair_through_the_same_phase_2(self):
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        self.assertEqual(self.run_update("apply", msys_path(bundle)).returncode, 0)
        self.assertIn("reboot", self.events())
        # the box "rebooted" through phase 2 (the /init tests cover it);
        # simulate its bookkeeping: pending marked done, job committed
        upd = self.data / "v5/update"
        pending = (upd / "pending").read_text(encoding="utf-8").replace(
            "phase=staged", "phase=done")
        (upd / "pending").write_text(pending, encoding="utf-8", newline="\n")
        self.assertEqual(self.run_update("commit").returncode, 0)
        # now roll back to the saved pair
        result = self.run_update("rollback")
        self.assertEqual(result.returncode, 0, result.stderr)
        pending = (upd / "pending").read_text(encoding="utf-8")
        self.assertIn("mode=rollback", pending)
        self.assertIn("version=unknown", pending)
        # the restore targets are exactly the backup pair's hashes
        old25 = sha256_file(self.data / "v5/rollback/p25.bin")
        self.assertIn("new_boot_sha256=" + old25, pending)
        # and p25 again holds the update kernel (verified by read-back)
        kernel = (self.venue / "bundle-src/boot-update.img").read_bytes()
        self.assertEqual(self.p25.read_bytes()[:len(kernel)], kernel)

    def test_a_box_that_already_holds_the_pair_writes_nothing(self):
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        staging = self.venue / "bundle-src"
        boot = (staging / "boot.img").read_bytes()
        rootfs = (staging / "rootfs.squashfs").read_bytes()
        # the box already runs exactly this pair: a deploy whose audit
        # failed, or one interrupted after phase 2
        self.p25.write_bytes(boot + self.p25.read_bytes()[len(boot):])
        self.p26.write_bytes(rootfs + self.p26.read_bytes()[len(rootfs):])
        before25 = sha256_file(self.p25)
        result = self.run_update("apply", msys_path(bundle))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("already applied", result.stdout)
        self.assertNotIn("reboot", self.events())
        self.assertEqual(sha256_file(self.p25), before25)
        self.assertEqual(self.p26.read_bytes()[:len(rootfs)], rootfs)
        # no backup: nothing was replaced, so there is nothing to roll back to
        self.assertFalse((self.data / "v5/rollback/p25.bin").exists())
        pending = (self.data / "v5/update/pending").read_text(encoding="utf-8")
        self.assertIn("phase=done", pending)
        self.assertIn("version=5.0.0-alpha.32.dev.1", pending)
        # the tar is still transport, not state
        self.assertFalse(Path(str(bundle)).exists())

    def test_the_update_kernel_write_is_skipped_when_p25_already_holds_it(self):
        # A retry whose phase 1 already landed the kernel: hashing the target
        # decides, and the flash is spared (2026-11-20).
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        kernel = (self.venue / "bundle-src/boot-update.img").read_bytes()
        self.p25.write_bytes(kernel + self.p25.read_bytes()[len(kernel):])
        before25 = sha256_file(self.p25)
        result = self.run_update("apply", msys_path(bundle))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("skipping the write", result.stdout + result.stderr)
        self.assertEqual(sha256_file(self.p25), before25)
        self.assertIn("reboot", self.events())
        self.assertNotIn("of=mmcblk0p25", [write.split()[0] for write in self.dd_writes()])

    def test_a_hasher_that_answers_is_used_and_judged(self):
        stub = self.stubs / "sha-good"
        stub.write_text("#!/bin/sh\n"
                        "printf 'used\\n' >> \"$(dirname \"$0\")/sha-used\"\n"
                        "head -c \"$2\" \"$1\" | sha256sum | awk '{print $1}'\n",
                        encoding="utf-8", newline="\n")
        stub.chmod(0o755)
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        result = self.run_update("verify", msys_path(bundle), V5_SHA256=msys_path(stub))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.stubs / "sha-used").exists(), "the tool was not used")

    def test_a_wrong_answer_from_the_tool_fails_the_verification(self):
        # 64 hex characters of nonsense: a tool that answers is believed, so
        # preferring it must never mean falling back when it disagrees
        stub = self.stubs / "sha-wrong"
        stub.write_text("#!/bin/sh\nprintf '%064d\\n' 0\n",
                        encoding="utf-8", newline="\n")
        stub.chmod(0o755)
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        result = self.run_update("verify", msys_path(bundle), V5_SHA256=msys_path(stub))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("hash mismatch", result.stderr)

    def test_a_hasher_that_refuses_falls_back_to_sha256sum(self):
        # exit 3 is what a kernel without CONFIG_CRYPTO_USER_API_HASH gives;
        # the chain must keep working, only slower
        stub = self.stubs / "sha-none"
        stub.write_text("#!/bin/sh\nexit 3\n", encoding="utf-8", newline="\n")
        stub.chmod(0o755)
        bundle = self.make_bundle("5.0.0-alpha.32.dev.1")
        result = self.run_update("verify", msys_path(bundle), V5_SHA256=msys_path(stub))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("verify ok", result.stdout)


if __name__ == "__main__":
    unittest.main()
