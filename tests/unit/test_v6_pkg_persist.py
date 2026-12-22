"""Host execution and refusal tests for V6 apk v3 package persistence."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.needs("sh")

import hashlib
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BASE_FILES = ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files"
PKG_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-pkg"
PKG_SNAP_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-pkg-snapshot"
PKG_RESTORE_BIN = BASE_FILES / "usr" / "sbin" / "lg6151m-pkg-restore"
COMMON_SH = BASE_FILES / "lib" / "lg6151m" / "common.sh"
SH = shutil.which("sh")

ADBD_MAGIC = b"ADBd" + b"\x00" * 60


def msys_path(path: Path | str) -> str:
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return f"/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def write_installed_db(path: Path, entries: list[tuple[str, str]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    blocks = [f"P:{name}\nV:{ver}\n" for name, ver in entries]
    path.write_text("\n".join(blocks) + "\n", encoding="utf-8", newline="\n")


@unittest.skipIf(SH is None, "no POSIX sh available")
class V6PkgPersistTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="v6-pkg-persist-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

        self.data_mnt = self.tmp / "data"
        self.pkg_dir = self.data_mnt / "v6" / "packages"
        self.local_dir = self.pkg_dir / "local"
        self.cache_dir = self.pkg_dir / "cache"
        self.upd_dir = self.data_mnt / "v6" / "update"
        self.run_dir = self.tmp / "run"
        self.ovl_root = self.data_mnt / "v6" / "overlay"
        for d in (self.local_dir, self.cache_dir, self.upd_dir, self.run_dir, self.ovl_root):
            d.mkdir(parents=True, exist_ok=True)

        self.apk_world = self.tmp / "etc" / "apk" / "world"
        self.rom_world = self.tmp / "rom" / "etc" / "apk" / "world"
        self.apk_db = self.tmp / "lib" / "apk" / "db" / "installed"
        self.rom_db = self.tmp / "rom" / "lib" / "apk" / "db" / "installed"
        self.apk_world.parent.mkdir(parents=True, exist_ok=True)
        self.rom_world.parent.mkdir(parents=True, exist_ok=True)

        self.cmdline = self.tmp / "cmdline"
        self.cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8", newline="\n")
        self.release = self.tmp / "lg6151m-release"
        self.release.write_text('{"version": "6.0.0-alpha.2", "board": "fiberhome,lg6151m"}\n', encoding="utf-8", newline="\n")
        self.log_file = self.data_mnt / "v6" / "logs" / "pkg-restore.log"

        self.stubs = self.tmp / "stubs"
        self.stubs.mkdir()
        self.apk_calls = self.tmp / "apk_calls.log"
        self.apk_stub = self.stubs / "apk"
        self.apk_stub.write_text(
            '#!/bin/sh\n'
            'printf "%s\\n" "$*" >> "$LG_TEST_APK_CALLS"\n'
            'if [ "$1" = "query" ]; then exit 1; fi\n'
            'if [ "${LG_TEST_APK_FAIL_ON:-}" != "" ]; then\n'
            '  case "$*" in\n'
            '    *"$LG_TEST_APK_FAIL_ON"*) echo "${LG_TEST_APK_FAIL_MSG:-unsatisfiable}" >&2; exit 1 ;;\n'
            '  esac\n'
            'fi\n'
            'exit 0\n',
            encoding="utf-8",
            newline="\n",
        )
        self.apk_stub.chmod(0o755)

    def _env(self, **extra: str) -> dict[str, str]:
        env = os.environ.copy()
        env.update({
            "LG_COMMON_SH": msys_path(COMMON_SH),
            "LG_DATA_MNT": msys_path(self.data_mnt),
            "LG_PKG_DIR": msys_path(self.pkg_dir),
            "LG_UPDATE_DIR": msys_path(self.upd_dir),
            "LG_RUN_DIR": msys_path(self.run_dir),
            "LG_OVERLAY_ROOT": msys_path(self.ovl_root),
            "LG_APK_BIN": msys_path(self.apk_stub),
            "LG_APK_WORLD": msys_path(self.apk_world),
            "LG_ROM_APK_WORLD": msys_path(self.rom_world),
            "LG_APK_INSTALLED": msys_path(self.apk_db),
            "LG_ROM_APK_INSTALLED": msys_path(self.rom_db),
            "LG_CMDLINE": msys_path(self.cmdline),
            "LG_RELEASE": msys_path(self.release),
            "LG_PKG_LOG": msys_path(self.log_file),
            "LG_PKG_ONLINE_LOCK": msys_path(self.tmp / "online.lock"),
            "LG_TEST_APK_CALLS": msys_path(self.apk_calls),
        })
        env.update(extra)
        return env

    def _run(self, script: Path, *args: str, **extra: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [SH, msys_path(script), *args],
            env=self._env(**extra),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
        )

    def test_pkg_install_archive_and_refuse_bad_file(self) -> None:
        src_apk = self.tmp / "dot1x-md5-authd-1.0.0-r1.apk"
        src_apk.write_bytes(ADBD_MAGIC + b"payload")
        res = self._run(PKG_BIN, "install", msys_path(src_apk), "--allow-untrusted")
        self.assertEqual(res.returncode, 0, res.stderr)
        archived = self.local_dir / "dot1x-md5-authd-1.0.0-r1.apk"
        self.assertTrue(archived.is_file())
        idx = (self.local_dir / "index.tsv").read_text(encoding="utf-8")
        self.assertIn(f"dot1x-md5-authd\t1.0.0-r1\tdot1x-md5-authd-1.0.0-r1.apk\t{sha256_file(archived)}", idx)
        self.assertIn("add --no-network --allow-untrusted", self.apk_calls.read_text(encoding="utf-8"))

        bad_apk = self.tmp / "junk-1.0.0-r1.apk"
        bad_apk.write_bytes(b"NOT_AN_APK_HEADER_AT_ALL")
        r_bad = self._run(PKG_BIN, "archive", msys_path(bad_apk))
        self.assertNotEqual(r_bad.returncode, 0)
        self.assertIn("unrecognized .apk magic", r_bad.stderr)

    def test_snapshot_classifies_filters_denylist_and_warns_unarchived(self) -> None:
        write_installed_db(self.rom_db, [
            ("base-files", "1.0-r1"),
            ("kernel", "6.18.68~abc-r1"),
            ("lg6151m-base-files", "1.0.0-r1"),
        ])
        write_installed_db(self.apk_db, [
            ("base-files", "1.0-r1"),
            ("kernel", "6.18.68~abc-r1"),
            ("lg6151m-base-files", "1.0.0-r1"),
            ("lg6151m-extra", "1.0.0-r1"),
            ("dot1x-md5-authd", "1.0.0-r1"),
            ("nano", "8.0-r1"),
            ("kmod-wireguard", "6.18.68~abc-r1"),
            ("orphan-priv", "0.1-r1"),
        ])
        self.rom_world.write_text("base-files=1.0-r1\nkernel=6.18.68~abc-r1\n", encoding="utf-8", newline="\n")
        self.apk_world.write_text(
            "base-files=1.0-r1\nkernel=6.18.68~abc-r1\ndot1x-md5-authd\nnano\nkmod-wireguard\norphan-priv\n",
            encoding="utf-8",
            newline="\n",
        )
        local_apk = self.local_dir / "dot1x-md5-authd-1.0.0-r1.apk"
        local_apk.write_bytes(ADBD_MAGIC + b"dot1x")
        cache_apk = self.cache_dir / "nano-8.0-r1.deadbeef.apk"
        cache_apk.write_bytes(ADBD_MAGIC + b"nano")
        kmod_apk = self.cache_dir / "kmod-wireguard-6.18.68~abc-r1.cafebabe.apk"
        kmod_apk.write_bytes(ADBD_MAGIC + b"wg")

        manifest = self.upd_dir / "pkg-manifest"
        pending = self.upd_dir / "pending"
        pending.write_text("mode=ab-apply\nversion=6.0.0-alpha.2\ntarget_slot=b\nphase=done\n", encoding="utf-8", newline="\n")

        res = self._run(PKG_SNAP_BIN, "--out", msys_path(manifest), "--pending", msys_path(pending))
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("orphan-priv", res.stderr)
        self.assertIn("lg6151m-pkg archive", res.stderr)

        mtxt = manifest.read_text(encoding="utf-8")
        self.assertIn("old_kernel_ver=6.18.68~abc-r1\n", mtxt)
        self.assertIn("|dot1x-md5-authd|1.0.0-r1|local|1|0|", mtxt.replace("pkg=", "|"))
        self.assertIn("|nano|8.0-r1|cache|1|0|", mtxt.replace("pkg=", "|"))
        self.assertIn("|kmod-wireguard|6.18.68~abc-r1|cache|1|1|", mtxt.replace("pkg=", "|"))
        self.assertIn("|orphan-priv|0.1-r1|online|1|0|", mtxt.replace("pkg=", "|"))
        self.assertNotIn("lg6151m-extra", mtxt)
        self.assertNotIn("pkg=base-files|", mtxt)
        self.assertIn(f"pkg_manifest_sha256={sha256_file(manifest)}", pending.read_text(encoding="utf-8"))

    def test_offline_restore_separates_signed_cache_local_and_kmod_abi(self) -> None:
        # Prepare vault files
        local_apk = self.local_dir / "dot1x-md5-authd-1.0.0-r1.apk"
        local_apk.write_bytes(ADBD_MAGIC + b"dot1x")
        cache_apk = self.cache_dir / "nano-8.0-r1.deadbeef.apk"
        cache_apk.write_bytes(ADBD_MAGIC + b"nano")
        kmod_apk = self.cache_dir / "kmod-wireguard-6.18.68~old-r1.cafebabe.apk"
        kmod_apk.write_bytes(ADBD_MAGIC + b"wg")

        # ROM DB has NEW kernel ver and already includes already-baked-in pkg
        write_installed_db(self.rom_db, [
            ("kernel", "6.18.68~new-r1"),
            ("baked-in", "2.0-r1"),
        ])

        manifest = self.upd_dir / "pkg-manifest"
        manifest.write_text(
            "format=lg6151m-pkg-manifest-v1\n"
            "old_kernel_ver=6.18.68~old-r1\n"
            f"pkg=dot1x-md5-authd|1.0.0-r1|local|1|0|{local_apk.name}|{sha256_file(local_apk)}|{local_apk.stat().st_size}\n"
            f"pkg=nano|8.0-r1|cache|1|0|{cache_apk.name}|{sha256_file(cache_apk)}|{cache_apk.stat().st_size}\n"
            f"pkg=kmod-wireguard|6.18.68~old-r1|cache|1|1|{kmod_apk.name}|{sha256_file(kmod_apk)}|{kmod_apk.stat().st_size}\n"
            "pkg=baked-in|2.0-r1|online|1|0|-|0|0\n"
            "pkg=online-pkg|1.2-r1|online|1|0|-|0|0\n"
            "count=5\n",
            encoding="utf-8",
            newline="\n",
        )
        pending = self.upd_dir / "pending"
        pending.write_text(
            f"mode=ab-apply\nversion=6.0.0-alpha.2\ntarget_slot=b\n"
            f"pkg_manifest_sha256={sha256_file(manifest)}\nphase=done\n",
            encoding="utf-8",
            newline="\n",
        )

        res = self._run(PKG_RESTORE_BIN, "--offline")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse(manifest.exists())
        self.assertTrue((self.upd_dir / "pkg-manifest.applied").is_file())

        calls = self.apk_calls.read_text(encoding="utf-8").splitlines()
        cache_calls = [c for c in calls if "nano-8.0-r1.deadbeef.apk" in c]
        local_calls = [c for c in calls if "dot1x-md5-authd-1.0.0-r1.apk" in c]
        self.assertEqual(len(cache_calls), 1)
        self.assertIn("--no-network", cache_calls[0])
        self.assertNotIn("--allow-untrusted", cache_calls[0])
        self.assertEqual(len(local_calls), 1)
        self.assertIn("--no-network --allow-untrusted", local_calls[0])
        self.assertFalse(any("kmod-wireguard" in c for c in calls))

        online_q = (self.upd_dir / "pkg-online-pending").read_text(encoding="utf-8").splitlines()
        self.assertEqual(sorted(online_q), ["kmod-wireguard", "online-pkg"])

        st = (self.run_dir / "pkg-restore.status").read_text(encoding="utf-8")
        self.assertIn("state=pending_online\n", st)
        self.assertIn("restored=2\n", st)
        self.assertIn("pending=2\n", st)
        self.assertIn("skipped=1\n", st)

    def test_offline_restore_refuses_tampered_manifest_and_tampered_apk(self) -> None:
        manifest = self.upd_dir / "pkg-manifest"
        manifest.write_text("format=lg6151m-pkg-manifest-v1\nold_kernel_ver=6.18\ncount=0\n", encoding="utf-8")
        pending = self.upd_dir / "pending"
        pending.write_text(
            "mode=ab-apply\nversion=6.0.0-alpha.2\ntarget_slot=b\npkg_manifest_sha256=" + ("0" * 64) + "\n",
            encoding="utf-8",
        )
        res = self._run(PKG_RESTORE_BIN, "--offline")
        self.assertNotEqual(res.returncode, 0)
        self.assertTrue(manifest.exists())
        self.assertIn("state=refused\n", (self.run_dir / "pkg-restore.status").read_text(encoding="utf-8"))

        # Tampered .apk sha256 fails that package without invoking apk
        local_apk = self.local_dir / "evil-1.0-r1.apk"
        local_apk.write_bytes(ADBD_MAGIC + b"tampered")
        manifest.write_text(
            "format=lg6151m-pkg-manifest-v1\nold_kernel_ver=6.18\n"
            f"pkg=evil|1.0-r1|local|1|0|{local_apk.name}|{'a' * 64}|10\ncount=1\n",
            encoding="utf-8",
        )
        pending.write_text(
            f"mode=ab-apply\nversion=6.0.0-alpha.2\ntarget_slot=b\npkg_manifest_sha256={sha256_file(manifest)}\n",
            encoding="utf-8",
        )
        write_installed_db(self.rom_db, [("kernel", "6.18")])
        res2 = self._run(PKG_RESTORE_BIN, "--offline")
        self.assertEqual(res2.returncode, 0)
        self.assertFalse(self.apk_calls.exists())
        self.assertIn("state=failed\n", (self.run_dir / "pkg-restore.status").read_text(encoding="utf-8"))

    def test_offline_restore_installs_kmod_when_kernel_unchanged(self) -> None:
        kmod_apk = self.cache_dir / "kmod-wireguard-6.18.68~same-r1.cafebabe.apk"
        kmod_apk.write_bytes(ADBD_MAGIC + b"wg")
        write_installed_db(self.rom_db, [("kernel", "6.18.68~same-r1")])
        manifest = self.upd_dir / "pkg-manifest"
        manifest.write_text(
            "format=lg6151m-pkg-manifest-v1\nold_kernel_ver=6.18.68~same-r1\n"
            f"pkg=kmod-wireguard|6.18.68~same-r1|cache|1|1|{kmod_apk.name}|{sha256_file(kmod_apk)}|{kmod_apk.stat().st_size}\n"
            "count=1\n",
            encoding="utf-8",
        )
        pending = self.upd_dir / "pending"
        pending.write_text(
            f"mode=ab-apply\nversion=6.0.0-alpha.2\ntarget_slot=b\npkg_manifest_sha256={sha256_file(manifest)}\n",
            encoding="utf-8",
        )
        res = self._run(PKG_RESTORE_BIN, "--offline")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("kmod-wireguard-6.18.68~same-r1.cafebabe.apk", self.apk_calls.read_text(encoding="utf-8"))
        self.assertFalse((self.upd_dir / "pkg-online-pending").exists())

    def test_online_restore_handles_missing_abi_and_updates_status(self) -> None:
        (self.run_dir / "pkg-restore.status").write_text(
            "state=pending_online\nversion=6.0.0-alpha.2\nrestored=1\npending=2\nskipped=0\nfailed=0\ndetail=\n",
            encoding="utf-8",
        )
        online_q = self.upd_dir / "pkg-online-pending"
        online_q.write_text("good-pkg\nkmod-broken\n", encoding="utf-8", newline="\n")
        res = self._run(
            PKG_RESTORE_BIN, "--online",
            LG_TEST_APK_FAIL_ON="kmod-broken",
            LG_TEST_APK_FAIL_MSG="unsatisfiable kernel ABI",
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse(online_q.exists())
        st = (self.run_dir / "pkg-restore.status").read_text(encoding="utf-8")
        self.assertIn("state=ok\n", st)
        self.assertIn("restored=2\n", st)
        self.assertIn("pending=0\n", st)
        self.assertIn("skipped=1\n", st)

    def test_pkg_gc_retains_either_slot_and_prunes_orphans(self) -> None:
        write_installed_db(self.apk_db, [("keep-b", "1.0-r1")])
        write_installed_db(self.ovl_root / "a" / "upper" / "lib" / "apk" / "db" / "installed", [("keep-a", "2.0-r1")])
        for name in ("keep-b-1.0-r1.apk", "keep-a-2.0-r1.apk", "orphan-3.0-r1.apk"):
            (self.local_dir / name).write_bytes(ADBD_MAGIC + name.encode())
        (self.cache_dir / "orphan-cache-1.0-r1.deadbeef.apk").write_bytes(ADBD_MAGIC + b"c")
        (self.cache_dir / "keep-a-2.0-r1.cafebabe.apk").write_bytes(ADBD_MAGIC + b"k")
        (self.local_dir / "index.tsv").write_text(
            "name\tversion\tfilename\tsha256\tsize\n"
            f"keep-b\t1.0-r1\tkeep-b-1.0-r1.apk\t{'1'*64}\t64\n"
            f"keep-a\t2.0-r1\tkeep-a-2.0-r1.apk\t{'2'*64}\t64\n"
            f"orphan\t3.0-r1\torphan-3.0-r1.apk\t{'3'*64}\t64\n",
            encoding="utf-8",
            newline="\n",
        )
        res = self._run(PKG_BIN, "gc")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertTrue((self.local_dir / "keep-b-1.0-r1.apk").exists())
        self.assertTrue((self.local_dir / "keep-a-2.0-r1.apk").exists())
        self.assertFalse((self.local_dir / "orphan-3.0-r1.apk").exists())
        self.assertTrue((self.cache_dir / "keep-a-2.0-r1.cafebabe.apk").exists())
        self.assertFalse((self.cache_dir / "orphan-cache-1.0-r1.deadbeef.apk").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
