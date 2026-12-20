#!/usr/bin/env python3
"""Unit, refusal, and V6-sink compile/link tests for ADR-0062 decoupling."""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import pytest

pytestmark = pytest.mark.needs('cc')

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "check" / "v6_boundary_check.py"


class V6BoundaryCheckTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / "openwrt").mkdir()
        (self.root / "openwrt" / "platform-paths.txt").write_text(
            "src/common\nsrc/lg6151m-fan\n", encoding="utf-8"
        )
        (self.root / "openwrt" / "interop-surface.tsv").write_text(
            "item\tv5_string\treader\treason\tabsent_behaviour\n"
            "v5-rootfs-recognition\tS98v5boot\tlg6151m-slot\treason\trefuse\n",
            encoding="utf-8",
        )
        (self.root / "src" / "common").mkdir(parents=True)
        (self.root / "src" / "lg6151m-fan").mkdir(parents=True)
        (self.root / "src" / "lg6151m-fan" / "fan.c").write_text(
            "int ok(void) { return 0; }\n", encoding="utf-8"
        )

    def run_gate(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--root", str(self.root)],
            capture_output=True, text=True, timeout=15,
        )

    def test_clean_venue_passes(self) -> None:
        res = self.run_gate()
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("v6_boundary_check: OK", res.stdout)

    def test_refuses_service_plane_coupling_in_either_direction(self) -> None:
        """A platform source names neither the V5 plane it is leaving nor the V6
        plane it will join (ADR-0062 decisions 2 and 3)."""
        fan = self.root / "src" / "lg6151m-fan" / "fan.c"
        fan.write_text('const char *p = "/run/v5/state.sock";\n', encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("V5 service-plane coupling '/run/v5'", res.stderr)
        fan.write_text('const char *p = "/data/v6/logs";\n', encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("runtime V6 service-plane probe '/data/v6'", res.stderr)

    def test_refuses_sed_and_non_whitelist_path_in_feed_makefile(self) -> None:
        pkg = self.root / "openwrt" / "feed" / "lg6151m-pkg"
        pkg.mkdir(parents=True)
        (pkg / "Makefile").write_text(
            "define Build/Compile\n"
            "\tsed 's/a/b/' $(LG_REPO_ROOT)/src/v5netd/foo.c\n"
            "endef\n",
            encoding="utf-8",
        )
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("uses sed/$(SED)", res.stderr)
        self.assertIn("outside openwrt/platform-paths.txt", res.stderr)

    def test_refuses_a_spelled_checkout_name_or_workstation_path(self) -> None:
        """A path is an override with a default, never a constant: the feed
        resolves its root from its src-link and the tree comes from OWRT_DIR
        (ADR-0062 decision 5, v2.3 decision 2)."""
        scripts = self.root / "openwrt" / "scripts"
        scripts.mkdir()
        build = scripts / "build.sh"
        build.write_text("ROOT=/home/me/fiberhome-lg6151m-v5-public\n", encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("names the checkout's directory", res.stderr)
        shapes = {
            "D:/Repo/x": "hardcoded workstation path",
            "/home/me/tree": "hardcoded workstation path",
            "/mnt/wsl/x": "hardcoded workstation path",
            "fiberhome-lg6151m-firmware": "names the checkout's directory",
        }
        for shape, message in shapes.items():
            with self.subTest(shape=shape):
                build.write_text("TREE=%s\n" % shape, encoding="utf-8")
                res = self.run_gate()
                self.assertNotEqual(res.returncode, 0, shape)
                self.assertIn(message, res.stderr)

    def test_platform_daemons_link_with_v6_sink_without_legacy_backend(self) -> None:
        """Prove lg6151m-fan/hwmon/led/keyd link cleanly under -DLG_SINK_V6 + lg_sink_v6.c."""
        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
        if cc is None:
            self.skipTest("requires host C compiler (cc/gcc)")
        out = self.root / "bin"
        out.mkdir()
        common = [
            str(ROOT / "src" / "common" / "lg_util.c"),
            str(ROOT / "src" / "common" / "lg_json.c"),
            str(ROOT / "src" / "common" / "lg_sink_v6.c"),
        ]
        inc = [
            f"-I{ROOT / 'src' / 'common'}",
            f"-I{ROOT / 'src' / 'lg6151m-fan'}",
            f"-I{ROOT / 'src' / 'lg6151m-hwmon'}",
            f"-I{ROOT / 'src' / 'lg6151m-led'}",
            f"-I{ROOT / 'src' / 'lg6151m-keyd'}",
        ]
        targets = {
            "lg6151m-fan": [
                str(ROOT / "src" / "lg6151m-fan" / "fan_core.c"),
                str(ROOT / "src" / "lg6151m-fan" / "lg6151m-fan.c"),
            ],
            "lg6151m-hwmon": [
                str(ROOT / "src" / "lg6151m-hwmon" / "hwmon_core.c"),
                str(ROOT / "src" / "lg6151m-hwmon" / "lg6151m-hwmon.c"),
            ],
            "lg6151m-led": [
                str(ROOT / "src" / "lg6151m-led" / "lg6151m-led_core.c"),
                str(ROOT / "src" / "lg6151m-led" / "lg6151m-led.c"),
            ],
            "lg6151m-keyd": [
                str(ROOT / "src" / "lg6151m-keyd" / "key_core.c"),
                str(ROOT / "src" / "lg6151m-keyd" / "lg6151m-keyd.c"),
            ],
        }
        import concurrent.futures

        def _build_and_check(item: tuple[str, list[str]]) -> None:
            name, srcs = item
            bin_path = out / name
            res = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-DLG_SINK_V6",
                 *inc, *common, *srcs, "-o", str(bin_path)],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(res.returncode, 0, f"{name} V6 link failed:\n{res.stderr}")
            fail_res = subprocess.run(
                [str(bin_path)], capture_output=True, text=True, timeout=10,
                env={k: v for k, v in os.environ.items() if k != "LG_RUN_DIR"},
            )
            self.assertEqual(fail_res.returncode, 2, f"{name} did not fail closed without --state-dir")
            self.assertIn("missing run directory", fail_res.stderr)

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(_build_and_check, targets.items()))


if __name__ == "__main__":
    unittest.main(verbosity=2)
