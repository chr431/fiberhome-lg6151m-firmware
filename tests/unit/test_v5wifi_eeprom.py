#!/usr/bin/env python3
"""Host unit tests for rootfs/usr/sbin/v5wifi-eeprom.sh."""
from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "rootfs" / "usr" / "sbin" / "v5wifi-eeprom.sh"
FW_REL = Path("mediatek") / "mt7996" / "mt7992_eeprom_23.bin"
SH = shutil.which("sh")


def build_eeprom(
    *,
    size: int = 7680,
    chip_id: int = 0x7992,
    fem0: int = 0x8B,
    fem1: int = 0x8B,
) -> bytes:
    """Build a synthetic 7,680-byte MT7992 EEPROM fixture in memory."""
    buf = bytearray(size)
    if size >= 2:
        buf[0] = chip_id & 0xFF
        buf[1] = (chip_id >> 8) & 0xFF
    if size >= 10:
        # Recognisable non-zero bytes in the MAC window so we can assert
        # the script's log never reveals offset 0x04..0x09.
        buf[4:10] = b"\x02\xde\xad\xbe\xef\x42"
    if size > 0x197:
        buf[0x196] = fem0
        buf[0x197] = fem1
    return bytes(buf)


@unittest.skipIf(SH is None, "need: sh")
class V5WifiEepromTest(unittest.TestCase):
    def make_venue(self) -> tuple[Path, Path, Path]:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        stage = root / "stage"
        param = root / "fw_path"
        param.write_text("", encoding="utf-8")
        return root, stage, param

    def run_script(
        self, src: Path, stage: Path, param: Path
    ) -> subprocess.CompletedProcess[str]:
        env = dict(
            os.environ,
            V5_WIFI_EEPROM_SRC=str(src),
            V5_WIFI_FW_STAGE=str(stage),
            V5_WIFI_FW_PARAM=str(param),
        )
        return subprocess.run(
            [SH, str(SCRIPT)],
            capture_output=True,
            text=True,
            env=env,
            timeout=10,
        )

    def test_valid_7992_ext_fem_stages_and_sets_firmware_path(self) -> None:
        root, stage, param = self.make_venue()
        blob = build_eeprom(chip_id=0x7992, fem0=0x8B, fem1=0x8B)
        src = root / "e2p"
        src.write_bytes(blob)

        res = self.run_script(src, stage, param)
        self.assertEqual(res.returncode, 0, res.stderr + res.stdout)

        staged = stage / FW_REL
        self.assertTrue(staged.is_file())
        self.assertEqual(staged.read_bytes(), blob)
        self.assertEqual(param.read_text(encoding="utf-8"), str(stage))

        digest = hashlib.sha256(blob).hexdigest()
        self.assertIn(digest, res.stdout)
        self.assertNotIn("deadbeef", res.stdout.lower().replace(":", ""))
        self.assertNotIn("de:ad:be:ef", res.stdout.lower())

    def test_wrong_size_refused_and_clears_stale_stage(self) -> None:
        root, stage, param = self.make_venue()
        stale = stage / FW_REL
        stale.parent.mkdir(parents=True)
        stale.write_bytes(b"stale")

        for bad_size in (7679, 7681, 966656):
            src = root / f"bad_{bad_size}"
            src.write_bytes(build_eeprom(size=bad_size))
            res = self.run_script(src, stage, param)
            self.assertNotEqual(res.returncode, 0)
            self.assertFalse(stale.exists())
            self.assertEqual(param.read_text(encoding="utf-8"), "")

    def test_wrong_chip_id_refused(self) -> None:
        root, stage, param = self.make_venue()
        src = root / "nvcfg_e2p"
        src.write_bytes(build_eeprom(chip_id=0x7990, fem0=0x2B, fem1=0x0B))

        res = self.run_script(src, stage, param)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("chip_id", res.stdout)
        self.assertFalse((stage / FW_REL).exists())
        self.assertEqual(param.read_text(encoding="utf-8"), "")

    def test_wrong_fem_flags_refused(self) -> None:
        root, stage, param = self.make_venue()
        for fem0, fem1 in ((0x08, 0x08), (0x08, 0x8B), (0x8B, 0x08)):
            src = root / f"fem_{fem0:02x}_{fem1:02x}"
            src.write_bytes(build_eeprom(fem0=fem0, fem1=fem1))
            res = self.run_script(src, stage, param)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("fem flags", res.stdout)
            self.assertFalse((stage / FW_REL).exists())
            self.assertEqual(param.read_text(encoding="utf-8"), "")

    def test_missing_source_or_unwritable_param_falls_back(self) -> None:
        root, stage, param = self.make_venue()
        missing = root / "does_not_exist"
        res = self.run_script(missing, stage, param)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("falling back", res.stdout)
        self.assertFalse((stage / FW_REL).exists())

        valid = root / "valid_e2p"
        valid.write_bytes(build_eeprom())
        missing_param = root / "no_such_sysfs_param"
        res2 = self.run_script(valid, stage, missing_param)
        self.assertNotEqual(res2.returncode, 0)
        self.assertFalse((stage / FW_REL).exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
