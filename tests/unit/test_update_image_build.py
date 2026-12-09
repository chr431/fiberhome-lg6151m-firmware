"""tools/build/update_image_build.sh - the update kernel's build contract.

The kernel build itself is a session's work with real artifacts and belongs
to the evidence directory, not the unit suite; what these tests pin is the
contract around it: the initramfs carries its own busybox, usign and public
key (phase 2 never depends on anything it is about to overwrite), the cpio
is deterministic, the kernel config delta is INITRAMFS_SOURCE and nothing
else, the pack goes through bootimg.py, and MTK signing stays a separate
step per boot-image-signing.md.
"""
from __future__ import annotations

import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/build/update_image_build.sh"
INIT = ROOT / "configs/update/update-init.sh"
SH = shutil.which("sh")


class UpdateImageBuildContract(unittest.TestCase):
    def setUp(self):
        self.text = SCRIPT.read_text(encoding="utf-8")

    def test_syntax(self):
        if SH is None:
            self.skipTest("no POSIX sh available")
        result = subprocess.run([SH, "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_initramfs_is_self_contained(self):
        self.assertIn('"$IR/bin/busybox"', self.text)
        self.assertIn('"$IR/usr/bin/usign"', self.text)
        self.assertIn('"$IR/etc/keys/update.pub"', self.text)
        self.assertIn("configs/update/update-init.sh", self.text)
        # /init lands at the archive root as an executable
        self.assertIn('install -m 0755 "$REPO/configs/update/update-init.sh" "$IR/init"', self.text)
        # and the unpacker needs /bin/sh before any --install can run
        self.assertIn('ln -sf busybox "$IR/bin/sh"', self.text)

    def test_the_cpio_is_deterministic(self):
        self.assertIn("LC_ALL=C sort -z", self.text)
        self.assertIn("--owner=0:0", self.text)
        self.assertIn("--reproducible", self.text)
        self.assertIn("gzip -9n", self.text)

    def test_the_kernel_delta_is_only_the_initramfs(self):
        # the sed rewrites exactly one line; the test refuses a script whose
        # delta grows past INITRAMFS_SOURCE
        self.assertIn("CONFIG_INITRAMFS_SOURCE=", self.text)
        self.assertEqual(self.text.count("sed -e"), 1)

    def test_signing_stays_separate(self):
        self.assertIn("boot-update-unsigned.img", self.text)
        self.assertNotIn("sign_flow", self.text)
        self.assertIn("docs/reference/boot-image-signing.md", self.text)

    def test_the_config_is_written_on_every_run(self):
        # A reused BUILD directory kept the previous generation's .config: the
        # 2026-11-20 tree outlived the g17 -> g18 profile change, so a rebuild
        # silently produced the old kernel (2026-11-25).
        self.assertNotIn('if [ ! -f "$BUILD/.config" ]', self.text)
        self.assertIn('"$BASE_CONFIG" > "$BUILD/.config"', self.text)

    def test_it_records_its_identity(self):
        # bootimg's report names paths; only this record can say which config
        # and which generation the kernel came from.
        self.assertIn("update-image.json", self.text)
        self.assertIn("v5.update-image.v1", self.text)
        self.assertIn("kernel_release", self.text)
        self.assertIn('"dtb"', self.text)

    def test_the_profile_gate_runs_when_a_profile_is_named(self):
        # the same gate the slot A kernel passes: a symbol the profile asks for
        # and olddefconfig drops must fail here, not at boot.
        self.assertIn('config_resolved.py" --requested "$PROFILE"', self.text)
        self.assertIn('if [ -n "$PROFILE" ]', self.text)

    def test_the_size_budget_is_reported_and_enforced(self):
        # p25 is 32 MiB and an unsigned image keeps 10% margin (ADR-0041):
        # Image + initramfs has to be measured, not assumed.
        self.assertIn('"footprint"', self.text)
        self.assertIn("initramfs_embedded", self.text)
        self.assertIn("32 * 1024 * 1024 * 0.9", self.text)
        self.assertIn("sys.exit(3)", self.text)

    def test_it_never_builds_in_the_shared_tree(self):
        self.assertIn("BUILD=${BUILD:-/root/v5-kbuild-update}", self.text)
        self.assertIn("O=\"$BUILD\"", self.text)
        # mrproper may be mentioned (as the hazard to avoid), never invoked
        for line in self.text.splitlines():
            code = line.split("#", 1)[0]
            self.assertNotIn("mrproper", code, line)


if __name__ == "__main__":
    unittest.main()
