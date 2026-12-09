"""tools/build/kernel_modules.py - a module ships only from the build that made the Image (ADR-0046 T8).

The PMIC modules were tied to their kernel by `vermagic=6.18.44-v5`, a string
every build of every tree of this kernel carries. What is proved here, in a
venue that is a build directory in miniature: a module is shipped from a
stamped directory whose recipe is the registry's and whose Image is the one
the registry names, and each of the three missing refuses with nothing
staged.
"""
from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import kernel_identity as ki  # noqa: E402

TOOL = ROOT / "tools" / "build" / "kernel_modules.py"
RELEASE = "6.18.44-v5"
GEN = "g7"
RECIPE = "3" * 64


class ModulesTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="v5-kernel-modules-")
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.repo = self.home / "repo"
        self.kbuild = self.home / "kbuild"
        self.out = self.home / "overlay"
        image = self.kbuild / "arch/arm64/boot/Image"
        image.parent.mkdir(parents=True)
        image.write_bytes(b"the kernel\n")
        release = self.kbuild / "include/config/kernel.release"
        release.parent.mkdir(parents=True)
        release.write_text(RELEASE + "\n", encoding="utf-8")
        self.module = self.kbuild / "drivers/spmi/spmi.ko"
        self.module.parent.mkdir(parents=True)
        self.module.write_bytes(b"vermagic=" + RELEASE.encode() + b" SMP mod_unload aarch64\nELF, a module\n")
        self.stamp = {"gen": GEN, "recipe": RECIPE, "tree": "/root/v5/kernel/" + GEN, "tree_commit": "c" * 40}
        self.write_stamp()
        self.row = {"gen": GEN, "status": "staged", "clock": "commit", "recipe": RECIPE,
                    "image_sha256": hashlib.sha256(image.read_bytes()).hexdigest(),
                    "dtb_sha256": "d" * 64, **{name: "1" * 64 for name in ki.PARTS}}
        self.write_registry()

    def write_stamp(self) -> None:
        (self.kbuild / ki.KBUILD_STAMP).write_text(json.dumps(self.stamp), encoding="utf-8")

    def write_registry(self) -> None:
        ki.write_registry(self.repo, [self.row])

    def ship(self) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, str(TOOL), "--repo", str(self.repo), "ship", "--gen", GEN,
                               "--kbuild", str(self.kbuild), "--module", "spmi.ko", "--out", str(self.out)],
                              capture_output=True, text=True)

    def test_a_stamped_build_of_the_generation_ships_with_its_record(self):
        result = self.ship()
        self.assertEqual(result.returncode, 0, result.stderr)
        staged = self.out / "lib" / "modules" / RELEASE / "kernel/drivers/spmi/spmi.ko"
        self.assertEqual(staged.read_bytes(), self.module.read_bytes())
        manifest = json.loads((self.out / "v5-modules-spmi.json").read_text(encoding="utf-8"))
        self.assertEqual((manifest["gen"], manifest["recipe"], manifest["kernel_release"]),
                         (GEN, RECIPE, RELEASE))
        self.assertEqual(manifest["modules"][0]["sha256"], hashlib.sha256(staged.read_bytes()).hexdigest())

    def test_an_unstamped_build_directory_is_refused(self):
        (self.kbuild / ki.KBUILD_STAMP).unlink()
        result = self.ship()
        self.assertEqual(result.returncode, 1)
        self.assertIn("not stamped", result.stderr)
        self.assertFalse(self.out.exists(), "a refusal staged nothing")

    def test_a_directory_stamped_for_another_recipe_is_refused(self):
        self.stamp["recipe"] = "4" * 64
        self.write_stamp()
        result = self.ship()
        self.assertEqual(result.returncode, 1)
        self.assertIn("stamped for", result.stderr)
        self.assertFalse(self.out.exists())

    def test_an_image_that_is_not_the_registry_s_is_refused(self):
        (self.kbuild / "arch/arm64/boot/Image").write_bytes(b"another kernel\n")
        result = self.ship()
        self.assertEqual(result.returncode, 1)
        self.assertIn("not the kernel of this generation", result.stderr)
        self.assertFalse(self.out.exists())

    def test_a_module_built_for_another_kernel_is_refused(self):
        self.module.write_bytes(b"vermagic=6.18.43-v5 SMP mod_unload aarch64\n")
        result = self.ship()
        self.assertEqual(result.returncode, 1)
        self.assertIn("not built for kernel", result.stderr)
        self.assertFalse(self.out.exists())

    def test_the_tool_is_registered(self):
        rows = (ROOT / "tools" / "TOOLS.tsv").read_text(encoding="utf-8").splitlines()
        self.assertTrue(any(r.split("\t")[:2] == ["kernel_modules", "tools/build/kernel_modules.py"]
                            for r in rows))


if __name__ == "__main__":
    unittest.main()
