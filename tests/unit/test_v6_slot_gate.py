"""Host execution tests for lg6151m-slot gate, lg6151m-boot-done, lg6151m-trial, and per-slot overlay (ADR-0061)."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.needs('sh')


import hashlib
import os
import re
import shutil
import stat
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FEED_SLOT = ROOT / "openwrt" / "feed" / "lg6151m-slot" / "files"
SLOT_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-slot"
RESET_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-reset"
UPGRADE_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-upgrade"
BOOT_DONE_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-boot-done"
TRIAL_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-trial"
OVERLAY_HOOK = FEED_SLOT / "lib" / "preinit" / "81_lg6151m_overlay"
SH = shutil.which("sh")


def msys_path(path: Path | str) -> str:
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return f"/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def make_boot_image(size: int = 8192) -> bytes:
    buf = bytearray(size)
    buf[0:8] = b"ANDROID!"
    buf[512:517] = b"cert1"
    return bytes(buf)


def make_squashfs(size: int = 8192, *, marker: int = 1) -> bytes:
    buf = bytearray(size)
    buf[0:4] = b"hsqs"
    struct.pack_into("<Q", buf, 40, size - 128)
    buf[4096] = marker
    return bytes(buf)


def populate_v6_tree(root: Path, *, has_release: bool = True, exec_procd: bool = True,
                     exec_boot_done: bool = True, has_vendor: bool = False) -> None:
    if root.exists():
        shutil.rmtree(root)
    (root / "etc" / "init.d").mkdir(parents=True)
    (root / "etc" / "rc.d").mkdir(parents=True)
    (root / "sbin").mkdir(parents=True)
    if has_release:
        (root / "etc" / "openwrt_release").write_text("DISTRIB_ID='OpenWrt'\n", encoding="utf-8", newline="\n")
    procd = root / "sbin" / "procd"
    if exec_procd:
        procd.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        procd.chmod(0o755)
    else:
        procd.write_text("not-executable\n", encoding="utf-8", newline="\n")
        procd.chmod(0o644)
    bd = root / "etc" / "init.d" / "lg6151m_boot_done"
    if exec_boot_done:
        bd.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")
        bd.chmod(0o755)
    else:
        bd.write_text("not-executable\n", encoding="utf-8", newline="\n")
        bd.chmod(0o644)
    if has_vendor:
        (root / "etc" / "rc.d" / "S99zmtk_boot_done").write_text("#!/bin/sh\n", encoding="utf-8", newline="\n")


def populate_legacy_tree(root: Path, *, has_vendor: bool = False) -> None:
    if root.exists():
        shutil.rmtree(root)
    (root / "etc" / "init.d").mkdir(parents=True)
    (root / "etc" / "rc.d").mkdir(parents=True)
    (root / "etc" / "init.d" / "rcS").write_text("#!/bin/sh\n", encoding="utf-8", newline="\n")
    (root / "etc" / "passwd").write_text("root:x:0:0:root:/root:/bin/sh\ntoor:x:0:0:op:/root:/bin/sh\n", encoding="utf-8", newline="\n")
    (root / "etc" / "shadow").write_text("toor:!:19000:0:99999:7:::\n", encoding="utf-8", newline="\n")
    (root / "etc" / "rc.d" / "S98v5boot").write_text("#!/bin/sh\n", encoding="utf-8", newline="\n")
    if has_vendor:
        (root / "etc" / "rc.d" / "S99zmtk_boot_done").write_text("#!/bin/sh\n", encoding="utf-8", newline="\n")


@unittest.skipIf(SH is None, "no POSIX sh available")
class V6SlotGateTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="v6-slot-gate-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

        self.stubs = self.tmp / "stubs"
        self.stubs.mkdir()
        self.events = self.tmp / "events.log"
        self.gate_src = self.tmp / "gate-src"
        populate_v6_tree(self.gate_src)

        for name, body in (
            ("mount", '#!/bin/sh\neval "target=\\$$#"\ncp -a "$LG_TEST_GATE_SRC"/. "$target"/\n'),
            ("umount", '#!/bin/sh\nrm -rf "$1"/*\n'),
            ("losetup", '#!/bin/sh\nexit 0\n'),
            ("sync", '#!/bin/sh\nexit 0\n'),
            ("reboot", '#!/bin/sh\nprintf "reboot %s\\n" "$*" >> "$LG_TEST_EVENTS"\nexit 0\n'),
        ):
            p = self.stubs / name
            p.write_text(body, encoding="utf-8", newline="\n")
            p.chmod(p.stat().st_mode | stat.S_IXUSR)

        self.cmdline = self.tmp / "cmdline"
        self.cmdline.write_text("console=ttyS0 bootslot=a root=/dev/mmcblk0p26\n", encoding="utf-8", newline="\n")
        self.mounts = self.tmp / "mounts"
        self.mounts.write_text("", encoding="utf-8", newline="\n")
        self.uptime = self.tmp / "uptime"
        self.uptime.write_text("120.50 100.00\n", encoding="utf-8", newline="\n")
        self.upd = self.tmp / "upd"
        self.upd.mkdir()
        self.run_dir = self.tmp / "run"
        self.run_dir.mkdir()
        self.release = self.tmp / "lg6151m-release"
        self.release.write_text('{"version": "6.0.0-alpha.1"}\n', encoding="utf-8", newline="\n")

        self.p1 = self.tmp / "mmcblk0p1"
        p1_buf = bytearray(4096)
        p1_buf[2060:2070] = bytes.fromhex("0f000100000e00010000")
        self.p1.write_bytes(bytes(p1_buf))

        self.p25 = self.tmp / "mmcblk0p25"
        self.p38 = self.tmp / "mmcblk0p38"
        boot_init = make_boot_image(8192)
        self.p25.write_bytes(boot_init)
        self.p38.write_bytes(boot_init)

        self.p26 = self.tmp / "mmcblk0p26"
        self.p39 = self.tmp / "mmcblk0p39"
        rfs_init = make_squashfs(16384, marker=1)
        self.p26.write_bytes(rfs_init)
        self.p39.write_bytes(rfs_init)

    def _run(self, script: Path, *args: str, **env_extra: str) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env.update({
            "LG_COMMON_SH": msys_path(ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files" / "lib" / "lg6151m" / "common.sh"),
            "LG_CMDLINE": msys_path(self.cmdline),
            "LG_MOUNTS": msys_path(self.mounts),
            "LG_UPTIME": msys_path(self.uptime),
            "LG_P1": msys_path(self.p1),
            "LG_P25": msys_path(self.p25),
            "LG_P26": msys_path(self.p26),
            "LG_P38": msys_path(self.p38),
            "LG_P39": msys_path(self.p39),
            "LG_UPDATE_DIR": msys_path(self.upd),
            "LG_RUN_DIR": msys_path(self.run_dir),
            "LG_RELEASE": msys_path(self.release),
            "LG_SLOT_BIN": msys_path(SLOT_BIN),
            "LG_REBOOT": msys_path(self.stubs / "reboot"),
            "LG_ONCE": "1",
            "LG_TEST_GATE_SRC": msys_path(self.gate_src),
            "LG_TEST_EVENTS": msys_path(self.events),
            "PATH": f"{msys_path(self.stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
        })
        env.update(env_extra)
        return subprocess.run([SH, msys_path(script), *args], env=env, capture_output=True, text=True, timeout=30)

    def test_upgrade_contains_no_partition_writes_and_trial_has_no_forensics(self) -> None:
        up_code = "\n".join(ln for ln in UPGRADE_BIN.read_text(encoding="utf-8").splitlines() if not ln.lstrip().startswith("#"))
        self.assertNotRegex(up_code, r"\bdd\b")
        self.assertNotRegex(up_code, r"of=/dev/mmcblk0")
        tr_code = "\n".join(ln for ln in TRIAL_BIN.read_text(encoding="utf-8").splitlines() if not ln.lstrip().startswith("#"))
        self.assertNotIn("--allow-vendor-forensics", tr_code)

    def test_trial_deadline_and_automatic_return_leaves_floor_unchanged(self) -> None:
        self.cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8", newline="\n")
        (self.upd / "trial").write_text("slot=b\npeer=a\nversion=6.0.0-alpha.2\ndeadline_uptime_s=600\n", encoding="utf-8", newline="\n")
        (self.upd / "pending").write_text(
            "mode=ab-apply\nversion=6.0.0-alpha.2\ntarget_slot=b\npeer_slot=a\nphase=done\n", encoding="utf-8", newline="\n"
        )
        (self.upd / "state").write_text("floor=6.0.0-alpha.1\n", encoding="utf-8", newline="\n")

        buf = bytearray(self.p1.read_bytes())
        buf[2066] = 0x02
        self.p1.write_bytes(bytes(buf))
        self.assertEqual(self._run(BOOT_DONE_BIN).returncode, 0)
        self.assertEqual(self.p1.read_bytes()[2066], 0x02)

        self.uptime.write_text("400.00 100.00\n", encoding="utf-8", newline="\n")
        self.assertEqual(self._run(TRIAL_BIN).returncode, 0)
        self.assertTrue((self.upd / "trial").exists())

        self.uptime.write_text("601.00 100.00\n", encoding="utf-8", newline="\n")
        populate_v6_tree(self.gate_src, has_vendor=True)
        self.assertNotEqual(self._run(TRIAL_BIN).returncode, 0)
        self.assertTrue((self.upd / "trial").exists())

        populate_v6_tree(self.gate_src)
        self.assertEqual(self._run(TRIAL_BIN).returncode, 0)
        self.assertFalse((self.upd / "trial").exists())
        self.assertIn("reboot -f", self.events.read_text(encoding="utf-8"))

        self.cmdline.write_text("console=ttyS0 bootslot=a root=/dev/mmcblk0p26\n", encoding="utf-8", newline="\n")
        buf = bytearray(self.p1.read_bytes())
        buf[2061] = 0x01
        buf[2066] = 0x04
        self.p1.write_bytes(bytes(buf))
        self.assertEqual(self._run(BOOT_DONE_BIN).returncode, 0)
        self.assertFalse((self.upd / "pending").exists())
        self.assertEqual(self.p1.read_bytes()[2061], 0x00)
        self.assertEqual((self.run_dir / "slot.active").read_text(encoding="utf-8").strip(), "a")
        self.assertEqual((self.run_dir / "slot.fallback").read_text(encoding="utf-8").strip(), "b")
        self.assertEqual((self.upd / "state").read_text(encoding="utf-8").strip(), "floor=6.0.0-alpha.1")

    def test_boot_done_resets_stale_oob_floor(self) -> None:
        (self.upd / "state").write_text("floor=6.0.0-beta.1\ncommitted=6.0.0-beta.1\n", encoding="utf-8", newline="\n")
        self.release.write_text('{"version": "6.0.0-alpha.1"}\n', encoding="utf-8", newline="\n")
        self.assertEqual(self._run(BOOT_DONE_BIN).returncode, 0)
        state = (self.upd / "state").read_text(encoding="utf-8")
        self.assertIn("floor=6.0.0-alpha.1\n", state)
        self.assertIn("oob_reset=1\n", state)

    def test_rootfs_gate_conditions_necessary_and_registered_interop_accepted(self) -> None:
        boot = self.tmp / "g_boot.bin"
        rfs = self.tmp / "g_rfs.bin"
        boot.write_bytes(make_boot_image(8192))
        rfs.write_bytes(make_squashfs(8192))
        b_sha = sha256_bytes(boot.read_bytes())
        r_sha = sha256_bytes(rfs.read_bytes())

        def run_gate_case() -> subprocess.CompletedProcess[str]:
            return self._run(
                SLOT_BIN, "write-inactive",
                "--boot", msys_path(boot), "--rootfs", msys_path(rfs),
                "--boot-sha256", b_sha, "--rootfs-sha256", r_sha, "--yes",
            )

        populate_v6_tree(self.gate_src)
        self.assertEqual(run_gate_case().returncode, 0)

        for label, kw in (
            ("missing_openwrt_release", {"has_release": False}),
            ("non_exec_procd", {"exec_procd": False}),
            ("non_exec_boot_done", {"exec_boot_done": False}),
            ("vendor_s99_present", {"has_vendor": True}),
        ):
            with self.subTest(label):
                populate_v6_tree(self.gate_src, **kw)
                self.assertNotEqual(run_gate_case().returncode, 0, f"{label} should be refused")

        populate_legacy_tree(self.gate_src)
        self.assertEqual(run_gate_case().returncode, 0)
        populate_legacy_tree(self.gate_src, has_vendor=True)
        self.assertNotEqual(run_gate_case().returncode, 0)

    def test_per_slot_overlay_isolates_slots(self) -> None:
        data_root = self.tmp / "data-mnt"
        ovl_mnt = self.tmp / "ovl-mnt"
        p46 = self.tmp / "mmcblk0p46"
        p46.write_bytes(b"\0")
        mount_stub = self.stubs / "ovl-mount"
        mount_stub.write_text('#!/bin/sh\nprintf "mount %s\\n" "$*" >> "$LG_TEST_OVL_LOG"\nexit 0\n', encoding="utf-8", newline="\n")
        mount_stub.chmod(0o755)
        for slot in ("a", "b"):
            with self.subTest(slot=slot):
                log = self.tmp / f"ovl-{slot}.log"
                cmdline = self.tmp / f"cmdline-{slot}"
                cmdline.write_text(f"console=ttyS0 bootslot={slot} root=/dev/mmcblk0p26\n", encoding="utf-8", newline="\n")
                script = (
                    f"INITRAMFS=''\nLG_CMDLINE='{msys_path(cmdline)}'\nLG_DATA_DEV='{msys_path(p46)}'\n"
                    f"LG_DATA_MNT='{msys_path(data_root)}'\nLG_MOUNTS='{msys_path(self.mounts)}'\n"
                    f"LG_OVL_DIR='{msys_path(ovl_mnt)}'\nLG_MOUNT_BIN='{msys_path(mount_stub)}'\n"
                    f"LG_TEST_OVL_LOG='{msys_path(log)}'\nexport LG_TEST_OVL_LOG\n"
                    f"boot_run_hook() {{ printf 'hook:%s\\n' \"$1\" >> '{msys_path(log)}'; }}\n"
                    f"fopivot() {{ printf 'fopivot:%s:%s:%s\\n' \"$1\" \"$2\" \"$3\" >> '{msys_path(log)}'; }}\n"
                    f"ramoverlay() {{ printf 'ramoverlay\\n' >> '{msys_path(log)}'; }}\n"
                    f". '{msys_path(OVERLAY_HOOK)}'\ndo_mount_root\n"
                )
                res = subprocess.run([SH, "-c", script], capture_output=True, text=True, timeout=15)
                self.assertEqual(res.returncode, 0, res.stderr)
                ev = log.read_text(encoding="utf-8")
                self.assertIn(f"mount -t ext4 -o noatime {msys_path(p46)} {msys_path(data_root)}", ev)
                self.assertIn(f"--bind {msys_path(data_root)}/v6/overlay/{slot} {msys_path(ovl_mnt)}", ev)
                self.assertIn("fopivot:", ev)
                self.assertNotIn("ramoverlay", ev)
                self.assertTrue((data_root / "v6" / "overlay" / slot / "upper").is_dir())
                self.assertTrue((data_root / "v6" / "overlay" / slot / "work").is_dir())

    def test_reset_tool_plan_request_refusals_and_cancel(self) -> None:
        data_root = self.tmp / "reset-data"
        upd_dir = data_root / "v6" / "update"
        upd_dir.mkdir(parents=True)
        cmdline = self.tmp / "reset-cmdline"
        cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8", newline="\n")
        env = {"LG_CMDLINE": msys_path(cmdline), "LG_DATA_MNT": msys_path(data_root), "LG_UPDATE_DIR": msys_path(upd_dir)}

        r_plan = self._run(RESET_BIN, "plan", **env)
        self.assertEqual(r_plan.returncode, 0, r_plan.stderr)
        self.assertIn("active_slot=b", r_plan.stdout)
        self.assertIn("/v6/overlay/b/upper", r_plan.stdout)
        self.assertIn("preserve=/mnt/vendor", r_plan.stdout)

        r_dry = self._run(RESET_BIN, "request", "--by", "key", **env)
        self.assertEqual(r_dry.returncode, 0)
        marker = data_root / "v6" / "reset-pending.b"
        self.assertFalse(marker.exists())

        (upd_dir / "pending").write_text("mode=ab-apply\n", encoding="utf-8")
        r_pend = self._run(RESET_BIN, "request", "--yes", "--by", "key", **env)
        self.assertNotEqual(r_pend.returncode, 0)
        self.assertIn("update job is pending", r_pend.stderr)
        (upd_dir / "pending").unlink()

        (upd_dir / "trial").write_text("slot=b\n", encoding="utf-8")
        r_trial = self._run(RESET_BIN, "request", "--yes", "--by", "key", **env)
        self.assertNotEqual(r_trial.returncode, 0)
        self.assertIn("update trial is active", r_trial.stderr)
        (upd_dir / "trial").unlink()

        r_req = self._run(RESET_BIN, "request", "--yes", "--by", "key", **env)
        self.assertEqual(r_req.returncode, 0, r_req.stderr)
        self.assertTrue(marker.is_file())
        self.assertIn("by=key", marker.read_text(encoding="utf-8"))

        r_st = self._run(RESET_BIN, "status", **env)
        self.assertEqual(r_st.returncode, 0)
        self.assertIn("pending=yes", r_st.stdout)

        r_can = self._run(RESET_BIN, "cancel", **env)
        self.assertEqual(r_can.returncode, 0)
        self.assertFalse(marker.exists())

    def test_preinit_overlay_boot_check_and_marker_reset(self) -> None:
        data_root = self.tmp / "pre-data"
        ovl_mnt = self.tmp / "pre-ovl"
        p46 = self.tmp / "pre-p46"
        p46.write_bytes(b"\0")
        mount_stub = self.stubs / "pre-mount"
        mount_stub.write_text('#!/bin/sh\nexit 0\n', encoding="utf-8", newline="\n")
        mount_stub.chmod(0o755)
        reboot_stub = self.stubs / "pre-reboot"
        reboot_stub.write_text('#!/bin/sh\nprintf "reboot %s\\n" "$*" >> "$LG_TEST_PRE_LOG"\nexit 0\n', encoding="utf-8", newline="\n")
        reboot_stub.chmod(0o755)
        keyd_stub = self.stubs / "pre-keyd"
        slot_stub = self.stubs / "pre-slot"
        slot_stub.write_text('#!/bin/sh\nprintf "slot %s\\n" "$*" >> "$LG_TEST_PRE_LOG"\nexit 0\n', encoding="utf-8", newline="\n")
        slot_stub.chmod(0o755)

        cmdline = self.tmp / "pre-cmdline"
        cmdline.write_text("console=ttyS0 bootslot=a root=/dev/mmcblk0p26\n", encoding="utf-8", newline="\n")
        (data_root / "v6" / "overlay" / "a" / "upper" / "etc").mkdir(parents=True)
        (data_root / "v6" / "overlay" / "a" / "upper" / "etc" / "custom").write_text("old", encoding="utf-8")
        (data_root / "v6" / "overlay" / "b" / "upper").mkdir(parents=True)
        (data_root / "v6" / "overlay" / "b" / "upper" / "keep").write_text("peer", encoding="utf-8")
        (data_root / "v6" / "update").mkdir(parents=True)
        (data_root / "v6" / "update" / "state").write_text("floor=6.0.0-alpha.1\n", encoding="utf-8")

        # 1. --boot-check returns 10 (RESET 5s at boot): wipes slot a upper, preserves update and slot b
        keyd_stub.write_text("#!/bin/sh\nexit 10\n", encoding="utf-8", newline="\n")
        keyd_stub.chmod(0o755)
        log = self.tmp / "pre.log"
        script = (
            f"INITRAMFS=''\nLG_CMDLINE='{msys_path(cmdline)}'\nLG_DATA_DEV='{msys_path(p46)}'\n"
            f"LG_DATA_MNT='{msys_path(data_root)}'\nLG_MOUNTS='{msys_path(self.mounts)}'\n"
            f"LG_OVL_DIR='{msys_path(ovl_mnt)}'\nLG_MOUNT_BIN='{msys_path(mount_stub)}'\n"
            f"LG_KEYD_BIN='{msys_path(keyd_stub)}'\nLG_SLOT_BIN='{msys_path(slot_stub)}'\n"
            f"LG_REBOOT_BIN='{msys_path(reboot_stub)}'\nLG_RUN_DIR='{msys_path(self.run_dir)}'\n"
            f"LG_TEST_PRE_LOG='{msys_path(log)}'\nexport LG_TEST_PRE_LOG\n"
            f"boot_run_hook() {{ :; }}\nfopivot() {{ :; }}\nramoverlay() {{ :; }}\n"
            f". '{msys_path(OVERLAY_HOOK)}'\ndo_mount_root\n"
        )
        res = subprocess.run([SH, "-c", script], capture_output=True, text=True, timeout=15)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse((data_root / "v6" / "overlay" / "a" / "upper" / "etc" / "custom").exists())
        self.assertFalse((data_root / "v6" / "reset-pending.a").exists())
        self.assertTrue((data_root / "v6" / "overlay" / "b" / "upper" / "keep").is_file())
        self.assertTrue((data_root / "v6" / "update" / "state").is_file())
        self.assertIn("reset done slot=a by=boot-key", (data_root / "v6" / "logs" / "reset.log").read_text(encoding="utf-8"))

        # 2. --boot-check returns 11 (WPS 5s at boot): calls slot switch b --force-physical and reboots
        keyd_stub.write_text("#!/bin/sh\nexit 11\n", encoding="utf-8", newline="\n")
        res2 = subprocess.run([SH, "-c", script], capture_output=True, text=True, timeout=15)
        self.assertEqual(res2.returncode, 0, res2.stderr)
        ev = log.read_text(encoding="utf-8")
        self.assertIn("slot switch b --force-physical", ev)
        self.assertIn("reboot -f", ev)


if __name__ == "__main__":
    unittest.main(verbosity=2)
