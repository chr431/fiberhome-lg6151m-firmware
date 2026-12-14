"""Unit tests for tools/build/v6_licenses_manifest.py."""
from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

from tools.build import v6_licenses_manifest as lm


class V6LicensesManifestTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="v6-lic-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def test_resolves_feed_pkginfo_abiversion_and_kmod_with_strict(self) -> None:
        build_root = self.tmp / "owrt"
        targets = build_root / "bin" / "targets" / "mediatek" / "mt6990"
        info_dir = build_root / "tmp" / "info"
        feed_dir = self.tmp / "feed"
        targets.mkdir(parents=True)
        info_dir.mkdir(parents=True)
        (feed_dir / "lg6151m-base-files").mkdir(parents=True)

        (targets / "openwrt-mediatek-mt6990-fiberhome_lg6151m.manifest").write_text(
            "\n".join([
                "lg6151m-base-files - 1.0.0-r1",
                "busybox - 1.38.0-r1",
                "libubox20260523 - 2026.05.23-r1",
                "libsubpkg - 1.0-r1",
                "kmod-mt7996e - 6.18.44-r1",
                "kernel - 6.18.44-r1",
            ]) + "\n",
            encoding="utf-8",
        )
        (feed_dir / "lg6151m-base-files" / "Makefile").write_text(
            "PKG_NAME:=lg6151m-base-files\nPKG_VERSION:=1.0.0\nPKG_RELEASE:=1\nPKG_LICENSE:=MIT\n",
            encoding="utf-8",
        )
        (info_dir / ".packageinfo-utils_busybox").write_text(
            "Package: busybox\nLicense: GPL-2.0-only\nLicenseFiles: LICENSE\n",
            encoding="utf-8",
        )
        (info_dir / ".packageinfo-libs_libubox").write_text(
            "Package: libubox\nLicense: ISC\n\nPackage: libsubpkg\nVersion: 1.0\n",
            encoding="utf-8",
        )

        out = self.tmp / "licenses.manifest"
        rc = lm.main([
            "--build-root", str(build_root),
            "--feed-dir", str(feed_dir),
            "--out", str(out),
            "--strict",
        ])
        self.assertEqual(rc, 0)
        text = out.read_text(encoding="utf-8")
        self.assertIn("lg6151m-base-files\tMIT\t-\n", text)
        self.assertIn("busybox\tGPL-2.0-only\tLICENSE\n", text)
        self.assertIn("libubox20260523\tISC\t-\n", text)
        self.assertIn("libsubpkg\tISC\t-\n", text)
        self.assertIn("kmod-mt7996e\tGPL-2.0-only\t-\n", text)
        self.assertIn("kernel\tGPL-2.0-only\t-\n", text)

    def test_strict_fails_on_unresolved_package(self) -> None:
        build_root = self.tmp / "owrt2"
        targets = build_root / "bin" / "targets" / "mediatek" / "mt6990"
        (build_root / "tmp" / "info").mkdir(parents=True)
        targets.mkdir(parents=True)
        (targets / "openwrt-mediatek-mt6990-fiberhome_lg6151m.manifest").write_text(
            "unknown-pkg - 1.0\n", encoding="utf-8"
        )
        out = self.tmp / "licenses2.manifest"
        rc = lm.main([
            "--build-root", str(build_root),
            "--feed-dir", str(self.tmp / "empty_feed"),
            "--out", str(out),
            "--strict",
        ])
        self.assertEqual(rc, 1)
        self.assertIn("unknown-pkg\tNOASSERTION\t-\n", out.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
