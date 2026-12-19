# deploy.py is the update-chain rung: bundle, push, verify, apply, wait, audit,
# commit. A host test cannot own a device, so what is proved here is the gate in
# front of the push - the box refuses a version at or below its anti-rollback
# floor *after* an 80 MB transfer, and a pending job blocks the next apply
# outright. Both are decided before anything is sent, and both are pure.
import json
import os
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "devkit" / "deploy.py"
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import deploy  # noqa: E402


class VersionOrderTest(unittest.TestCase):
    def test_the_boxs_order_is_mirrored(self):
        # v5update's ver_key: alpha.N.dev.M sorts BELOW alpha.N, so a dev image
        # after a release must be the *next* alpha, not the released one.
        self.assertLess(deploy.ver_key("5.0.0-alpha.35.dev.1"), deploy.ver_key("5.0.0-alpha.35"))
        self.assertLess(deploy.ver_key("5.0.0-alpha.34"), deploy.ver_key("5.0.0-alpha.35.dev.1"))
        self.assertLess(deploy.ver_key("5.0.0-alpha.35.dev.1"), deploy.ver_key("5.0.0-alpha.35.dev.2"))

    def test_a_version_that_is_not_a_legacy_version_has_no_order(self):
        self.assertIsNone(deploy.ver_key("5.0.0-dev"))
        self.assertIsNone(deploy.ver_key("latest"))
        self.assertIsNone(deploy.ver_key("5.0.0-beta"))

    def test_the_ladder_and_the_refusal_s_advice(self):
        # alpha.N < beta.N < rc.N < x.y.z, and the advice names one step above
        # the floor in the floor's own stage (a dev image of a released number
        # ranks below it, so the next number is the way up).
        for lower, higher in (("5.0.0-alpha.99", "5.0.0-beta.1.dev.1"),
                              ("5.0.0-beta.1.dev.1", "5.0.0-beta.1"),
                              ("5.0.0-beta.9", "5.0.0-rc.1"), ("5.0.0-rc.1", "5.0.0")):
            self.assertLess(deploy.ver_key(lower), deploy.ver_key(higher))
        self.assertEqual(deploy.next_dev_image(deploy.ver_key("5.0.0-alpha.43.dev.2")),
                         "5.0.0-alpha.43.dev.3")
        self.assertEqual(deploy.next_dev_image(deploy.ver_key("5.0.0-alpha.43")),
                         "5.0.0-alpha.44.dev.1")
        self.assertEqual(deploy.next_dev_image(deploy.ver_key("5.0.0-beta.1.dev.4")),
                         "5.0.0-beta.1.dev.5")
        self.assertEqual(deploy.next_dev_image(deploy.ver_key("5.0.0")), "5.0.1-alpha.1.dev.1")
        steps, refusal = deploy.plan("5.0.0-beta.1", "x", "5.0.0-beta.1", "none", "down")
        self.assertEqual(steps, [])
        self.assertIn("Build 5.0.0-beta.2.dev.1", refusal)
        steps, refusal = deploy.plan("5.0.0-beta.1.dev.1", "x", "5.0.0-alpha.99", "none", "down")
        self.assertEqual(refusal, "")
        self.assertEqual(steps[0], "bundle")


class DeriveBootTest(unittest.TestCase):
    def test_the_last_generation_named_wins(self):
        # flash-state owns what slot A holds (ADR-0015); the last boot-g<N>
        # its rows name is the kernel the device runs. The constant this
        # replaced was pinned one generation behind (audit W9.1).
        with tempfile.TemporaryDirectory() as tmp:
            fs = Path(tmp) / "flash-state.tsv"
            fs.write_text(
                "p25  <md5>  33554432  boot-g16 built from ..." + chr(10)
                + "p26  <md5>  18771968  ...; slot A kernel is boot-g17 ..." + chr(10),
                encoding="utf-8")
            boot, gen = deploy.derive_boot(fs)
            self.assertEqual(gen, "17")
            self.assertIn("p1-g17", str(boot))
            self.assertIn("boot-g17.img", str(boot))

    def test_both_historical_layouts_are_searched(self):
        # g18 was built into _local/build/g18/ while the tool looked only in
        # p1-g<N>/: flash-state named boot-g18 and a deploy without --boot
        # refused. The file name is the identity, the directory is history.
        with tempfile.TemporaryDirectory() as tmp:
            fs = Path(tmp) / "flash-state.tsv"
            fs.write_text("p25  33554432  boot-g18 built from ..." + chr(10),
                          encoding="utf-8")
            (Path(tmp) / "g18").mkdir()
            (Path(tmp) / "g18" / "boot-g18.img").write_bytes(b"x")
            boot, gen = deploy.derive_boot(fs, build_root=Path(tmp))
            self.assertEqual(gen, "18")
            self.assertEqual(boot, Path(tmp) / "g18" / "boot-g18.img")

    def test_the_update_kernel_default_is_the_one_the_build_writes(self):
        # not _local/build/update-image/: that hand-built 2026-11-20 kernel
        # carried a g16 DTB into every bundle through alpha.38.dev.5.
        self.assertEqual(deploy.UPDATE_KERNEL.parts[-4:],
                         ("out", "release", "update-image", "boot-update.img"))

    def test_boot_candidates_include_out_release(self):
        paths = deploy.boot_candidates("26")
        self.assertTrue(any(p.parts[-3:] == ("out", "release", "boot-g26.img") for p in paths))

    def test_a_state_that_names_no_generation_is_an_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            fs = Path(tmp) / "flash-state.tsv"
            fs.write_text("p26  <md5>  18771968  something else" + chr(10),
                          encoding="utf-8")
            with self.assertRaises(ValueError):
                deploy.derive_boot(fs)


class RegistryTest(unittest.TestCase):
    """ADR-0046: the label is the registry's and the image is the one it names.

    The bundle used to take whatever --boot named. Now the generation registry
    binds a label to its recipe and to its signed image, and deploy.py reads
    it before the lock is taken: a mismatch costs nothing.
    """

    VERSION = "5.0.0-alpha.41.dev.1"

    _PARTS = ("config_sha256", "base_defconfig_sha256", "patch_set_sha256",
              "overlay_sha256", "board_dts_sha256", "toolchain_sha256")
    _COLS = ("gen", "status", "clock", *_PARTS, "recipe", "image_sha256",
             "dtb_sha256", "uts_version", "cpio_mtime", "boot_img_sha256",
             "tree_commit", "first_deployed", "notes")

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="v5-deploy-registry-")
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name) / "home"
        release = self.home / "out" / "release"
        release.mkdir(parents=True)
        self.boot = self.home / "g20" / "boot-g20.img"
        self.boot.parent.mkdir()
        self.boot.write_bytes(b"the signed image")
        self.rootfs = release / ("rootfs-%s.squashfs" % self.VERSION)
        self.rootfs.write_bytes(b"squashfs")
        self.row = {"gen": "g20", "status": "staged", "clock": "commit", "recipe": "r" * 64,
                    "image_sha256": "i" * 64, "dtb_sha256": "d" * 64,
                    "boot_img_sha256": deploy.file_sha256(self.boot),
                    **{name: "1" * 64 for name in self._PARTS}}

    def registry(self, **changes):
        row = {**self.row, **changes}
        path = self.home / "configs" / "kernel" / "generations.tsv"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            "\t".join(self._COLS) + "\n" + "\t".join(row.get(c, "") for c in self._COLS) + "\n",
            encoding="utf-8",
        )

    def refusal(self):
        return deploy.registry_refusal(self.boot, self.rootfs, self.VERSION, root=self.home)

    def test_the_registered_image_passes(self):
        self.registry()
        self.assertEqual(self.refusal(), "")

    def test_an_unregistered_generation_is_refused(self):
        self.assertIn("is not in", self.refusal())
        self.assertIn("g20", self.refusal())

    def test_an_image_nobody_signed_for_the_generation_is_refused(self):
        # a re-signed or hand-replaced boot-g20.img: not the registry's bytes
        self.registry(boot_img_sha256="0" * 64)
        self.assertIn("not the image signed for this generation", self.refusal())

    def test_a_generation_without_its_signed_image_on_record_is_refused(self):
        self.registry(boot_img_sha256="")
        self.assertIn("no signed boot image on record", self.refusal())

    def test_a_record_that_names_no_image_is_judged_by_its_recipe(self):
        # a run without the kernel stage (the kernel built separately) names
        # the recipe alone; the boot image's hash is the identity that counts
        self.registry()
        record = self.rootfs.parent / ("image-build-%s.json" % self.VERSION)
        record.write_text(json.dumps({"version": self.VERSION,
                                      "kernel": {"gen": "g20", "recipe": "r" * 64}}), encoding="utf-8")
        self.assertEqual(self.refusal(), "")

    def test_a_record_that_packed_another_image_is_refused(self):
        self.registry()
        record = self.rootfs.parent / ("image-build-%s.json" % self.VERSION)
        record.write_text(json.dumps({"version": self.VERSION, "kernel": {
            "gen": "g20", "recipe": "r" * 64, "image": {"sha256": "e" * 64}}}), encoding="utf-8")
        self.assertIn("packed the Image", self.refusal())

    def test_a_rootfs_built_with_another_generation_is_refused(self):
        self.registry()
        record = self.rootfs.parent / ("image-build-%s.json" % self.VERSION)
        record.write_text(json.dumps({"version": self.VERSION, "kernel": {
            "gen": "g19", "recipe": "f" * 64, "image": {"sha256": "e" * 64}}}), encoding="utf-8")
        self.assertIn("was built with g19", self.refusal())

    def test_a_name_that_is_not_a_generation_is_refused(self):
        self.boot = self.boot.with_name("boot.img")
        self.registry()
        self.assertIn("not named boot-g<N>.img", self.refusal())


class ApplyDispatchTest(unittest.TestCase):
    """Audit W9.3: a refusal before the reboot is not "phase 1 dispatched"."""

    def test_only_a_dropped_channel_or_a_clean_exit_counts(self):
        self.assertTrue(deploy.apply_dispatched(0))
        self.assertTrue(deploy.apply_dispatched(255))
        for rc in (1, 2, 3, 4, 5, 130):
            self.assertFalse(deploy.apply_dispatched(rc), rc)

    def test_a_reboot_seen_through_the_windows_channel_counts(self):
        """The channel's death is 255 on Linux and 4294967295 here (2026-11-22).

        The apply's own line is the evidence: the box says it is rebooting into
        phase 2 only after the update kernel is verified on p25. A refusal - the
        floor, a bad signature - prints none of it.
        """
        said = "v5update: update kernel on p25 verified; rebooting into phase 2\n"
        self.assertTrue(deploy.apply_reached_the_reboot(4294967295, said))
        self.assertTrue(deploy.apply_reached_the_reboot(-1, said))
        self.assertTrue(deploy.apply_reached_the_reboot(0, ""))
        refused = "v5update: refused against floor 5.0.0-alpha.36.dev.7\n"
        self.assertFalse(deploy.apply_reached_the_reboot(4294967295, refused))
        self.assertFalse(deploy.apply_reached_the_reboot(1, ""))


class PushUserTest(unittest.TestCase):
    """push.py defaults to the V5 legacy `toor`; the production image has no
    such account (measured 2026-12-12: both deploy runs needed LG_TOOR_USER=root
    by hand). The push names root, and an override is still obeyed."""

    def test_the_push_command_names_root_and_honours_an_override(self):
        with mock.patch.dict(os.environ):
            os.environ.pop("LG_TOOR_USER", None)
            self.assertEqual(deploy.push_user(""), "root")
            cmd = deploy.push_command("out/u.v5u", "/data/v5/update/u.v5u",
                                      deploy.push_user(""))
            self.assertEqual(cmd[cmd.index("--user") + 1], "root")

            self.assertEqual(deploy.push_user("toor"), "toor")
            os.environ["LG_TOOR_USER"] = "operator"
            self.assertEqual(deploy.push_user(""), "operator")
            cmd = deploy.push_command("out/u.v5u", "/data/v5/update/u.v5u",
                                      deploy.push_user(""), "169.254.9.1")
            self.assertEqual(cmd[cmd.index("--user") + 1], "operator")
            self.assertEqual(cmd[cmd.index("--host") + 1], "169.254.9.1")


class BoxStatusTest(unittest.TestCase):
    class Proc:
        def __init__(self, returncode, stdout):
            self.returncode = returncode
            self.stdout = stdout

    def setUp(self):
        self._ssh = deploy.ssh

    def tearDown(self):
        deploy.ssh = self._ssh

    def test_a_dead_answer_is_none_not_a_clean_slate(self):
        # A dead or absent v5update used to read as "no floor, no pending"
        # (audit W9.2) and the deploy walked on to the 80 MB push.
        deploy.ssh = lambda cmd, log, t: self.Proc(255, "")
        self.assertIsNone(deploy.box_status(None))
        deploy.ssh = lambda cmd, log, t: self.Proc(0, "")
        self.assertIsNone(deploy.box_status(None))

    def test_a_live_answer_is_parsed_with_defaults(self):
        deploy.ssh = lambda cmd, log, t: self.Proc(
            0, "running=5.0.0-alpha.35" + chr(10))
        self.assertEqual(deploy.box_status(None),
                         {"running": "5.0.0-alpha.35", "floor": "none",
                          "pending": "none"})


class PlanTest(unittest.TestCase):
    def test_a_dev_image_above_the_floor_gets_the_whole_plan(self):
        steps, refusal = deploy.plan("5.0.0-alpha.35.dev.1", "5.0.0-alpha.34", "5.0.0-alpha.34",
                                     "none", "down")
        self.assertEqual(refusal, "")
        self.assertEqual(steps, ["bundle", "push", "verify", "apply", "wait",
                                 "audit(down)", "commit"])

    def test_the_released_version_cannot_be_reapplied_over_its_own_floor(self):
        steps, refusal = deploy.plan("5.0.0-alpha.34", "5.0.0-alpha.34", "5.0.0-alpha.34",
                                     "none", "down")
        self.assertEqual(steps, [])
        self.assertIn("at or below the anti-rollback floor", refusal)

    def test_a_dev_image_of_the_released_alpha_is_refused_before_the_push(self):
        steps, refusal = deploy.plan("5.0.0-alpha.34.dev.9", "5.0.0-alpha.34", "5.0.0-alpha.34",
                                     "none", "down")
        self.assertEqual(steps, [])
        self.assertIn("Build 5.0.0-alpha.35.dev.1", refusal)

    def test_the_advice_follows_the_floor_not_the_refused_name(self):
        # It used to be the refused version's own number plus one, which for a
        # name far below the floor advised another name the box refuses.
        steps, refusal = deploy.plan("5.0.0-alpha.30.dev.1", "5.0.0-alpha.34", "5.0.0-alpha.34",
                                     "none", "down")
        self.assertEqual(steps, [])
        self.assertIn("Build 5.0.0-alpha.35.dev.1", refusal)

    def test_a_pending_job_blocks_the_next_apply(self):
        steps, refusal = deploy.plan("5.0.0-alpha.35.dev.1", "5.0.0-alpha.34", "5.0.0-alpha.34",
                                     "mode=apply version=5.0.0-alpha.35.dev.1 phase=done", "down")
        self.assertEqual(steps, [])
        self.assertIn("pending", refusal)
        self.assertIn("commit", refusal)

    def test_a_hand_written_version_is_refused(self):
        steps, refusal = deploy.plan("nightly", "x", "none", "none", "down")
        self.assertEqual(steps, [])
        self.assertIn("not a V5 version", refusal)


class DryRunTest(unittest.TestCase):
    """The dry run judges its inputs and prints the plan; it never touches the box.

    The venue is built here (AGENTS.md section 5): two small files named the way
    the tool names them, so the test needs no image. It used to point at
    `out/release/rootfs-5.0.0-alpha.34.squashfs`, which exists on a workstation
    that has built one and nowhere else - the gate that ran on a fresh clone said
    `missing input`.
    """

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.rootfs = Path(tmp.name) / "rootfs-5.0.0-alpha.34.squashfs"
        self.rootfs.write_bytes(b"\0" * 1024)
        self.boot = Path(tmp.name) / "boot.img"
        self.boot.write_bytes(b"\0" * 512)
        self.boot_update = Path(tmp.name) / "boot-update.img"
        self.boot_update.write_bytes(b"\0" * 512)
        self.key = Path(tmp.name) / "update.key"
        self.key.write_text("untrusted-comment\n", encoding="utf-8")

    def run_dry(self, rootfs):
        return subprocess.run([sys.executable, str(TOOL), "--rootfs", str(rootfs),
                               "--boot", str(self.boot), "--boot-update", str(self.boot_update),
                               "--sign-key", str(self.key), "--dry-run"],
                              cwd=str(ROOT), capture_output=True, text=True, timeout=120)

    def test_dry_run_prints_the_plan_and_touches_nothing(self):
        # Symmetric A/B is the default and does not require boot-update.img.
        p = subprocess.run([sys.executable, str(TOOL), "--rootfs", str(self.rootfs),
                            "--boot", str(self.boot), "--sign-key", str(self.key), "--dry-run"],
                           cwd=str(ROOT), capture_output=True, text=True, timeout=120)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("would deploy 5.0.0-alpha.34", p.stdout)
        self.assertIn("v5.update.v2", p.stdout)
        self.assertIn("bundle -> push -> verify -> apply -> wait -> audit", p.stdout)

    def test_legacy_v1_dry_run_also_works(self):
        p = subprocess.run([sys.executable, str(TOOL), "--rootfs", str(self.rootfs),
                            "--boot", str(self.boot), "--boot-update", str(self.boot_update),
                            "--sign-key", str(self.key), "--legacy-v1", "--dry-run"],
                           cwd=str(ROOT), capture_output=True, text=True, timeout=120)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("v5.update.v1", p.stdout)

    def test_ab_and_legacy_v1_are_mutually_exclusive(self):
        p = subprocess.run([sys.executable, str(TOOL), "--rootfs", str(self.rootfs),
                            "--boot", str(self.boot), "--sign-key", str(self.key),
                            "--ab", "--legacy-v1", "--dry-run"],
                           cwd=str(ROOT), capture_output=True, text=True, timeout=120)
        self.assertEqual(p.returncode, 2)

    def test_a_missing_image_is_named_before_anything_is_pushed(self):
        p = self.run_dry(self.rootfs.with_name("rootfs-does-not-exist.squashfs"))
        self.assertEqual(p.returncode, 2)
        self.assertIn("missing input", p.stderr)



class WslDistroTest(unittest.TestCase):
    """The probe is the one branch a Linux CI never walks.

    Measured 2026-11-22: the first Windows deploy died on `name 'subprocess' is
    not defined` inside wsl_distro(), because the import was missing and every
    Linux test took the POSIX branch. These call the function directly.
    """

    def test_the_first_registered_distribution_wins(self):
        fake = types.SimpleNamespace(stdout="Ubuntu-24.04\n", returncode=0)
        with mock.patch.dict(os.environ, {"LG_WSL_DISTRO": ""}), mock.patch.object(
            deploy.subprocess, "run", return_value=fake
        ):
            self.assertEqual(deploy.wsl_distro(), "Ubuntu-24.04")

    def test_the_literal_is_the_last_resort_when_wsl_cannot_be_asked(self):
        with mock.patch.dict(os.environ, {"LG_WSL_DISTRO": ""}), mock.patch.object(
            deploy.subprocess, "run", side_effect=OSError("no wsl.exe")
        ):
            self.assertEqual(deploy.wsl_distro(), deploy.WSL_FALLBACK)


class BundleCommandTest(unittest.TestCase):
    """The creation command has to be runnable where usign is.

    usign is a Linux binary, so on Windows the bundle is built inside the WSL
    distro that builds the images - and only the *path* arguments are translated.
    Getting that wrong shipped a version string as /mnt/d/.../5.0.0-alpha.35.dev.1
    and an untranslated relative --rootfs in two live attempts on 2026-11-20, so
    the shape is pinned here.
    """

    def cmd(self):
        return deploy.bundle_command("5.0.0-alpha.35.dev.1", "out/boot.img",
                                     "out/release/rootfs-5.0.0-alpha.35.dev.1.squashfs",
                                     "out/u.v5u", "")

    def test_a_version_is_not_a_path(self):
        cmd = self.cmd()
        i = cmd.index("--version")
        self.assertEqual(cmd[i + 1], "5.0.0-alpha.35.dev.1")

    # A checkout as a Windows host spells it, for the shape that host runs.
    WINDOWS_ROOT = "D:/Repo/v5"

    def test_paths_are_translated_only_for_the_platform_that_runs_the_command(self):
        """usign is a Linux binary: on Windows the bundle is built inside WSL,
        and only the *path* arguments are translated. Both shapes are judged
        wherever the suite runs - until 2026-11-28 the Windows one, the
        workstation's own, was the shape no gate ever executed."""
        boot, rootfs, bundle = "out/boot.img", "out/release/rootfs-5.0.0-alpha.35.dev.1.squashfs", "out/u.v5u"
        # Default is symmetric A/B (--format v2, no --boot-update).
        native = deploy.bundle_command("5.0.0-alpha.35.dev.1", boot, rootfs, bundle, "")
        self.assertEqual(native[0], "python3", native)
        self.assertEqual(native[native.index("--format") + 1], "v2")
        self.assertNotIn("--boot-update", native)
        for flag, value in (("--version", "5.0.0-alpha.35.dev.1"), ("--boot", boot),
                            ("--rootfs", rootfs), ("--out", bundle)):
            self.assertEqual(native[native.index(flag) + 1], value, flag)

        wsl = deploy.bundle_command("5.0.0-alpha.35.dev.1", boot, rootfs, bundle, "",
                                    windows=True, root=self.WINDOWS_ROOT, ab=False)
        self.assertEqual(wsl[:5], ["wsl", "-d", deploy.wsl_distro(), "--", "python3"], wsl)
        self.assertEqual(wsl[wsl.index("--version") + 1], "5.0.0-alpha.35.dev.1")
        under = "/mnt/d/Repo/v5/"
        for flag, value in (("--boot", "out/boot.img"),
                            ("--rootfs", "out/release/rootfs-5.0.0-alpha.35.dev.1.squashfs"),
                            ("--out", "out/u.v5u"),
                            ("--key", "_local/keys/v5-update/update.key"),
                            ("--boot-update", "out/release/update-image/boot-update.img")):
            self.assertEqual(wsl[wsl.index(flag) + 1], under + value, flag)
        self.assertEqual(wsl[5], under + "tools/build/update_bundle.py")
        self.assertNotIn("\\", " ".join(wsl))
        # The check is built the same way, and stays unwrapped off Windows.
        self.assertEqual(deploy.verify_command("out/u.v5u")[0], "python3")
        self.assertEqual(deploy.verify_command("out/u.v5u", windows=True, root=self.WINDOWS_ROOT)[:4],
                         ["wsl", "-d", deploy.wsl_distro(), "--"])

    def test_the_kernel_side_inputs_are_arguments(self):
        # They used to be module constants, which made the tool runnable only
        # where _local/build/update-image and _local/keys exist - so no test
        # could call it, and the dry-run test above failed on a fresh clone.
        cmd = deploy.bundle_command("5.0.0-alpha.35.dev.1", "out/boot.img",
                                    "out/r.squashfs", "out/u.v5u", "",
                                    boot_update="out/my-update.img", sign_key="out/my.key",
                                    ab=False)
        self.assertEqual(cmd[cmd.index("--boot-update") + 1].rsplit("/", 1)[-1], "my-update.img")
        self.assertEqual(cmd[cmd.index("--key") + 1].rsplit("/", 1)[-1], "my.key")

    def test_without_a_cert_the_assertion_is_opted_out_loudly(self):
        self.assertIn("--no-mtk-cert", self.cmd())
        with_cert = deploy.bundle_command("5.0.0-alpha.35.dev.1", "out/boot.img",
                                          "out/r.squashfs", "out/u.v5u", "out/cert1.der")
        self.assertIn("--mtk-cert", with_cert)
        self.assertNotIn("--no-mtk-cert", with_cert)

    def test_a_long_run_keeps_the_lock_fresh(self):
        # The identity bar measured ~7 min end to end against a 900 s
        # staleness window: the deploy touches the lock while it holds it
        # (2026-11-21 audit), or a second session can take the box over
        # mid-apply.
        import inspect as _inspect
        self.assertIn('device_lock.Heartbeat("deploy")',
                      _inspect.getsource(deploy))


class TrustPubkeyTest(unittest.TestCase):
    def test_a_trust_key_that_is_not_a_file_stops_before_anything_else(self):
        # The first deploy of an image built against a new update key names
        # that key; a typo must refuse before the status read, the lock and
        # the 80 MB push, not after the box has already said no.
        rc = deploy.main(["--rootfs", "out/rootfs-5.0.0-beta.1.dev.3.squashfs",
                          "--boot", "out/boot-g26.img",
                          "--trust-pubkey", "out/not-a-key.pub", "--dry-run"])
        self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
