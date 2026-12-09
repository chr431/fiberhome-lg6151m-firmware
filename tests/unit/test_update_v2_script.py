"""/usr/sbin/v5update on the v5.update.v2 path, executed for real.

The symmetric A/B chain is `deploy.py`'s default since alpha.42 (ADR-0050),
and until the 2026-12-02 audit its device half had one hand run on the box
for a proof: the fifteen tests next door are all the legacy two-phase chain.
What that gap let through is finding 3 of the audit - `commit` never asked
which slot it was running on, so after an automatic return (v5trial's
deadline, the watchdog, the panic budget, Preloader's fourth TRY) it raised
the floor on the old slot for a version that was not running, and the stale
job blocked the next deploy.

So these tests run the script under the host POSIX sh in the _update_harness
venue with a `v5slot` that records instead of writing, and move the box
between slots the way a reboot does: a new `bootslot=` on the command line
and a new release identity.
"""
from __future__ import annotations

import tarfile
import unittest
from pathlib import Path

import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _update_harness import V5UPDATE, UpdateScriptTests, fake_rootfs, msys_path, run_sh, sha256_file, sign_with_fake

OLD = "5.0.0-alpha.42.dev.5"
NEW = "5.0.0-alpha.42.dev.6"

V5SLOT_STUB = """#!/bin/sh
# v5slot stand-in: records its argv where the harness reads events, and keeps
# what the v2 chain reads back.
echo "v5slot $*" >> "${V5_EVENTS:-$(dirname "$0")/events}"
cmd=$1
shift
case "$cmd" in
    write-inactive) exit 0 ;;
    switch)
        echo "$1" > "$(dirname "$0")/slot"
        for arg in "$@"; do
            case "$prev" in --trial) trial=$arg ;; esac
            prev=$arg
        done
        if [ -n "${trial:-}" ]; then
            case "$1" in a) peer=b ;; b) peer=a ;; esac
            printf 'slot=%s\\npeer=%s\\ndeadline_s=%s\\n' "$1" "$peer" "$trial" > "$V5_UPDATE_DIR/trial"
        else
            rm -f "$V5_UPDATE_DIR/trial"
        fi
        exit 0 ;;
    commit)
        rm -f "$V5_UPDATE_DIR/trial"
        exit 0 ;;
esac
echo "v5slot stub: unknown command $cmd" >&2
exit 2
"""


class V5updateAb(UpdateScriptTests):
    def setUp(self):
        super().setUp()
        self.upd = self.data / "v5/update"
        # the live pair: require_ready wants the nodes, and on the v2 path
        # apply goes nowhere near them - which the first test checks
        self.p25 = self.mk_part("mmcblk0p25", 4096, b"\x55")
        self.p26 = self.mk_part("mmcblk0p26", 4096, b"\x00")
        self.cmdline = self.venue / "cmdline"
        self.v5slot = self.venue / "v5slot"
        self.v5slot.write_text(V5SLOT_STUB, encoding="utf-8", newline="\n")
        self.v5slot.chmod(0o755)
        self.boot("a", OLD)

    # --- the venue -----------------------------------------------------------

    def boot(self, slot: str, version: str):
        """What a reboot into `slot` leaves behind: the command line and the
        release identity of the image that came up."""
        self.cmdline.write_text("console=ttyS0 root=/dev/mmcblk0p24 bootslot=%s\n" % slot,
                                encoding="utf-8", newline="\n")
        self.release.write_text('{\n  "version": "%s"\n}\n' % version,
                                encoding="utf-8", newline="\n")

    def run_update(self, *argv):
        return run_sh(V5UPDATE, list(argv),
                      self.env_for(V5_CMDLINE=msys_path(self.cmdline), V5_V5SLOT=msys_path(self.v5slot),
                                   V5_EVENTS=msys_path(self.stubs / "events")),
                      self.stubs)

    def make_v2_bundle(self, version: str) -> Path:
        """A v5.update.v2 bundle: boot.img and rootfs.squashfs, no update kernel."""
        staging = self.venue / "bundle-src"
        staging.mkdir(parents=True, exist_ok=True)
        (staging / "boot.img").write_bytes(b"BOOT-IMG-" + version.encode() + b"\0" * 40)
        rootfs = staging / "rootfs.squashfs"
        fake_rootfs(rootfs, ("rootfs-of-" + version).encode())
        lines = [
            "format=v5.update.v2",
            "version=%s" % version,
            "boot_img=boot.img",
            "boot_size=%d" % (staging / "boot.img").stat().st_size,
            "boot_sha256=%s" % sha256_file(staging / "boot.img"),
            "rootfs_img=rootfs.squashfs",
            "rootfs_size=%d" % rootfs.stat().st_size,
            "rootfs_sha256=%s" % sha256_file(rootfs),
            "created_utc=2026-12-02T00:00:00Z",
        ]
        (staging / "manifest").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
        sign_with_fake(self.stubs, staging / "manifest")
        tar = self.venue / ("update-%s.v5u" % version)
        with tarfile.open(tar, "w", format=tarfile.GNU_FORMAT) as bundle:
            for name in ("manifest", "manifest.sig", "boot.img", "rootfs.squashfs"):
                path = staging / name
                info = tarfile.TarInfo(name)
                info.size = path.stat().st_size
                info.mtime = 0
                info.mode = 0o644
                with open(path, "rb") as fh:
                    bundle.addfile(info, fh)
        return tar

    def pending(self) -> str:
        path = self.upd / "pending"
        return path.read_text(encoding="utf-8") if path.exists() else ""

    def reboots(self) -> int:
        return sum(1 for line in self.events().splitlines() if line.startswith("reboot"))

    def apply(self) -> None:
        result = self.run_update("apply", msys_path(self.make_v2_bundle(NEW)))
        self.assertEqual(result.returncode, 0, result.stderr)

    # --- apply ---------------------------------------------------------------

    def test_apply_writes_the_inactive_slot_arms_the_trial_and_reboots_once(self):
        before25, before26 = sha256_file(self.p25), sha256_file(self.p26)
        tar = self.make_v2_bundle(NEW)
        self.apply()
        self.assertFalse(Path(str(tar)).exists(), "the tar outlived its extraction")
        # the write went through v5slot, to the inactive slot, with both hashes
        self.assertIn("v5slot write-inactive --boot ", self.events())
        self.assertIn(" --boot-sha256 %s --rootfs-sha256 %s --yes" % (
            sha256_file(self.venue / "bundle-src/boot.img"),
            sha256_file(self.venue / "bundle-src/rootfs.squashfs")), self.events())
        self.assertIn("v5slot switch b --trial 600 --yes", self.events())
        # the job says which slot it targets and which it left
        for token in ("mode=ab-apply", "version=" + NEW, "target_slot=b", "peer_slot=a",
                      "phase=done"):
            self.assertIn(token, self.pending())
        trial = (self.upd / "trial").read_text(encoding="utf-8")
        self.assertIn("slot=b\n", trial)
        self.assertIn("deadline_s=600\n", trial)
        # one soft reboot, then the forced one the script falls back to
        self.assertEqual(self.reboots(), 2)
        # and apply itself touched no partition: p25/p26 are the live pair
        self.assertEqual(sha256_file(self.p25), before25)
        self.assertEqual(sha256_file(self.p26), before26)
        self.assertEqual(self.dd_writes(), [])

    def test_apply_refuses_while_a_trial_is_active(self):
        (self.upd / "trial").write_text("slot=a\npeer=b\ndeadline_s=600\n", encoding="utf-8")
        result = self.run_update("apply", msys_path(self.make_v2_bundle(NEW)))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("uncommitted A/B trial", result.stderr)
        self.assertNotIn("write-inactive", self.events())
        self.assertNotIn("reboot", self.events())

    def test_apply_refuses_a_slot_it_cannot_name(self):
        self.cmdline.write_text("console=ttyS0 root=/dev/mmcblk0p24\n", encoding="utf-8")
        result = self.run_update("apply", msys_path(self.make_v2_bundle(NEW)))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("cannot determine active slot", result.stderr)
        self.assertNotIn("write-inactive", self.events())
        self.assertNotIn("reboot", self.events())

    def test_verify_names_the_v2_format_and_no_update_kernel(self):
        result = self.run_update("verify", msys_path(self.make_v2_bundle(NEW)))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("format          v5.update.v2", result.stdout)
        self.assertNotIn("boot-update.img", result.stdout)

    # --- commit --------------------------------------------------------------

    def test_commit_accepts_the_jobs_own_slot_and_raises_the_floor(self):
        self.apply()
        self.boot("b", NEW)
        result = self.run_update("commit")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("v5slot commit", self.events())
        self.assertEqual(self.pending(), "")
        self.assertFalse((self.upd / "trial").exists())
        self.assertIn("floor=%s" % NEW, (self.upd / "state").read_text(encoding="utf-8"))

    def test_commit_refuses_off_the_jobs_slot(self):
        """The trial returned by itself: the box is back on the old slot with
        the job still pending. A commit here would clear the old slot's TRY
        and lock in a version that is not running."""
        self.apply()
        self.boot("a", OLD)
        result = self.run_update("commit")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("not on the job's slot", result.stderr)
        self.assertIn("targeted slot b", result.stderr)
        self.assertIn("runs slot a", result.stderr)
        self.assertNotIn("v5slot commit", self.events())
        self.assertIn("target_slot=b", self.pending(), "the refusal consumed the job")
        self.assertFalse((self.upd / "state").exists(), "a refused commit wrote the floor")

    def test_commit_refuses_off_the_jobs_version(self):
        self.apply()
        self.boot("b", "5.0.0-alpha.42.dev.7")
        result = self.run_update("commit")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("not on the job's version", result.stderr)
        self.assertNotIn("v5slot commit", self.events())
        self.assertIn("target_slot=b", self.pending())

    # --- rollback ------------------------------------------------------------

    def test_rollback_clears_a_returned_job_without_a_reboot(self):
        """Already on the slot it names: clearing the files is the whole
        rollback. A reboot here reset a box that needed none."""
        self.apply()
        self.boot("a", OLD)
        reboots = self.reboots()
        result = self.run_update("rollback")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.pending(), "")
        self.assertFalse((self.upd / "trial").exists())
        self.assertEqual(self.reboots(), reboots, "rollback rebooted a box already on its slot")
        self.assertEqual(self.events().count("v5slot switch"), 1, "only apply's switch")

    def test_rollback_switches_back_from_the_trial_slot(self):
        self.apply()
        self.boot("b", NEW)
        result = self.run_update("rollback")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("v5slot switch a --yes", self.events())
        self.assertEqual(self.pending(), "")
        self.assertFalse((self.upd / "trial").exists())
        self.assertEqual(self.reboots(), 4)

    # --- status --------------------------------------------------------------

    def test_status_names_the_safe_step_after_a_return(self):
        self.apply()
        self.boot("a", OLD)
        result = self.run_update("status")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("returned by itself", result.stderr)
        self.assertIn("v5update rollback clears the job", result.stderr)
        self.assertNotIn("then v5update commit", result.stderr)

    def test_status_points_at_commit_on_the_jobs_slot(self):
        self.apply()
        self.boot("b", NEW)
        result = self.run_update("status")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("then v5update commit", result.stderr)
        self.assertNotIn("returned by itself", result.stderr)


if __name__ == "__main__":
    unittest.main()
