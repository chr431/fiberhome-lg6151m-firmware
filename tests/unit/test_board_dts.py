"""The board DT: pinned, tracked, and composed solely via v6-overlay.patch."""

import pytest

pytestmark = pytest.mark.needs('patch')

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
PATCH_DIR = ROOT / "openwrt" / "target" / "mt6990" / "patches-6.18"
V6_OVERLAY = ROOT / "openwrt" / "kernel" / "dts" / "v6-overlay.patch"
SUBPATH = Path("arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dts")
DTS_HEADER = "+++ b/" + SUBPATH.as_posix()
# The file V6 builds from: the converged tracked base (with root=/dev/mmcblk0p24
# placeholder for dual-slot A/B) + openwrt/kernel/dts/v6-overlay.patch.
AS_BUILT = "7b015f666a60fd79821173ebd43a6f286ce86cf3f81c4a248f751b20edac04d3"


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

    def test_no_kernel_patch_touches_the_board_dt(self):
        carriers = {p.name for p in PATCH_DIR.glob("*.patch")
                    if DTS_HEADER in p.read_text(encoding="utf-8")}
        self.assertEqual(carriers, set(),
                         "board DT changes belong in board/lg6151m/ or openwrt/kernel/dts/v6-overlay.patch")

    def test_the_v6_overlay_composes_to_the_same_dt(self):
        """The V6 tree gets the board DT through one overlay patch, and its
        composition hash matches AS_BUILT."""
        if shutil.which("patch") is None:
            self.skipTest("no patch(1) on this host: the composition needs it")
        self.assertTrue(V6_OVERLAY.is_file(), "the V6 DT overlay is missing")
        tree = Path("target") / "linux" / "mediatek" / "dts" / DTS.name
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp) / tree
            work.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(DTS, work)
            done = subprocess.run(
                ["patch", "-p1", "-s", "-N", "--no-backup-if-mismatch",
                 "-d", tmp, "-i", str(V6_OVERLAY)],
                capture_output=True, text=True, check=False)
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
            self.assertEqual(dts_hash(work.read_bytes()), AS_BUILT)

    def test_the_board_dt_is_the_only_tracked_dt(self):
        """The tree's DT is composed at prepare time from this one file and the
        overlay, so a second tracked DT anywhere is the drift ADR-0062
        decision 5 forbids (roadmap PR-4.2: no .dts under openwrt/)."""
        tracked = subprocess.run(["git", "-C", str(ROOT), "ls-files"],
                                 capture_output=True, text=True, check=False)
        if tracked.returncode != 0:
            self.skipTest("git cannot list the tracked files here")
        dts_files = sorted(name for name in tracked.stdout.split() if name.endswith(".dts"))
        self.assertEqual(dts_files, ["board/lg6151m/mt6990-fiberhome-lg6151m.dts"])


if __name__ == "__main__":
    unittest.main()
