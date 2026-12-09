"""S06v5pmic, run for real (ADR-0044).

The step that loads the SPMI controller and the POWER key's driver is a
BusyBox sh script, so its host test executes it under a POSIX sh against a
/lib/modules of its own making: the script takes V5_* overrides for exactly
this venue (V5_LOG, V5_INSMOD, V5_MODULES), so the test runs the artifact
and not a copy of it.

What these tests hold: the four modules load in dependency order, each by the
path the overlay stages it at, and the log says the key is read; a missing
module stops the chain at its own place (the key's driver is never loaded on a
controller that is not there); an image without the modules costs one shell and
exits zero; a failed insmod exits zero too, because a POWER key that cannot be
read must never cost the boot; and a module the kernel already lists is not
insmod'ed a second time - the script's own `load` helper is called here, with
/proc/modules as the answer it has on this box.

The venue needs a POSIX exec (the stub insmod is a script); a host without
one skips the behavioural cases. That a boot step never starts a second
supervisor is test_boot_order.py's rule, held for every rc.d script at once.

ADR-0014's boundary is untouched: nothing here writes a register or the
bootctrl partition; the modules themselves are read-only probes
(test_pmic_module.py holds that).
"""
from __future__ import annotations

import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _update_harness import find_sh  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "rootfs/etc/rc.d/S06v5pmic"
# The paths, in the order the dependency chain needs them: spmi-devres carries
# devm_spmi_controller_alloc (the controller calls it), and the pwrkey driver
# reaches the PMIC through the controller.
LOADED_PATHS = (
    "kernel/drivers/spmi/spmi.ko",
    "kernel/drivers/spmi/spmi-devres.ko",
    "kernel/drivers/spmi/spmi-mtk-pmif.ko",
    "kernel/drivers/input/misc/mt6361-pwrkey.ko",
)

STUB = """#!/bin/sh
# the venue's insmod: records the module it was handed, and fails for FAIL's
printf '%s\\n' "$1" >> "$RECORD"
[ "$(basename "$1")" = "${FAIL:-}" ] && exit 1
exit 0
"""


class S06Tests(unittest.TestCase):
    def setUp(self):
        self.sh = find_sh()
        if self.sh is None or os.name != "posix":
            self.skipTest("a POSIX exec: the stub insmod is a script")
        self.script = SCRIPT.read_text(encoding="utf-8")
        self.base = Path(tempfile.mkdtemp(prefix="v5-s06-test-"))
        self.mods = self.base / "modules"
        for rel in LOADED_PATHS:
            (self.mods / rel).parent.mkdir(parents=True, exist_ok=True)
            (self.mods / rel).write_text("module\n", encoding="utf-8", newline="\n")
        self.stub = self.base / "insmod"
        self.stub.write_text(STUB, encoding="utf-8", newline="\n")
        self.stub.chmod(self.stub.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        self.log = self.base / "boot.log"
        self.record = self.base / "insmod.order"

    def tearDown(self):
        import shutil
        shutil.rmtree(self.base, ignore_errors=True)

    def env(self, modules: Path | None = None, fail: str = "") -> dict[str, str]:
        return {"PATH": os.environ.get("PATH", ""), "V5_LOG": str(self.log),
                "V5_INSMOD": str(self.stub), "RECORD": str(self.record), "FAIL": fail,
                "V5_MODULES": str(self.mods if modules is None else modules)}

    def run_step(self, modules: Path | None = None, fail: str = "") -> tuple[int, str]:
        result = subprocess.run([self.sh, str(SCRIPT)], env=self.env(modules, fail),
                                capture_output=True, text=True, timeout=60)
        return result.returncode, self.boot_log()

    def boot_log(self) -> str:
        return self.log.read_text(encoding="utf-8") if self.log.exists() else ""

    def loaded(self) -> list[str]:
        """The modules the stub insmod was handed, relative to the venue's root."""
        if not self.record.exists():
            return []
        prefix = str(self.mods) + "/"
        return [line[len(prefix):] if line.startswith(prefix) else line
                for line in self.record.read_text(encoding="utf-8").split()]

    @staticmethod
    def kernel_modules() -> list[str]:
        """The module names /proc/modules lists - the guard's own answer."""
        listing = Path("/proc/modules")
        if not listing.exists():
            return []
        return [line.split()[0] for line in listing.read_text(encoding="utf-8").splitlines()
                if line.strip()]

    def load_helper(self) -> str:
        """The script's own variable setup and load helpers, up to its load chain."""
        head, anchor, _chain = self.script.partition("\nif load ")
        self.assertTrue(anchor, "S06v5pmic no longer ends with its load chain")
        return head

    def test_the_four_load_in_dependency_order_and_the_log_says_so(self):
        rc, text = self.run_step()
        self.assertEqual(rc, 0)
        self.assertEqual(self.loaded(), list(LOADED_PATHS))
        self.assertIn("pmic: the POWER key is read by v5keyd", text)

    def test_a_failed_controller_stops_the_chain_before_the_key_driver(self):
        rc, text = self.run_step(fail="spmi-mtk-pmif.ko")
        self.assertEqual(rc, 0, "a failed insmod must not cost the boot")
        self.assertEqual(self.loaded(), list(LOADED_PATHS[:3]))
        self.assertIn("insmod spmi-mtk-pmif FAILED", text)
        self.assertIn("pmic: the POWER key is not read on this boot", text)

    def test_an_image_without_the_modules_costs_one_shell(self):
        rc, text = self.run_step(modules=self.base / "nothing")
        self.assertEqual(rc, 0)
        self.assertEqual(self.loaded(), [])
        self.assertIn("spmi.ko not packaged", text)
        self.assertIn("pmic: the POWER key is not read on this boot", text)

    def test_a_module_the_kernel_lists_is_not_loaded_again(self):
        """The guard's answer is /proc/modules: what it lists is not insmod'ed.

        A kernel with no loadable modules lists nothing, so nothing can be
        loaded already; that venue proves the other half - the same call does
        reach insmod when the kernel does not list the name.
        """
        listed = self.kernel_modules()
        name = listed[0] if listed else "v5-absent-module"
        rel = "kernel/drivers/spmi/%s.ko" % name
        (self.mods / rel).write_text("module\n", encoding="utf-8", newline="\n")
        result = subprocess.run([self.sh, "-c", self.load_helper() + '\nload "$1"\nexit $?\n',
                                 "load", rel], env=self.env(),
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.loaded(), [] if listed else [rel],
                         "%s: insmod ran for a module the kernel already lists" % name
                         if listed else "the guard stopped a module the kernel does not list")
        if listed:
            self.assertIn("%s already loaded" % name, self.boot_log())


if __name__ == "__main__":
    unittest.main()
