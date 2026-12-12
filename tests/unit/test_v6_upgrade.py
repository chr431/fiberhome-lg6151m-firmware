"""Host execution and refusal tests for the V6 update chain and slot control (ADR-0061).

Covers:
- openwrt/feed/lg6151m-slot/files/usr/sbin/lg6151m-slot
- openwrt/feed/lg6151m-slot/files/usr/sbin/lg6151m-upgrade
- openwrt/feed/lg6151m-slot/files/usr/sbin/lg6151m-boot-done
- openwrt/feed/lg6151m-slot/files/usr/sbin/lg6151m-trial
- openwrt/feed/lg6151m-slot/files/lib/preinit/81_lg6151m_overlay
"""
from __future__ import annotations

import hashlib
import os
import re
import shutil
import stat
import struct
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FEED_SLOT = ROOT / "openwrt" / "feed" / "lg6151m-slot" / "files"
SLOT_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-slot"
UPGRADE_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-upgrade"
BOOT_DONE_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-boot-done"
TRIAL_BIN = FEED_SLOT / "usr" / "sbin" / "lg6151m-trial"
OVERLAY_HOOK = FEED_SLOT / "lib" / "preinit" / "81_lg6151m_overlay"
SH = shutil.which("sh")

BOOT_SIZE = 33554432  # 32 MiB


def msys_path(path: Path | str) -> str:
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return f"/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def make_boot_image(size: int = BOOT_SIZE, *, magic: bool = True, cert: bool = True) -> bytes:
    buf = bytearray(size)
    if magic:
        buf[0:8] = b"ANDROID!"
    if cert:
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


def populate_v5_tree(root: Path, *, has_vendor: bool = False) -> None:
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
class V6UpgradeTests(unittest.TestCase):
    boot_32m: bytes
    boot_32m_sha: str
    class_tmp: Path
    class_seed: str = "v6-test-seed"
    valid_bundle_a2: Path
    tampered_bundle_a2: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.boot_32m = make_boot_image(BOOT_SIZE)
        cls.boot_32m_sha = sha256_bytes(cls.boot_32m)
        cls.class_tmp = Path(tempfile.mkdtemp(prefix="v6-upgrade-cls-"))
        rfs = make_squashfs(8192, marker=7)
        cls.valid_bundle_a2 = cls._build_tar_into(
            cls.class_tmp / "valid_a2.tar", cls.class_seed, cls.boot_32m, cls.boot_32m_sha, rfs, "6.0.0-alpha.2"
        )
        cls.tampered_bundle_a2 = cls._build_tar_into(
            cls.class_tmp / "tampered_a2.tar", cls.class_seed, cls.boot_32m, cls.boot_32m_sha, rfs, "6.0.0-alpha.2",
            rootfs_sha_override="a" * 64,
        )

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.class_tmp, ignore_errors=True)

    @staticmethod
    def _build_tar_into(
        out: Path, seed: str, boot_bytes: bytes, boot_sha: str, rootfs_bytes: bytes, version: str,
        *, rootfs_sha_override: str | None = None,
    ) -> Path:
        import io
        r_sha = rootfs_sha_override or sha256_bytes(rootfs_bytes)
        ctrl = (
            f"format=lg6151m-sysupgrade-v1\n"
            f"board=fiberhome,lg6151m\n"
            f"version={version}\n"
            f"boot_size={len(boot_bytes)}\n"
            f"rootfs_size={len(rootfs_bytes)}\n"
            f"boot_sha256={boot_sha}\n"
            f"rootfs_sha256={r_sha}\n"
        ).encode("utf-8")
        sig_hex = sha256_bytes(seed.encode("utf-8") + ctrl)
        sig = f"untrusted comment: fake\n{sig_hex}\n".encode("utf-8")
        with tarfile.open(out, "w") as tf:
            for member_name, data in (("CONTROL", ctrl), ("CONTROL.sig", sig), ("boot.img", boot_bytes), ("rootfs.squashfs", rootfs_bytes)):
                ti = tarfile.TarInfo(member_name)
                ti.size = len(data)
                ti.mode = 0o644
                tf.addfile(ti, io.BytesIO(data))
        return out

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="v6-upgrade-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

        self.stubs = self.tmp / "stubs"
        self.stubs.mkdir()
        self.events = self.tmp / "events.log"
        self.seed = "v6-test-seed"
        (self.stubs / "seed").write_text(self.seed, encoding="utf-8", newline="\n")

        self.gate_src = self.tmp / "gate-src"
        populate_v6_tree(self.gate_src)

        self._write_stub("mount", '#!/bin/sh\neval "target=\\$$#"\ncp -a "$LG_TEST_GATE_SRC"/. "$target"/\n')
        self._write_stub("umount", '#!/bin/sh\nrm -rf "$1"/*\n')
        self._write_stub("losetup", '#!/bin/sh\nexit 0\n')
        self._write_stub("sync", '#!/bin/sh\nexit 0\n')
        self._write_stub("reboot", '#!/bin/sh\nprintf "reboot %s\\n" "$*" >> "$LG_TEST_EVENTS"\nexit 0\n')
        self._write_stub(
            "usign",
            '#!/bin/sh\n'
            'seed=$(cat "$(dirname "$0")/seed")\n'
            'mode=$1; m=""; x=""\n'
            'shift\n'
            'while [ $# -gt 0 ]; do\n'
            '  case "$1" in\n'
            '    -m) m=$2; shift 2 ;;\n'
            '    -x) x=$2; shift 2 ;;\n'
            '    -p|-s) shift 2 ;;\n'
            '    -q) shift ;;\n'
            '    *) shift ;;\n'
            '  esac\n'
            'done\n'
            'want=$(sed -n 2p "$x" 2>/dev/null)\n'
            '[ -n "$want" ] || exit 1\n'
            'got=$(printf "%s" "$seed" | cat - "$m" | sha256sum | awk "{print \\$1}")\n'
            '[ "$got" = "$want" ]\n',
        )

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
        self.release.write_text('{\n  "version": "6.0.0-alpha.1"\n}\n', encoding="utf-8", newline="\n")
        self.pubkey = self.tmp / "update.pub"
        self.pubkey.write_text(f"untrusted comment: test\n{self.seed}\n", encoding="utf-8", newline="\n")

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
        rfs_init = make_squashfs(16384, marker=1) + b"\xaa" * 2048
        self.p26.write_bytes(rfs_init)
        self.p39.write_bytes(rfs_init)

    def _write_stub(self, name: str, content: str) -> None:
        p = self.stubs / name
        p.write_text(content, encoding="utf-8", newline="\n")
        p.chmod(p.stat().st_mode | stat.S_IXUSR)

    def _env(self, **extra: str) -> dict[str, str]:
        env = os.environ.copy()
        env.update({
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
            "LG_PUBKEY": msys_path(self.pubkey),
            "LG_USIGN": msys_path(self.stubs / "usign"),
            "LG_SLOT_BIN": msys_path(SLOT_BIN),
            "LG_REBOOT": msys_path(self.stubs / "reboot"),
            "LG_ONCE": "1",
            "LG_TEST_GATE_SRC": msys_path(self.gate_src),
            "LG_TEST_EVENTS": msys_path(self.events),
            "PATH": f"{msys_path(self.stubs)}:{env.get('PATH', '/usr/bin:/bin')}",
        })
        for k, v in extra.items():
            env[k] = v
        return env

    def _run(self, script: Path, *args: str, **env_extra: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [SH, msys_path(script), *args],
            env=self._env(**env_extra),
            capture_output=True,
            text=True,
            timeout=60,
        )

    def _make_bundle(
        self,
        name: str = "bundle.tar",
        *,
        fmt: str = "lg6151m-sysupgrade-v1",
        board: str = "fiberhome,lg6151m",
        version: str = "6.0.0-alpha.2",
        boot_bytes: bytes | None = None,
        rootfs_bytes: bytes | None = None,
        ctrl_boot_size: int | None = None,
        ctrl_rootfs_size: int | None = None,
        boot_sha_override: str | None = None,
        rootfs_sha_override: str | None = None,
        include_sig: bool = True,
        bad_sig: bool = False,
    ) -> Path:
        if boot_bytes is None:
            boot_bytes = self.boot_32m
        if rootfs_bytes is None:
            rootfs_bytes = make_squashfs(8192, marker=2)
        b_sz = len(boot_bytes) if ctrl_boot_size is None else ctrl_boot_size
        r_sz = len(rootfs_bytes) if ctrl_rootfs_size is None else ctrl_rootfs_size
        b_sha = boot_sha_override or (self.boot_32m_sha if boot_bytes is self.boot_32m else sha256_bytes(boot_bytes))
        r_sha = rootfs_sha_override or sha256_bytes(rootfs_bytes)
        ctrl = (
            f"format={fmt}\n"
            f"board={board}\n"
            f"version={version}\n"
            f"boot_size={b_sz}\n"
            f"rootfs_size={r_sz}\n"
            f"boot_sha256={b_sha}\n"
            f"rootfs_sha256={r_sha}\n"
        ).encode("utf-8")
        sig_hex = "0" * 64 if bad_sig else sha256_bytes(self.seed.encode("utf-8") + ctrl)
        sig = f"untrusted comment: fake\n{sig_hex}\n".encode("utf-8")

        out = self.tmp / name
        items: list[tuple[str, bytes]] = [("CONTROL", ctrl)]
        if include_sig:
            items.append(("CONTROL.sig", sig))
        items.extend([("boot.img", boot_bytes), ("rootfs.squashfs", rootfs_bytes)])
        with tarfile.open(out, "w") as tf:
            for member_name, data in items:
                ti = tarfile.TarInfo(member_name)
                ti.size = len(data)
                ti.mode = 0o644
                import io
                tf.addfile(ti, io.BytesIO(data))
        return out

    # --- Structural contracts -------------------------------------------------

    def test_upgrade_contains_no_partition_writes_and_trial_has_no_forensics(self) -> None:
        up_code = "\n".join(
            ln for ln in UPGRADE_BIN.read_text(encoding="utf-8").splitlines()
            if not ln.lstrip().startswith("#")
        )
        self.assertNotRegex(up_code, r"\bdd\b", "lg6151m-upgrade must delegate partition writes to lg6151m-slot")
        self.assertNotRegex(up_code, r"of=/dev/mmcblk0", "lg6151m-upgrade must not write partitions directly")

        tr_code = "\n".join(
            ln for ln in TRIAL_BIN.read_text(encoding="utf-8").splitlines()
            if not ln.lstrip().startswith("#")
        )
        self.assertNotIn("--allow-vendor-forensics", tr_code, "trial rollback must go through rootfs gate")

    # --- Bundle and apply refusals (ADR-0061 decision 12) ---------------------

    def test_verify_and_apply_refusals(self) -> None:
        tiny_boot = make_boot_image(8192)
        cases = [
            ("bad_sig", self._make_bundle("bad_sig.tar", boot_bytes=tiny_boot, ctrl_boot_size=BOOT_SIZE, bad_sig=True), "signature verification failed"),
            ("missing_sig", self._make_bundle("no_sig.tar", boot_bytes=tiny_boot, ctrl_boot_size=BOOT_SIZE, include_sig=False), "missing archive member: CONTROL.sig"),
            ("wrong_format", self._make_bundle("bad_fmt.tar", boot_bytes=tiny_boot, ctrl_boot_size=BOOT_SIZE, fmt="v5.update.v2"), "unsupported format"),
            ("wrong_board", self._make_bundle("bad_brd.tar", boot_bytes=tiny_boot, ctrl_boot_size=BOOT_SIZE, board="vendor,other"), "unsupported board"),
            ("below_floor", self._make_bundle("low_ver.tar", boot_bytes=tiny_boot, ctrl_boot_size=BOOT_SIZE, version="5.0.1"), "anti-rollback"),
            ("bad_boot_size", self._make_bundle("bad_bsz.tar", boot_bytes=tiny_boot, ctrl_boot_size=8192), "invalid boot_size"),
            ("rootfs_over_128m", self._make_bundle("big_rfs.tar", boot_bytes=tiny_boot, ctrl_boot_size=BOOT_SIZE, ctrl_rootfs_size=134217729), "rootfs_size out of range"),
            ("tampered_rootfs", self._make_bundle("tamper.tar", boot_bytes=tiny_boot, ctrl_boot_size=8192 if False else BOOT_SIZE, boot_sha_override="0"*64, rootfs_sha_override="a" * 64), "boot.img size mismatch"),
        ]
        for label, tar_path, expected in cases:
            with self.subTest(label):
                res = self._run(UPGRADE_BIN, "verify", msys_path(tar_path))
                self.assertNotEqual(res.returncode, 0, f"{label} unexpectedly succeeded")
                self.assertIn(expected, res.stderr)

    def test_verify_writes_nothing(self) -> None:
        # Exercise full 32 MiB valid bundle verify + clean state check, and tampered rootfs sha256 refusal.
        res = self._run(UPGRADE_BIN, "verify", msys_path(self.valid_bundle_a2))
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("verify ok: 6.0.0-alpha.2 (floor 6.0.0-alpha.1)", res.stdout)
        self.assertFalse((self.upd / "pending").exists())
        self.assertFalse((self.upd / "trial").exists())
        self.assertFalse((self.upd / "state").exists())

        r_tamper = self._run(UPGRADE_BIN, "verify", msys_path(self.tampered_bundle_a2))
        self.assertNotEqual(r_tamper.returncode, 0)
        self.assertIn("rootfs.squashfs sha256 mismatch", r_tamper.stderr)

    def test_slot_refuses_raw_whole_disk_and_mounted_partition(self) -> None:
        r_raw = self._run(SLOT_BIN, "status", LG_P1="/dev/mmcblk0")
        self.assertNotEqual(r_raw.returncode, 0)
        self.assertIn("refusing raw whole-disk", r_raw.stderr)

        self.mounts.write_text(f"{msys_path(self.p39)} /mnt ext4 rw 0 0\n", encoding="utf-8", newline="\n")
        rfs = self.tmp / "rfs.bin"
        rfs.write_bytes(make_squashfs(8192))
        boot = self.tmp / "boot.bin"
        boot.write_bytes(make_boot_image(8192))
        r_mnt = self._run(
            SLOT_BIN, "write-inactive",
            "--boot", msys_path(boot), "--rootfs", msys_path(rfs),
            "--boot-sha256", sha256_bytes(boot.read_bytes()),
            "--rootfs-sha256", sha256_bytes(rfs.read_bytes()),
            "--yes",
        )
        self.assertNotEqual(r_mnt.returncode, 0)
        self.assertIn("mounted partition", r_mnt.stderr)

    def test_apply_refused_when_trial_or_pending_exists(self) -> None:
        bundle = self._make_bundle("ok.tar", boot_bytes=make_boot_image(8192), ctrl_boot_size=BOOT_SIZE)
        (self.upd / "trial").write_text("slot=b\npeer=a\ndeadline_uptime_s=600\n", encoding="utf-8", newline="\n")
        res = self._run(UPGRADE_BIN, "apply", msys_path(bundle), "--no-backup", "--no-reboot")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("active uncommitted trial", res.stderr)

        (self.upd / "trial").unlink()
        (self.upd / "pending").write_text("mode=ab-apply\nphase=done\n", encoding="utf-8", newline="\n")
        res2 = self._run(UPGRADE_BIN, "apply", msys_path(bundle), "--no-backup", "--no-reboot")
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("pending job exists", res2.stderr)

    # --- Full A/B lifecycle: apply, status, trial, commit, rollback -----------

    def test_full_ab_apply_status_commit_and_post_commit_rollback(self) -> None:
        p26_before = self.p26.read_bytes()
        rfs_payload = make_squashfs(8192, marker=7)
        # Seed dirty non-zero bytes past 64 KiB on p39 to verify 1 MiB overlay-tail clear.
        self.p39.write_bytes(b"\xff" * (2 * 1024 * 1024))

        res = self._run(UPGRADE_BIN, "apply", msys_path(self.valid_bundle_a2), "--no-backup", "--trial", "450")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("reboot", self.events.read_text(encoding="utf-8"))
        self.assertEqual(self.p26.read_bytes(), p26_before, "active slot p26 must remain untouched")

        # Verify overlay tail cleared at 64 KiB boundary (root_sz=8192 -> off_kb=64).
        p39_after = self.p39.read_bytes()
        self.assertEqual(p39_after[:8192], rfs_payload)
        self.assertEqual(p39_after[65536:65536 + 1048576], b"\x00" * 1048576)

        trial_text = (self.upd / "trial").read_text(encoding="utf-8")
        self.assertIn("slot=b\n", trial_text)
        self.assertIn("peer=a\n", trial_text)
        self.assertIn("deadline_uptime_s=450\n", trial_text)
        self.assertNotIn("deadline_s=", trial_text)

        # bootctrl now points to b (0e 00 01 00 00 0f 00 01 00 00)
        bc = self.p1.read_bytes()[2060:2070].hex()
        self.assertEqual(bc, "0e000100000f00010000")

        # Commit on wrong slot (still a) -> refused.
        r_wrong_slot = self._run(UPGRADE_BIN, "commit")
        self.assertNotEqual(r_wrong_slot.returncode, 0)
        self.assertIn("not on the job's slot", r_wrong_slot.stderr)

        # Boot slot b, check status, test wrong version refusal, then commit.
        self.cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8", newline="\n")
        st = self._run(UPGRADE_BIN, "status")
        self.assertEqual(st.returncode, 0, st.stderr)
        for tok in ("running=6.0.0-alpha.1", "floor=6.0.0-alpha.1", "active_slot=b", "state=trial", "trial=b", "pending=mode=ab-apply"):
            self.assertIn(tok, st.stdout)

        r_wrong_ver = self._run(UPGRADE_BIN, "commit")
        self.assertNotEqual(r_wrong_ver.returncode, 0)
        self.assertIn("not on the job's version", r_wrong_ver.stderr)

        self.release.write_text('{\n  "version": "6.0.0-alpha.2"\n}\n', encoding="utf-8", newline="\n")
        r_commit = self._run(UPGRADE_BIN, "commit")
        self.assertEqual(r_commit.returncode, 0, r_commit.stderr)
        self.assertIn("committed 6.0.0-alpha.2; the floor is now 6.0.0-alpha.2", r_commit.stdout)
        self.assertFalse((self.upd / "trial").exists())
        self.assertFalse((self.upd / "pending").exists())
        self.assertIn("floor=6.0.0-alpha.2\n", (self.upd / "state").read_text(encoding="utf-8"))

        # Explicit post-commit rollback lowers the floor back to prev_version (6.0.0-alpha.1).
        r_rb = self._run(UPGRADE_BIN, "rollback", "--no-reboot")
        self.assertEqual(r_rb.returncode, 0, r_rb.stderr)
        self.assertEqual(self.p1.read_bytes()[2060:2070].hex(), "0f000100000e00010000")
        self.assertIn("floor=6.0.0-alpha.1\n", (self.upd / "state").read_text(encoding="utf-8"))

    # --- Trial deadline, gate enforcement on rollback, and boot_done ----------

    def test_trial_deadline_and_automatic_return_leaves_floor_unchanged(self) -> None:
        self.cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8", newline="\n")
        (self.upd / "trial").write_text("slot=b\npeer=a\nversion=6.0.0-alpha.2\ndeadline_uptime_s=600\n", encoding="utf-8", newline="\n")
        (self.upd / "pending").write_text(
            "mode=ab-apply\nversion=6.0.0-alpha.2\ntarget_slot=b\npeer_slot=a\nphase=done\n",
            encoding="utf-8", newline="\n",
        )
        (self.upd / "state").write_text("floor=6.0.0-alpha.1\n", encoding="utf-8", newline="\n")

        # Simulate TRY_b=02 during trial: boot_done must defer TRY clear.
        buf = bytearray(self.p1.read_bytes())
        buf[2066] = 0x02
        self.p1.write_bytes(bytes(buf))
        bd_trial = self._run(BOOT_DONE_BIN)
        self.assertEqual(bd_trial.returncode, 0, bd_trial.stderr)
        self.assertEqual(self.p1.read_bytes()[2066], 0x02, "boot_done must defer TRY clear while in trial")

        # Before deadline: trial watcher takes no action.
        self.uptime.write_text("400.00 100.00\n", encoding="utf-8", newline="\n")
        t1 = self._run(TRIAL_BIN)
        self.assertEqual(t1.returncode, 0, t1.stderr)
        self.assertTrue((self.upd / "trial").exists())

        # Expired but peer fails V6 rootfs gate -> refused, trial kept!
        self.uptime.write_text("601.00 100.00\n", encoding="utf-8", newline="\n")
        populate_v6_tree(self.gate_src, has_vendor=True)
        t_refused = self._run(TRIAL_BIN)
        self.assertNotEqual(t_refused.returncode, 0)
        self.assertTrue((self.upd / "trial").exists())

        # Peer passes gate -> trial switches to a and reboots; floor stays 6.0.0-alpha.1.
        populate_v6_tree(self.gate_src)
        t_ok = self._run(TRIAL_BIN)
        self.assertEqual(t_ok.returncode, 0, t_ok.stderr)
        self.assertFalse((self.upd / "trial").exists())
        self.assertIn("reboot -f", self.events.read_text(encoding="utf-8"))

        # Boot back onto slot a: boot_done buries stale pending job for slot b and clears TRY_a.
        self.cmdline.write_text("console=ttyS0 bootslot=a root=/dev/mmcblk0p26\n", encoding="utf-8", newline="\n")
        buf = bytearray(self.p1.read_bytes())
        buf[2061] = 0x01
        buf[2066] = 0x04
        self.p1.write_bytes(bytes(buf))
        bd_ret = self._run(BOOT_DONE_BIN)
        self.assertEqual(bd_ret.returncode, 0, bd_ret.stderr)
        self.assertFalse((self.upd / "pending").exists())
        self.assertEqual(self.p1.read_bytes()[2061], 0x00)
        self.assertEqual((self.run_dir / "slot.active").read_text(encoding="utf-8").strip(), "a")
        self.assertEqual((self.run_dir / "slot.fallback").read_text(encoding="utf-8").strip(), "b")
        self.assertEqual((self.upd / "state").read_text(encoding="utf-8").strip(), "floor=6.0.0-alpha.1")

    def test_boot_done_resets_stale_oob_floor(self) -> None:
        (self.upd / "state").write_text("floor=6.0.0-beta.1\ncommitted=6.0.0-beta.1\n", encoding="utf-8", newline="\n")
        self.release.write_text('{\n  "version": "6.0.0-alpha.1"\n}\n', encoding="utf-8", newline="\n")
        res = self._run(BOOT_DONE_BIN)
        self.assertEqual(res.returncode, 0, res.stderr)
        state = (self.upd / "state").read_text(encoding="utf-8")
        self.assertIn("floor=6.0.0-alpha.1\n", state)
        self.assertIn("oob_reset=1\n", state)

    # --- V6 & V5 Rootfs Gate necessity tests (ADR-0061 decision 10 & 13) -----

    def test_rootfs_gate_conditions_necessary_and_v5_interop_accepted(self) -> None:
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

        populate_v5_tree(self.gate_src)
        self.assertEqual(run_gate_case().returncode, 0, "valid V5 rootfs must pass V5 interop gate")

        populate_v5_tree(self.gate_src, has_vendor=True)
        self.assertNotEqual(run_gate_case().returncode, 0, "V5 rootfs with vendor marker must be refused")

    # --- Per-slot overlay hook (ADR-0061 decision 8) -------------------------

    def test_per_slot_overlay_isolates_slots(self) -> None:
        data_root = self.tmp / "data-mnt"
        ovl_mnt = self.tmp / "ovl-mnt"
        p46 = self.tmp / "mmcblk0p46"
        p46.write_bytes(b"\0")
        mount_stub = self.stubs / "ovl-mount"
        mount_stub.write_text(
            "#!/bin/sh\n"
            'printf "mount %s\\n" "$*" >> "$LG_TEST_OVL_LOG"\n'
            "exit 0\n",
            encoding="utf-8", newline="\n",
        )
        mount_stub.chmod(0o755)
        for slot in ("a", "b"):
            with self.subTest(slot=slot):
                log = self.tmp / f"ovl-{slot}.log"
                cmdline = self.tmp / f"cmdline-{slot}"
                cmdline.write_text(f"console=ttyS0 bootslot={slot} root=/dev/mmcblk0p26\n", encoding="utf-8", newline="\n")
                script = (
                    f"INITRAMFS=''\n"
                    f"LG_CMDLINE='{msys_path(cmdline)}'\n"
                    f"LG_DATA_DEV='{msys_path(p46)}'\n"
                    f"LG_DATA_MNT='{msys_path(data_root)}'\n"
                    f"LG_MOUNTS='{msys_path(self.mounts)}'\n"
                    f"LG_OVL_DIR='{msys_path(ovl_mnt)}'\n"
                    f"LG_MOUNT_BIN='{msys_path(mount_stub)}'\n"
                    f"LG_TEST_OVL_LOG='{msys_path(log)}'\n"
                    f"export LG_TEST_OVL_LOG\n"
                    f"boot_run_hook() {{ printf 'hook:%s\\n' \"$1\" >> '{msys_path(log)}'; }}\n"
                    f"fopivot() {{ printf 'fopivot:%s:%s:%s\\n' \"$1\" \"$2\" \"$3\" >> '{msys_path(log)}'; }}\n"
                    f"ramoverlay() {{ printf 'ramoverlay\\n' >> '{msys_path(log)}'; }}\n"
                    f". '{msys_path(OVERLAY_HOOK)}'\n"
                    f"do_mount_root\n"
                )
                res = subprocess.run([SH, "-c", script], capture_output=True, text=True, timeout=15)
                self.assertEqual(res.returncode, 0, res.stderr)
                ev = log.read_text(encoding="utf-8")
                self.assertIn(f"--bind {msys_path(data_root)}/v6/overlay/{slot} {msys_path(ovl_mnt)}", ev)
                self.assertIn("fopivot:", ev)
                self.assertNotIn("ramoverlay", ev)
                self.assertIn("hook:preinit_mount_root", ev)
                self.assertTrue((data_root / "v6" / "overlay" / slot / "upper").is_dir())
                self.assertTrue((data_root / "v6" / "overlay" / slot / "work").is_dir())


if __name__ == "__main__":
    unittest.main(verbosity=2)
