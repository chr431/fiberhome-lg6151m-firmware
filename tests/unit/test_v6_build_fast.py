#!/usr/bin/env python3
"""Host unit tests for openwrt/scripts/v6_build_fast.sh."""
from __future__ import annotations

import pytest

pytestmark = [pytest.mark.docs, pytest.mark.needs('sh')]


import hashlib
import os
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "openwrt" / "scripts" / "v6_build_fast.sh"


class V6BuildFastTests(unittest.TestCase):
    def test_syntax_and_help(self) -> None:
        r_syn = subprocess.run(["bash", "-n", str(SCRIPT)], capture_output=True, text=True, timeout=10)
        self.assertEqual(r_syn.returncode, 0, r_syn.stderr)
        r_help = subprocess.run(["bash", str(SCRIPT), "--help"], capture_output=True, text=True, timeout=10)
        self.assertEqual(r_help.returncode, 0, r_help.stderr)
        self.assertIn("--sysupgrade", r_help.stdout)
        self.assertIn("--audit", r_help.stdout)

    def test_check_toolchain_refuses_missing_lock(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            env = os.environ.copy()
            env["STAGE_DIR"] = td
            env["TOOLCHAIN_LOCK"] = str(Path(td) / "missing.lock")
            env["LG_SKIP_CROSS_CHECK"] = "1"
            r = subprocess.run(["bash", str(SCRIPT), "--check-toolchain"],
                               env=env, capture_output=True, text=True, timeout=10)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("missing", r.stderr)

    def test_sysupgrade_pack_deterministic_and_verified(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            stage = td_p / "stage"
            stage.mkdir()
            boot = stage / "boot-v6.img"
            rootfs = stage / "rootfs-v6.squashfs"
            boot.write_bytes(b"ANDROID!" + b"\x00" * 4088)
            rootfs.write_bytes(b"hsqs" + b"\x00" * 4092)

            skey = td_p / "update.key"
            pkey = td_p / "update.pub"
            skey.write_text("untrusted comment: test\n", encoding="utf-8")
            pkey.write_text("untrusted comment: test\n", encoding="utf-8")

            usign = td_p / "usign"
            usign.write_text(
                '#!/bin/sh\n'
                'mode="" msg="" sig=""\n'
                'while [ $# -gt 0 ]; do\n'
                '  case "$1" in\n'
                '    -S) mode=sign ;;\n'
                '    -V) mode=verify ;;\n'
                '    -m) shift; msg=$1 ;;\n'
                '    -x) shift; sig=$1 ;;\n'
                '  esac\n'
                '  shift\n'
                'done\n'
                'if [ "$mode" = sign ]; then printf "untrusted comment: sig\\nAAAA\\n" > "$sig"; exit 0; fi\n'
                '[ -f "$sig" ] && [ -f "$msg" ] && exit 0\n',
                encoding="utf-8",
            )
            usign.chmod(0o755)

            out1 = td_p / "out1.tar"
            out2 = td_p / "out2.tar"
            env = os.environ.copy()
            env.update({
                "STAGE_DIR": str(stage),
                "SIGN_KEY": str(skey),
                "PUB_KEY": str(pkey),
                "USIGN_BIN": str(usign),
                "LG_V6_VERSION": "6.0.0-alpha.1",
            })
            r1 = subprocess.run(["bash", str(SCRIPT), "--sysupgrade", "--out", str(out1)],
                                env=env, capture_output=True, text=True, timeout=15)
            self.assertEqual(r1.returncode, 0, r1.stderr)
            r2 = subprocess.run(["bash", str(SCRIPT), "--sysupgrade", "--out", str(out2)],
                                env=env, capture_output=True, text=True, timeout=15)
            self.assertEqual(r2.returncode, 0, r2.stderr)
            self.assertEqual(out1.read_bytes(), out2.read_bytes(), "sysupgrade tar must be deterministic")

            with tarfile.open(out1, "r") as tf:
                names = [m.name for m in tf.getmembers()]
                self.assertEqual(sorted(names), ["CONTROL", "CONTROL.sig", "boot.img", "rootfs.squashfs"])
                ctrl = tf.extractfile("CONTROL").read().decode("utf-8")
                self.assertIn("format=lg6151m-sysupgrade-v1", ctrl)
                self.assertIn("version=6.0.0-alpha.1", ctrl)
                self.assertIn(f"boot_sha256={hashlib.sha256(boot.read_bytes()).hexdigest()}", ctrl)

            # With no LG_V6_VERSION the pack names the root VERSION, so an image and
            # `lg6151m-upgrade status` cannot disagree (ADR-0060 D11).
            out3 = td_p / "out3.tar"
            env.pop("LG_V6_VERSION")
            r3 = subprocess.run(["bash", str(SCRIPT), "--sysupgrade", "--out", str(out3)],
                                env=env, capture_output=True, text=True, timeout=15)
            self.assertEqual(r3.returncode, 0, r3.stderr)
            with tarfile.open(out3, "r") as tf:
                version = [ln for ln in tf.extractfile("CONTROL").read().decode("utf-8").splitlines()
                           if ln.startswith("version=")][0]
            self.assertEqual(version, "version=" + (ROOT / "VERSION").read_text(encoding="utf-8").strip())

    def test_uses_single_source_dts_and_fail_closed_hardening(self) -> None:
        txt = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("--dts-only", txt)  # lgt: text-ok the board DT is composed by the prepare script, not copied here
        self.assertIn("--kconfig-only", txt)  # lgt: text-ok kernel config synthesis and CONFIG_KERNEL_* sync delegated to v6_prepare_tree.sh
        self.assertIn("--kernel-profile", txt)  # lgt: text-ok mandatory post-compile kernel profile verification gate
        self.assertIn("v6_image_audit.py", txt)  # lgt: text-ok mandatory post-build image audit hook
        self.assertIn("LG_REPO_ROOT", txt)  # lgt: text-ok repo root override env var contract


if __name__ == "__main__":
    unittest.main()
