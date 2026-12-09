"""The board DT: pinned, tracked, and composable from patches/kernel/ (ADR-0023).

The oracle is the file the g19 kernel is built from. Until g18 it was the file
`boot-g17` was built from and the compiled DT was byte-identical to `boot-g17.dtb`
(audit 2026-11-24, section 5.2); g18 changes two things on purpose - the three
lab bootargs are gone, and the two PHYs carry the vendor's reset GPIOs - and
g19 one more, the Reset key's node (ADR-0043) - so the composed hash moved
with each and the DTB with it. A failure here means the DT and the
patches that compose with it have drifted apart, which is how the p26 root
cmdline went missing once already.
"""
import hashlib
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "board" / "lg6151m"
DTS = BOARD / "mt6990-fiberhome-lg6151m.dts"
PIN = BOARD / "dts.sha256"
PATCH_DIR = ROOT / "patches" / "kernel"
SUBPATH = Path("arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dts")
# The only patches allowed to change the DT: 0010's Type-C node and dr_mode and
# 0012's pwmleds compatible. 0005's SGMII lane rewrite moved into the base DTS on
# 2026-11-25. A new carrier is a finding until it is added here and to ADR-0023.
DTS_PATCHES = (
    "0010-dts-lg6151m-typec-device-mode.patch",
    "0012-dts-lg6151m-pwm-leds-compatible.patch",
)
DTS_HEADER = "+++ b/" + SUBPATH.as_posix()
# The file g26 is built from: the tracked base (with root=/dev/mmcblk0p24
# placeholder for dual-slot A/B, ADR-0050) + the two DT patches.
AS_BUILT = "fa2bf10d49a4e1c5077aea4172f5628f5c5aedc32d7b9a55c212957424178832"


def dts_hash(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class BoardDtsTest(unittest.TestCase):
    def test_the_tracked_file_matches_its_pin(self):
        rows = [ln.split() for ln in PIN.read_text(encoding="utf-8").splitlines()
                if ln.strip() and not ln.lstrip().startswith("#")]
        self.assertEqual(len(rows), 1, "dts.sha256 must hold exactly one pin")
        want, name = rows[0][0], rows[0][1].lstrip("*")
        self.assertEqual(name, DTS.name)
        self.assertTrue(DTS.is_file(), "the board DT is missing from board/lg6151m")
        self.assertEqual(dts_hash(DTS.read_bytes()), want)

    def test_the_base_carries_the_p24_root_placeholder(self):
        """ADR-0050: LK kcmdline_subst rewrites root=/dev/mmcblk0p24 to p26
        on slot A and p39 on slot B so one signed boot.img works on both slots."""
        self.assertIn("root=/dev/mmcblk0p24 rootwait rootfstype=squashfs",
                      DTS.read_text(encoding="utf-8"))

    def test_only_the_documented_patches_touch_the_dt(self):
        carriers = {p.name for p in PATCH_DIR.glob("*.patch")
                    if DTS_HEADER in p.read_text(encoding="utf-8")}
        self.assertEqual(carriers, set(DTS_PATCHES))

    def test_base_plus_patches_is_the_file_the_box_runs(self):
        if shutil.which("patch") is None:
            self.skipTest("no patch(1) on this host: the composition needs it")
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp) / SUBPATH
            work.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(DTS, work)
            for name in DTS_PATCHES:
                subprocess.run(
                    ["patch", "-p1", "-N", "--no-backup-if-mismatch",
                     "-d", tmp, "-i", str(PATCH_DIR / name)],
                    capture_output=True, text=True, check=False)
            rejects = sorted(p.name for p in Path(tmp).rglob("*.rej"))
            self.assertEqual(rejects, [], "a hunk no longer applies to the tracked DT")
            self.assertEqual(dts_hash(work.read_bytes()), AS_BUILT)


if __name__ == "__main__":
    unittest.main()
