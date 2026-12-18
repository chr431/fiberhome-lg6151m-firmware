#!/usr/bin/env python3
"""Host unit tests for tools/build/v6_kernel_config.py."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "build" / "v6_kernel_config.py"


class V6KernelConfigTests(unittest.TestCase):
    def run_tool(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(TOOL), *args],
            capture_output=True,
            text=True,
            timeout=20,
        )

    def test_synthesize_is_deterministic_and_refuses_duplicates_and_conflicts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            f1 = root / "10.fragment"
            f2 = root / "20.fragment"
            out1 = root / "out1"
            out2 = root / "out2"
            f1.write_text("CONFIG_ZZZ=y\n# CONFIG_DEVMEM is not set\n", encoding="utf-8")
            f2.write_text("CONFIG_AAA=y\n", encoding="utf-8")

            r1 = self.run_tool("synthesize", "--fragments", str(f1), str(f2), "--out", str(out1))
            r2 = self.run_tool("synthesize", "--fragments", str(f2), str(f1), "--out", str(out2))
            self.assertEqual(r1.returncode, 0, r1.stderr)
            self.assertEqual(r2.returncode, 0, r2.stderr)
            self.assertEqual(out1.read_bytes(), out2.read_bytes())
            self.assertIn("CONFIG_AAA=y\n# CONFIG_DEVMEM is not set\nCONFIG_ZZZ=y\n", out1.read_text(encoding="utf-8"))

            dup = root / "dup.fragment"
            dup.write_text("CONFIG_AAA=y\n", encoding="utf-8")
            r_dup = self.run_tool("synthesize", "--fragments", str(f2), str(dup), "--out", str(out1))
            self.assertNotEqual(r_dup.returncode, 0)
            self.assertIn("duplicate symbol CONFIG_AAA", r_dup.stderr)

            conflict = root / "conflict.fragment"
            conflict.write_text("# CONFIG_AAA is not set\n", encoding="utf-8")
            r_conf = self.run_tool("synthesize", "--fragments", str(f2), str(conflict), "--out", str(out1))
            self.assertNotEqual(r_conf.returncode, 0)
            self.assertIn("duplicate symbol CONFIG_AAA", r_conf.stderr)

    def test_diag_fragment_overrides_base_symbol_explicitly(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base = root / "base.fragment"
            diag = root / "diag.fragment"
            out = root / "target"
            base.write_text("CONFIG_ARM64_MTE=y\nCONFIG_SLUB_DEBUG=y\n", encoding="utf-8")
            diag.write_text("# CONFIG_ARM64_MTE is not set\nCONFIG_KASAN=y\n", encoding="utf-8")

            res = self.run_tool(
                "synthesize", "--fragments", str(base), "--diag-fragment", str(diag), "--out", str(out)
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            text = out.read_text(encoding="utf-8")
            self.assertIn("# CONFIG_ARM64_MTE is not set\n", text)
            self.assertIn("CONFIG_KASAN=y\n", text)
            self.assertIn("CONFIG_SLUB_DEBUG=y\n", text)

    def test_sync_openwrt_bridges_kernel_symbols_and_verify_catches_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            dest = Path(td)
            (dest / "config").mkdir(parents=True)
            (dest / "config" / "Config-kernel.in").write_text(
                "config KERNEL_SLUB_DEBUG\n\tbool\nconfig KERNEL_DEVMEM\n\tbool\nconfig KERNEL_ARM64_MTE\n\tbool\n",
                encoding="utf-8",
            )
            (dest / "config" / "Config-build.in").write_text(
                "config KERNEL_CC_STACKPROTECTOR_STRONG\n\tbool\n"
                "config KERNEL_STACKPROTECTOR_STRONG\n\tbool\n",
                encoding="utf-8",
            )
            dotcfg = dest / ".config"
            dotcfg.write_text(
                "# CONFIG_KERNEL_SLUB_DEBUG is not set\n"
                "CONFIG_KERNEL_DEVMEM=y\n"
                "# CONFIG_KERNEL_CC_STACKPROTECTOR_STRONG is not set\n"
                "CONFIG_KERNEL_CC_STACKPROTECTOR_REGULAR=y\n"
                "# CONFIG_KERNEL_STACKPROTECTOR_STRONG is not set\n",
                encoding="utf-8",
            )

            frag = dest / "hard.fragment"
            frag.write_text(
                "CONFIG_STACKPROTECTOR_STRONG=y\n"
                "CONFIG_SLUB_DEBUG=y\n"
                "# CONFIG_DEVMEM is not set\n"
                "CONFIG_ARM64_MTE=y\n",
                encoding="utf-8",
            )
            target_cfg = dest / "target" / "linux" / "mediatek" / "mt6990" / "config-6.18"
            self.assertEqual(
                self.run_tool("synthesize", "--fragments", str(frag), "--out", str(target_cfg)).returncode,
                0,
            )

            r_sync = self.run_tool(
                "sync-openwrt", "--dest", str(dest), "--fragments", str(frag), "--no-defconfig"
            )
            self.assertEqual(r_sync.returncode, 0, r_sync.stderr)
            synced = dotcfg.read_text(encoding="utf-8")
            self.assertIn("CONFIG_KERNEL_SLUB_DEBUG=y\n", synced)
            self.assertIn("# CONFIG_KERNEL_DEVMEM is not set\n", synced)
            self.assertIn("CONFIG_KERNEL_CC_STACKPROTECTOR_STRONG=y\n", synced)
            self.assertIn("CONFIG_KERNEL_STACKPROTECTOR_STRONG=y\n", synced)
            self.assertIn("CONFIG_KERNEL_ARM64_MTE=y\n", synced)

            r_ver = self.run_tool("verify", "--dest", str(dest), "--fragments", str(frag))
            self.assertEqual(r_ver.returncode, 0, r_ver.stderr)

            # Contradiction in OpenWrt .config must fail closed in verify.
            dotcfg.write_text(synced.replace("CONFIG_KERNEL_ARM64_MTE=y", "# CONFIG_KERNEL_ARM64_MTE is not set"), encoding="utf-8")
            r_bad_dot = self.run_tool("verify", "--dest", str(dest), "--fragments", str(frag))
            self.assertNotEqual(r_bad_dot.returncode, 0)
            self.assertIn("CONFIG_KERNEL_ARM64_MTE", r_bad_dot.stderr)

            # Manual drift in target config-6.18 must fail closed in verify.
            dotcfg.write_text(synced, encoding="utf-8")
            target_cfg.write_text(target_cfg.read_text(encoding="utf-8") + "CONFIG_EXTRA=y\n", encoding="utf-8")
            r_bad_tgt = self.run_tool("verify", "--dest", str(dest), "--fragments", str(frag))
            self.assertNotEqual(r_bad_tgt.returncode, 0)
            self.assertIn("does not match synthesized fragments", r_bad_tgt.stderr)

    def test_verify_refuses_stale_diag_flags_in_openwrt_dotconfig(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            dest = Path(td)
            frag = dest / "base.fragment"
            diag = dest / "diag.fragment"
            target_cfg = dest / "target" / "linux" / "mediatek" / "mt6990" / "config-6.18"
            dotcfg = dest / ".config"

            frag.write_text("CONFIG_SLUB_DEBUG=y\n", encoding="utf-8")
            diag.write_text("CONFIG_KASAN=y\nCONFIG_SLUB_DEBUG_ON=y\n", encoding="utf-8")
            self.assertEqual(
                self.run_tool("synthesize", "--fragments", str(frag), "--out", str(target_cfg)).returncode,
                0,
            )

            # Leftover KASAN / SLUB_DEBUG_ON in OpenWrt .config must fail closed when --diag-fragment is omitted.
            dotcfg.write_text("CONFIG_KERNEL_KASAN=y\nCONFIG_KERNEL_SLUB_DEBUG_ON=y\n", encoding="utf-8")
            r_stale = self.run_tool("verify", "--dest", str(dest), "--fragments", str(frag))
            self.assertNotEqual(r_stale.returncode, 0)
            self.assertIn("stale diagnostic flag CONFIG_KERNEL_KASAN='y'", r_stale.stderr)
            self.assertIn("stale diagnostic flag CONFIG_KERNEL_SLUB_DEBUG_ON='y'", r_stale.stderr)

            # Passing matching --diag-fragment authorizes those symbols cleanly.
            self.assertEqual(
                self.run_tool(
                    "synthesize",
                    "--fragments", str(frag),
                    "--diag-fragment", str(diag),
                    "--out", str(target_cfg),
                ).returncode,
                0,
            )
            r_ok = self.run_tool(
                "verify",
                "--dest", str(dest),
                "--fragments", str(frag),
                "--diag-fragment", str(diag),
            )
            self.assertEqual(r_ok.returncode, 0, r_ok.stderr)


if __name__ == "__main__":
    unittest.main()
