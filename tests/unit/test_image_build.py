"""tools/build/image_build.py - the image build's one entry point (audit W15).

No stage is executed here: what is pinned is the thing that was missing - the
order, the explicit environment each stage gets, the input check before any
command runs, and the record. The stages themselves have their own tests.
"""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import image_build  # noqa: E402


def args_for(*argv: str):
    return image_build.make_parser().parse_args(["--version", "5.0.0-alpha.36.dev.6", *argv])


class OrderTests(unittest.TestCase):
    def test_the_default_path_is_sbom_services_overlay_rootfs(self):
        self.assertEqual(image_build.DEFAULT_STAGES,
                         ("sbom", "services", "wifi-overlay", "rootfs"))

    def test_stages_always_run_in_the_documented_order(self):
        args = args_for("--stages", "rootfs,services", "--base-image", "x.squashfs")
        self.assertEqual(image_build.selected(args), ["services", "rootfs"])

    def test_a_module_flag_selects_its_stage(self):
        # a flag that only registered a spec left the rootfs stage pointing at
        # an overlay nothing built (2026-11-28)
        self.assertIn("pmic-modules", image_build.selected(args_for("--pmic-modules")))
        self.assertIn("wifi-modules", image_build.selected(args_for("--wifi-modules")))
        self.assertEqual(image_build.selected(args_for("--pmic-modules"))[-2:],
                         ["pmic-modules", "rootfs"])

    def test_an_unknown_stage_is_refused(self):
        with self.assertRaises(image_build.PlanError) as ctx:
            image_build.selected(args_for("--stages", "kernel2"))
        self.assertIn("kernel2", str(ctx.exception))


class CommandTests(unittest.TestCase):
    def test_services_share_one_output_directory_and_explicit_env(self):
        spec = image_build.stage_specs(args_for())[ "services"]
        self.assertEqual(spec["env"]["OUT"], str(ROOT / "out/release/bin"))
        self.assertEqual(len(spec["cmds"]), 5,
                         "services, Dropbear, the plugin host's Lua, net and modem binaries")
        self.assertIn(["bash", "tools/build/dropbear_build.sh"], spec["cmds"])
        for cmd in spec["cmds"]:
            self.assertIn(cmd[0], ("bash", "sh"), cmd)
            self.assertTrue((ROOT / cmd[1]).is_file(), cmd)

    def test_rootfs_records_identity_and_the_sbom_digest(self):
        spec = image_build.stage_specs(args_for("--base-image", "base.squashfs"))["rootfs"]
        cmd = spec["cmds"][0]
        joined = " ".join(cmd)
        self.assertIn("--version 5.0.0-alpha.36.dev.6", joined)
        self.assertIn("--profile prod", joined)
        self.assertIn("--git-sha", joined)
        self.assertIn(image_build.SBOM_TOKEN, joined)

    def test_an_explicit_sbom_digest_wins(self):
        spec = image_build.stage_specs(args_for("--base-image", "b.sq", "--sbom-sha256", "abc"))["rootfs"]
        joined = " ".join(spec["cmds"][0])
        self.assertIn("--sbom-sha256 abc", joined)
        self.assertNotIn(image_build.SBOM_TOKEN, joined)

    def test_kernel_and_modules_share_one_tree_and_one_build_dir(self):
        specs = image_build.stage_specs(args_for("--kernel-src", "/k/linux",
                                                 "--kbuild", "/k/build",
                                                 "--gen", "g18",
                                                 "--wifi-modules"))
        self.assertIn("kernel", specs)
        module_cmd = " ".join(specs["wifi-modules"]["cmds"][0])
        kernel_cmd = " ".join(specs["kernel"]["cmds"][1])
        self.assertIn(f"--src {Path('/k/linux').resolve()}", module_cmd)
        # The claim is that both stages use one tree and one build directory,
        # so compare the two command lines to each other rather than to a POSIX
        # spelling: Path("/k/build") renders "\k\build" on Windows, and the
        # literal made the loop red on the one workstation that builds images
        # by hand (2026-11-22).
        build_dir = str(Path("/k/build"))
        self.assertIn(f"--build {build_dir}", module_cmd)
        self.assertIn(f"--build {build_dir}", kernel_cmd)
        # the modules stage is opt-in, and --stages naming it is enough
        specs = image_build.stage_specs(args_for("--kernel-src", "/k/linux",
                                                 "--gen", "g18",
                                                 "--stages", "wifi-modules"))
        self.assertIn("wifi-modules", specs)

    def test_the_pmic_modules_stage_is_opt_in_and_feeds_the_rootfs_stage(self):
        # ADR-0044: the POWER key's driver and the SPMI controller it needs
        # reach the image as a second overlay root of the rootfs stage.
        plain = image_build.stage_specs(args_for("--base-image", "base.squashfs"))
        self.assertNotIn("pmic-modules", plain)
        self.assertEqual(" ".join(plain["rootfs"]["cmds"][0]).count("--overlay-root"), 1)
        specs = image_build.stage_specs(args_for("--base-image", "base.squashfs",
                                                 "--kernel-src", "/k/linux",
                                                 "--kbuild", "/k/build",
                                                 "--pmic-modules"))
        names = list(specs)
        self.assertLess(names.index("pmic-modules"), names.index("rootfs"))
        cmd = " ".join(specs["pmic-modules"]["cmds"][0])
        self.assertIn("tools/build/pmic_overlay.py", cmd)
        self.assertIn(f"--kbuild {Path('/k/build')}", cmd)
        self.assertEqual(" ".join(specs["rootfs"]["cmds"][0]).count("--overlay-root"), 2)
        self.assertIn("--overlay-root out/release/pmic-overlay",
                      " ".join(specs["rootfs"]["cmds"][0]))

    def test_the_pmic_modules_stage_names_what_it_needs_from_the_build_dir(self):
        specs = image_build.stage_specs(args_for("--kernel-src", "/k/linux",
                                                 "--stages", "pmic-modules,rootfs"))
        needs = dict(specs["pmic-modules"]["needs"])
        for name in ("drivers/spmi/spmi.ko", "drivers/spmi/spmi-devres.ko",
                     "drivers/spmi/spmi-mtk-pmif.ko", "Module.symvers"):
            self.assertIn("kbuild " + name, needs)
        self.assertIn("--kernel-src", needs)

    def test_the_kernel_stage_uses_the_field_profile_and_passes_it_to_the_gate(self):
        # Two axes since ADR-0041: --profile is the rootfs one, --kernel-profile
        # is the kernel one. The merge names field, the config is named after
        # it, and kernel_build.sh receives it so config_resolved.py runs.
        specs = image_build.stage_specs(args_for("--kernel-src", "/k/linux", "--gen", "g18"))
        merge = " ".join(specs["kernel"]["cmds"][0])
        build = " ".join(specs["kernel"]["cmds"][1])
        self.assertIn("profiles/field.conf", merge)
        self.assertIn("kernel-field.config", merge)
        self.assertIn("--profile configs/kernel/profiles/field.conf", build)

    def test_bundle_requires_the_signed_images(self):
        result = image_build.main(["--version", "5.0.0-alpha.36.dev.6",
                                   "--stages", "bundle", "--out", "out/x",
                                   "--signed-boot-update", "boot-update.img"])
        self.assertEqual(result, 2, "an incomplete stage must fail before running")
        spec = image_build.stage_specs(args_for("--signed-boot", "boot.img",
                                                "--signed-boot-update", "upd.img"))["bundle"]
        joined = " ".join(spec["cmds"][0])
        self.assertIn("update_bundle.py create", joined)
        self.assertIn("--boot", joined)
        self.assertIn("boot.img", joined)

    def test_boot_stops_unsigned_and_names_signing(self):
        spec = image_build.stage_specs(args_for("--kernel-src", "/k", "--gen", "g18"))["boot"]
        self.assertIn("boot-g18-unsigned.img", " ".join(spec["cmds"][0]))
        text = (ROOT / "tools/build/image_build.py").read_text(encoding="utf-8")
        self.assertIn("boot-image-signing.md", text)

    def test_the_generation_is_never_defaulted(self):
        # until 2026-11-25 the default was "g17": a g18 kernel came out named
        # boot-g17, and flash-state, deploy.py and the runbooks read the label.
        for stages in ("kernel", "boot", "update-kernel", "pmic-modules"):
            with self.assertRaises(image_build.PlanError) as ctx:
                image_build.require_gen(args_for("--kernel-src", "/k"), [stages])
            self.assertIn("--gen", str(ctx.exception))
        # and the tool refuses a real run, not only the helper
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools/build/image_build.py"),
             "--version", "5.0.0-alpha.38.dev.7", "--out", "out/x",
             "--kernel-src", "/k", "--stages", "boot", "--plan"],
            capture_output=True, text=True)
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("--gen", result.stderr)
        # a run that touches no kernel input does not need one
        image_build.require_gen(args_for("--kernel-src", "/k"), ["rootfs"])
        self.assertIn("--gen", image_build.needs_for("update-kernel"))
        self.assertIn("--gen", image_build.needs_for("kernel"))

    def test_the_kernel_stage_names_the_generation_and_leaves_the_tree_alone(self):
        # ADR-0046: the script takes --gen and no --mrproper (a generation
        # tree is read-only), and leaves the record the next stages read.
        spec = image_build.stage_specs(args_for("--kernel-src", "/k/linux", "--kbuild", "/k/build",
                                                 "--gen", "g20"))["kernel"]
        build = " ".join(spec["cmds"][1])
        self.assertIn("--gen g20", build)
        self.assertNotIn("--mrproper", build)
        self.assertTrue(spec["outputs"][-1].name == "kernel-build.json")

    def test_a_tree_that_is_not_a_generation_tree_is_refused_at_the_plan(self):
        # the near-miss of 2026-11-28: the base tree as --kernel-src, a label
        # nobody compared. The tree proves itself before anything is planned.
        with tempfile.TemporaryDirectory() as tmp:
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools/build/image_build.py"),
                 "--version", "5.0.0-alpha.38.dev.7", "--out", "out/x",
                 "--kernel-src", tmp, "--gen", "g20", "--stages", "boot", "--plan"],
                capture_output=True, text=True)
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("--kernel-src is refused", result.stderr)
        self.assertIn("not a generation tree", result.stderr)

    def test_the_record_carries_the_kernel_build_block_when_it_can(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / "kernel").mkdir()
            (out / "kernel" / "kernel-build.json").write_text(json.dumps(
                {"gen": "g20", "recipe": "r" * 64, "image": {"sha256": "i" * 64}}), encoding="utf-8")
            block = image_build.kernel_block(out, {"gen": "g20", "recipe": "r" * 64})
            self.assertEqual(block["image"]["sha256"], "i" * 64)
            self.assertIsNone(image_build.kernel_block(out, {"gen": "g20", "recipe": "x" * 64}))
            self.assertIsNone(image_build.kernel_block(Path(tmp) / "absent", None))

    def test_the_update_kernel_is_the_same_kernel_plus_an_initramfs(self):
        # ADR-0041 decision 1: one profile, the initramfs is a build input. The
        # stage consumes the kernel stage's own Image, DTB and merged config, so
        # phase 2 cannot be a different generation from the p25 beside it.
        specs = image_build.stage_specs(args_for("--kernel-src", "/k/linux",
                                                 "--kbuild", "/k/build", "--gen", "g18",
                                                 "--stages", "kernel,boot,update-kernel"))
        env = specs["update-kernel"]["env"]
        out = Path("out/release")
        self.assertEqual(env["BASE_CONFIG"], str(ROOT / out / "kernel-field.config"))
        self.assertEqual(env["PROFILE"], "configs/kernel/profiles/field.conf")
        self.assertEqual(env["DTB"], str(ROOT / out / "kernel"
                                         / "mt6990-fiberhome-lg6151m.dtb"))
        self.assertEqual(specs["boot"]["needs"][0][1],
                         specs["update-kernel"]["needs"][0][1])
        self.assertEqual(env["GEN"], "g18")
        self.assertTrue(env["BUILD"].endswith("-update"),
                        "the update kernel needs its own O= directory")
        # it takes the kernel stage's record: the same tree, the same clock, the same recipe
        self.assertTrue(env["KERNEL_BUILD_JSON"].endswith("kernel-build.json"))
        self.assertIn("kernel-build.json", [label for label, _path in specs["update-kernel"]["needs"]])
        # and it runs after boot, so one run produces both halves of a bundle
        names = image_build.selected(args_for("--stages", "update-kernel,boot"))
        self.assertEqual(names, ["boot", "update-kernel"])


class PlanTests(unittest.TestCase):
    def test_plan_writes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools/build/image_build.py"),
                 "--version", "5.0.0-alpha.36.dev.6", "--out", str(out),
                 "--base-image", str(Path(tmp) / "absent.squashfs"), "--plan", "--json"],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 2, result.stderr)
            plan = json.loads(result.stdout)
            self.assertIn("rootfs: --base-image or --base-root", plan["missing"])
            self.assertFalse(out.exists(), "plan must not create the output directory")

    def test_the_overlay_inputs_come_from_the_owner(self):
        spec = image_build.stage_specs(args_for())["wifi-overlay"]
        labels = [label for label, _path in spec["needs"]]
        self.assertIn("_local/build/source-built-wifi/hostapd-mlo/hostapd", labels)
        self.assertIn("_local/build/source-built-wifi/wifi-modules-g18/mt7996e.ko", labels)

    def test_the_tool_is_registered(self):
        rows = (ROOT / "tools" / "TOOLS.tsv").read_text(encoding="utf-8").splitlines()
        self.assertTrue(any(r.split("\t")[:2] == ["image_build", "tools/build/image_build.py"]
                            for r in rows))

class IdentityTests(unittest.TestCase):
    """The tree state the image carries (ADR-0015).

    `5.0.0-alpha.37.dev.7` shipped with `/etc/v5-release` saying `dirty: false`
    while its bytes were a branch commit's tree: the build report recorded the
    flag and the rootfs stage was never told. `stage_specs` is a pure function of
    its arguments, so "does the stage hear it?" is a host question - and a host
    test is where it belongs.
    """

    def rootfs_cmd(self, dirty: bool) -> list:
        original = image_build.git

        def fake(*a: str) -> str:
            if a[0] == "status":
                return " M src/v5webd/v5webd.c" if dirty else ""
            if a[0] == "show":
                return "1795000000"          # the commit stamp the sbom stage asks for
            return "abc1234"

        image_build.git = fake
        try:
            specs = image_build.stage_specs(args_for("--base-image", "base.squashfs"))
        finally:
            image_build.git = original
        return specs["rootfs"]["cmds"][0]

    def test_a_dirty_tree_is_named_in_the_rootfs_stage(self):
        self.assertIn("--dirty", self.rootfs_cmd(True))

    def test_a_clean_tree_is_not(self):
        self.assertNotIn("--dirty", self.rootfs_cmd(False))

    def test_the_sha_still_rides_along(self):
        cmd = self.rootfs_cmd(False)
        self.assertIn("--git-sha", cmd)
        self.assertEqual(cmd[cmd.index("--git-sha") + 1], "abc1234")


if __name__ == "__main__":
    unittest.main()
