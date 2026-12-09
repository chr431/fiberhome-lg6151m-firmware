"""Host-only checks for tools/build/pmic_overlay.py (the image's PMIC modules).

The real modules need a kernel build; what any host can prove is the tool's
contract: the four modules land where S06v5pmic loads them - and the boot
script, run against the staged tree, asks insmod for exactly those - a module
built for another kernel is refused before anything is staged, a symbol nothing
provides is refused, and a build directory without the SPMI config is refused.
The venue fakes the kernel build, `nm` and `insmod`.
"""
from __future__ import annotations

import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "build" / "pmic_overlay.py"
BOOT_SCRIPT = ROOT / "rootfs" / "etc" / "rc.d" / "S06v5pmic"
RELEASE = "6.18.44-v5"
GEN = "g7"
RECIPE = "2" * 64
# Where the overlay must put each module for the boot script to find it: the
# dependency chain, then the POWER key's driver on top of it.
BOOT_PATHS = (
    "kernel/drivers/spmi/spmi.ko",
    "kernel/drivers/spmi/spmi-devres.ko",
    "kernel/drivers/spmi/spmi-mtk-pmif.ko",
    "kernel/drivers/input/misc/mt6361-pwrkey.ko",
)

spec = importlib.util.spec_from_file_location("pmic_overlay", TOOL)
pmic_overlay = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pmic_overlay)

# stands in for aarch64-linux-gnu-nm: the venue's .ko are text files whose
# lines are the symbols ("D name" defined, "U name" needed)
FAKE_NM = """#!/usr/bin/env python3
import sys
flag, path = sys.argv[1], sys.argv[3]
want = "U " if "--undefined-only" in flag else "D "
for line in open(path, encoding="utf-8"):
    if line.startswith(want):
        print("0000000000000000 " + line[2:].strip())
"""


class PmicOverlayTests(unittest.TestCase):
    def setUp(self):
        self.base = Path(tempfile.mkdtemp(prefix="v5-pmic-overlay-test-"))
        self.kbuild = self.base / "kbuild"
        (self.kbuild / "drivers" / "spmi").mkdir(parents=True)
        (self.kbuild / "include" / "config").mkdir(parents=True)
        (self.kbuild / ".config").write_text("CONFIG_SPMI=m\nCONFIG_SPMI_MTK_PMIF=m\n",
                                             encoding="utf-8")
        (self.kbuild / "include" / "config" / "kernel.release").write_text(RELEASE + "\n",
                                                                           encoding="utf-8")
        (self.kbuild / "Module.symvers").write_text(
            "0x1\tkmalloc\tvmlinux\tEXPORT_SYMBOL\n"
            "0x2\tspmi_controller_alloc\tvmlinux\tEXPORT_SYMBOL_GPL\n"
            "0x3\tspmi_ext_register_readl\tvmlinux\tEXPORT_SYMBOL_GPL\n", encoding="utf-8")
        self.nm = self.base / "fake-nm"
        self.nm.write_text(FAKE_NM, encoding="utf-8")
        self.nm.chmod(0o755)
        self.put("spmi.ko", ["U kmalloc", "D spmi_controller_alloc"])
        self.put("spmi-devres.ko", ["U spmi_controller_alloc", "D devm_spmi_controller_alloc"])
        self.put("spmi-mtk-pmif.ko", ["U devm_spmi_controller_alloc", "D spmi_mtk_pmif_driver"])
        self.pwrkey = self.base / "mt6361-pwrkey.ko"
        self.pwrkey.write_text(self.text(["U spmi_ext_register_readl"]), encoding="utf-8")
        # the directory is a generation's: stamped by kernel_build.sh, its
        # Image the one the registry names (tools/build/kernel_modules.py)
        self.repo = self.base / "repo"
        image = self.kbuild / "arch/arm64/boot/Image"
        image.parent.mkdir(parents=True)
        image.write_bytes(b"the kernel these modules were built with\n")
        pmic_overlay.ki.write_registry(self.repo, [{
            "gen": GEN, "status": "staged", "clock": "commit", "recipe": RECIPE,
            "image_sha256": pmic_overlay.sha256(image), "dtb_sha256": "0" * 64,
            **{name: "1" * 64 for name in pmic_overlay.ki.PARTS}}])
        (self.kbuild / pmic_overlay.ki.KBUILD_STAMP).write_text(
            json.dumps({"gen": GEN, "recipe": RECIPE}), encoding="utf-8")

    def tearDown(self):
        import shutil
        shutil.rmtree(self.base, ignore_errors=True)

    @staticmethod
    def text(symbols: list[str], release: str = RELEASE) -> str:
        return "vermagic=%s SMP mod_unload aarch64\n" % release + "".join(s + "\n" for s in symbols)

    def put(self, name: str, symbols: list[str], release: str = RELEASE) -> None:
        (self.kbuild / "drivers" / "spmi" / name).write_text(self.text(symbols, release),
                                                             encoding="utf-8")

    def run_tool(self, out: Path, *extra: str) -> subprocess.CompletedProcess:
        if os.name != "posix":
            self.skipTest("the fake nm is a script: needs a POSIX exec")
        return subprocess.run(
            [sys.executable, str(TOOL), "--kbuild", str(self.kbuild), "--out", str(out),
             "--repo", str(self.repo), "--gen", GEN,
             "--pwrkey", str(self.pwrkey), "--nm", str(self.nm), *extra],
            capture_output=True, text=True, timeout=60)

    def load_with_boot_script(self, modules: Path) -> list[str]:
        """Run S06v5pmic against the staged tree; return what it asked insmod for."""
        sh = shutil.which("sh")
        if sh is None:
            self.skipTest("the boot script is run under a POSIX sh")
        record, log = self.base / "loaded", self.base / "boot.log"
        stub = self.base / "insmod"
        stub.write_text('#!/bin/sh\nprintf "%s\\n" "$(basename "$1")" >> "$RECORD"\n',
                        encoding="utf-8", newline="\n")
        stub.chmod(0o755)
        env = {"PATH": os.environ.get("PATH", ""), "V5_MODULES": str(modules),
               "V5_LOG": str(log), "V5_INSMOD": str(stub), "RECORD": str(record)}
        result = subprocess.run([sh, str(BOOT_SCRIPT)], env=env, capture_output=True,
                                text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("POWER key is read", log.read_text(encoding="utf-8"),
                      "the step did not report the key as readable")
        return record.read_text(encoding="utf-8").split()

    def test_the_four_modules_land_where_the_boot_script_loads_them(self):
        out = self.base / "overlay"
        result = self.run_tool(out)
        self.assertEqual(result.returncode, 0, result.stderr)
        modules = out / "lib" / "modules" / RELEASE
        for rel in BOOT_PATHS:
            self.assertTrue((modules / rel).is_file(), rel)
            self.assertEqual((modules / rel).stat().st_mode & 0o777, 0o644, rel)
        self.assertEqual(self.load_with_boot_script(modules),
                         [Path(rel).name for rel in BOOT_PATHS],
                         "the boot script does not load the staged tree in chain order")
        manifest = json.loads((out / pmic_overlay.MANIFEST).read_text(encoding="utf-8"))
        self.assertEqual(manifest["format"], "v5.pmic-modules.v1")
        self.assertEqual(manifest["kernel_release"], RELEASE)
        self.assertEqual(len(manifest["modules"]), 4)
        self.assertFalse(Path(str(out) + ".work").exists(), "the work directory stayed behind")

    def test_the_same_inputs_give_the_same_overlay(self):
        first, second = self.base / "one", self.base / "two"
        self.assertEqual(self.run_tool(first).returncode, 0)
        self.assertEqual(self.run_tool(second).returncode, 0)
        digest = lambda p: sorted((str(f.relative_to(p)), pmic_overlay.sha256(f))
                                  for f in p.rglob("*") if f.is_file())
        self.assertEqual(digest(first), digest(second))

    def test_a_module_built_for_another_kernel_is_refused_and_nothing_is_staged(self):
        self.put("spmi-mtk-pmif.ko", ["U devm_spmi_controller_alloc"], release="6.18.43-v5")
        out = self.base / "overlay"
        result = self.run_tool(out)
        self.assertEqual(result.returncode, 1)
        self.assertIn("not built for kernel", result.stderr)
        self.assertFalse(out.exists(), "a refused set left files behind")

    def test_a_symbol_nothing_provides_is_refused(self):
        self.pwrkey.write_text(self.text(["U spmi_ext_register_readl", "U no_such_symbol"]),
                               encoding="utf-8")
        out = self.base / "overlay"
        result = self.run_tool(out)
        self.assertEqual(result.returncode, 1)
        self.assertIn("nothing provides", result.stderr)
        self.assertFalse(out.exists())

    def test_a_build_without_the_spmi_config_is_refused(self):
        (self.kbuild / ".config").write_text("# CONFIG_SPMI is not set\n", encoding="utf-8")
        result = self.run_tool(self.base / "overlay")
        self.assertEqual(result.returncode, 1)
        self.assertIn("CONFIG_SPMI=m", result.stderr)

    def test_the_tool_needs_a_source_tree_or_a_built_driver(self):
        if os.name != "posix":
            self.skipTest("the fake nm is a script: needs a POSIX exec")
        result = subprocess.run(
            [sys.executable, str(TOOL), "--kbuild", str(self.kbuild), "--out",
             str(self.base / "overlay"), "--repo", str(self.repo), "--gen", GEN,
             "--nm", str(self.nm)],
            capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 1)
        self.assertIn("--kernel-src", result.stderr)

    def test_a_build_directory_of_another_kernel_is_refused(self):
        # vermagic still matches: every build of this tree says 6.18.44-v5.
        # The Image in the directory is not the registry's, so nothing ships.
        (self.kbuild / "arch/arm64/boot/Image").write_bytes(b"another kernel\n")
        out = self.base / "overlay"
        result = self.run_tool(out)
        self.assertEqual(result.returncode, 1)
        self.assertIn("not the kernel of this generation", result.stderr)
        self.assertFalse(out.exists(), "a refused set left files behind")

    def test_an_unstamped_build_directory_is_refused(self):
        (self.kbuild / pmic_overlay.ki.KBUILD_STAMP).unlink()
        out = self.base / "overlay"
        result = self.run_tool(out)
        self.assertEqual(result.returncode, 1)
        self.assertIn("not stamped", result.stderr)
        self.assertFalse(out.exists())


if __name__ == "__main__":
    unittest.main()
