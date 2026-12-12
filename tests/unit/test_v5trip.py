"""v5trip.py - unified Stock <-> V5 round-trip gates and raw-shell session tests (ADR-0051).

Everything here is built under a temp dir: no COM port, no SSH, no unsquashfs
(the four-fold gate is injected where needed), nothing written in the tree.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import io
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import types
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))
SH = shutil.which("sh")

import lk_console  # noqa: E402
import lk_flash  # noqa: E402
import rawshell  # noqa: E402
import stock_web  # noqa: E402
import v5trip  # noqa: E402

PASS = {"checks": {"rcs": True}, "pass": True}
FAIL = {"checks": {"toor_passwd": False}, "pass": False}
MD5 = hashlib.md5(b"x").hexdigest()


def boot_image(marker: bytes = b"cert1") -> bytes:
    data = bytearray(rawshell.PART_BYTES["p25"])
    data[:8] = b"ANDROID!"
    data[4096:4096 + len(marker)] = marker
    return bytes(data)


def rootfs_image(used: int = 8192, pad_to: int = 8192) -> bytes:
    data = bytearray(pad_to)
    data[:4] = b"hsqs"
    data[40:48] = used.to_bytes(8, "little")
    return bytes(data)


def lock_rows_for(boot: Path, rootfs: Path) -> dict:
    return {"boot_a": {"sha256": rawshell.file_digest(boot)},
            "rootfs_stock_extent": {"sha256": rawshell.file_digest(rootfs)},
            "rootfs_stock": {"sha256": rawshell.padded_digest(rootfs, rawshell.PART_BYTES["p26"])}}


def slot_status(backup: Path) -> dict:
    """What v5slot would print for a box holding exactly the capture's bytes."""
    status = {}
    for slot, (rootfs_part, boot_part) in rawshell.SLOT.items():
        whole = backup / (rootfs_part + ".img")
        extent = rawshell.squashfs_extent_bytes(whole)
        status["slot_%s_boot_sha256" % slot] = rawshell.file_digest(backup / (boot_part + ".img"))
        status["slot_%s_rootfs_sha256" % slot] = rawshell.prefix_digest(whole, extent)
        status["slot_%s_rootfs_bytes" % slot] = str(extent)
    return status


class FakeConsole:
    """A console that echoes what it is given and answers from a queue."""

    def __init__(self, answers):
        self.answers = list(answers)
        self.sent = []

    def paced(self, text, wait=2.0, pace=0.006, until=None):
        self.sent.append(text)
        echo = text + "\r\n"
        marks = () if until is None else ((until,) if isinstance(until, bytes) else tuple(until))
        if marks and any(mark in echo.encode() for mark in marks):
            return echo
        return echo + self.answers.pop(0) if self.answers else echo

    def drain(self, seconds, until=None):
        return self.answers.pop(0) if self.answers else ""

    def reset(self):
        self.sent.append("<BREAK> b")


class StockEncoders(FakeConsole):
    """The RP0103 raw shell encoders: OpenSSL 3 reads stdin; no base64 applet."""

    def __init__(self, answers, files: dict):
        super().__init__(answers)
        self.files = files

    def paced(self, text, wait=2.0, pace=0.006, until=None):
        found = re.match(r'echo B64START; (.+); echo B64END; echo "R(\d+)"=\$\?$', text)
        if not found:
            return super().paced(text, wait, pace, until)
        self.sent.append(text)
        words = found.group(1).split()
        if words[0] == "cat" and words[2:5] == ["|", "openssl", "base64"]:
            block = base64.b64encode(self.files[words[1]]).decode() + "\r\n"
        elif words[:2] == ["openssl", "base64"]:
            block = "base64: Use -help for summary.\r\n"
        else:
            block = "/bin/sh: base64: not found\r\n"
        return "~ # B64START\r\n" + block + "B64END\r\nR%s=0\r\n" % found.group(2)


class SimConsole:
    """A raw shell on a console: echo, real answers, and a boot at the end."""

    BOOT = "[PROFILE] ::: mt_gpio_set_default(fdt) takes 2 ms\r\n" + "lk line\r\n" * 3000 + "V5_ROOTFS_READY\r\n"

    def __init__(self, root, digests, cmdline):
        self.root, self.digests, self.cmdline = root, digests, cmdline
        self.sent = []
        self.after = [self.BOOT]
        self.closed = False
        self.booting = False

    def trap(self, timeout=600.0):
        return True

    def enter_raw_shell(self, boot_wait=120.0, extra_cmdline=""):
        return True

    def close(self):
        self.closed = True

    prepare = lk_console.Console.prepare
    background_job_runs = lk_console.Console.background_job_runs
    mount_data = lk_console.Console.mount_data

    def reset(self):
        self.sent.append("<BREAK> b")

    def drain(self, seconds, until=None):
        return self.after.pop(0) if self.booting and self.after else ""

    def value(self, cmd):
        if cmd == "cat /proc/cmdline":
            return self.cmdline.strip()
        if cmd == "uname -r":
            return "6.18.44-v5"
        if cmd.startswith("sha256sum /proc/uptime"):
            return "a" * 64
        if cmd.startswith("md5sum /proc/uptime"):
            return "b" * 32
        found = re.match(r"cat (/mnt/dp\d+) \| (sha256sum|md5sum) \| cut -c1-\d+$", cmd)
        if found:
            return self.digests[found.group(1)[len("/mnt/d"):]]
        found = re.match(r"cat (/mnt/data/.+) \| (sha256sum|md5sum) \| cut -c1-\d+$", cmd)
        if found:
            path = self.root / found.group(1)[len("/mnt/"):]
            return hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else "not-there"
        if cmd.startswith("find / -xdev"):
            return "321"
        if "init=/bin/sh" in cmd:
            return "1"
        return ""

    def code(self, cmd):
        if cmd.startswith("mkdir -p /mnt/data") or cmd.startswith("chmod 600"):
            return 0
        return int(cmd.startswith("grep -q") or cmd.startswith("cat /mnt/data/v5/roundtrip/ticket.tsv"))

    def paced(self, text, wait=2.0, pace=0.006, until=None):
        self.sent.append(text)
        out = text + "\r\n"
        found = re.search(r"echo ([A-Z]+)_\$\?", text)
        if found:
            out += found.group(1) + "_0\r\n"
        if "echo BG_DONE ) &" in text:
            out += "BG_DONE\r\n"
        found = re.match(r'echo "V(\d+)"="\$\((.*)\)"$', text)
        if found:
            out += "V%s=%s\r\n" % (found.group(1), self.value(found.group(2)))
        found = re.match(r'(.+); echo "R(\d+)"=\$\?$', text)
        if found:
            out += "R%s=%d\r\n" % (found.group(2), self.code(found.group(1)))
        found = re.match(r'echo "B(\d+)"="\$\(dd if=/mnt/dp1 .*\)$', text)
        if found:
            out += "B%s=%s\r\n" % (found.group(1), base64.b64encode(bytes.fromhex("0f000100000e00010000")).decode())
        if text.startswith("sh /mnt/data/v5/tmp/.lkplan.sh"):
            out += "plan start\nALL OK verified: p26 p25\nrebooting\n"
            self.booting = True
        if text == "sync; reboot -f":
            out += "reboot: Restarting system\r\n"
            self.booting = True
        return out


class V5TripTests(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)

    def write(self, name: str, data: bytes) -> Path:
        path = self.dir / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    # ---- archive, pair, bundle, and pubkey gates
    def test_stock_archive_and_v5_pair_gates(self):
        boot = self.write("stock-p38-boot_b.img", boot_image())
        rootfs = self.write("stock-p39-rootfs_b.squashfs", rootfs_image())
        rows = lock_rows_for(boot, rootfs)
        self.assertEqual(v5trip.verify_stock_archive(self.dir, rows), (boot, rootfs))
        rootfs.write_bytes(rootfs_image(used=8193))
        with self.assertRaises(v5trip.Refused):
            v5trip.verify_stock_archive(self.dir, rows)
        boot.unlink()
        with self.assertRaises(v5trip.Refused):
            v5trip.verify_stock_archive(self.dir, rows)

        v_boot = self.write("boot.img", boot_image())
        v_rootfs = self.write("rootfs.squashfs", rootfs_image())
        v_rows = {rawshell.file_digest(v_rootfs)}
        ledger = "row %s\n" % rawshell.file_digest(v_boot)
        got = v5trip.verify_v5_pair(v_boot, v_rootfs, v_rows, ledger, gate=lambda p: PASS)
        self.assertEqual(got["rootfs_bytes"], 8192)
        with self.assertRaises(v5trip.Refused):
            v5trip.verify_v5_pair(v_boot, v_rootfs, set(), ledger, gate=lambda p: PASS)
        # --allow-custom bypasses ledger, never the 4-fold gate or cert1 header
        custom = v5trip.verify_v5_pair(v_boot, v_rootfs, set(), "", allow_custom=True, gate=lambda p: PASS)
        self.assertEqual(custom["boot"], rawshell.file_digest(v_boot))
        with self.assertRaises(v5trip.Refused):
            v5trip.verify_v5_pair(v_boot, v_rootfs, v_rows, ledger, allow_custom=True, gate=lambda p: FAIL)
        with self.assertRaises(v5trip.Refused):
            v5trip.verify_v5_pair(v_boot, v_rootfs, v_rows, ledger, allow_custom=True, gate=lambda p: None)
        v_boot.write_bytes(boot_image(b"xxxxx"))
        with self.assertRaises(v5trip.Refused):
            v5trip.verify_v5_pair(v_boot, v_rootfs, v_rows, ledger, allow_custom=True, gate=lambda p: PASS)

    def test_bundle_extraction_and_backup_pair_extraction(self):
        b_path = self.write("src-boot.img", boot_image())
        r_path = self.write("src-rootfs.squashfs", rootfs_image(used=8000, pad_to=8192))
        manifest = self.write(
            "manifest",
            ("format=v5.update.v2\nversion=5.0.0-beta.1\nboot_sha256=%s\nrootfs_sha256=%s\n"
             % (rawshell.file_digest(b_path), rawshell.file_digest(r_path))).encode("utf-8"),
        )
        bundle = self.dir / "test.v5u"
        with tarfile.open(bundle, "w") as tf:
            tf.add(b_path, arcname="boot.img")
            tf.add(r_path, arcname="rootfs.squashfs")
            tf.add(manifest, arcname="manifest")
        out = self.dir / "ext"
        gb, gr = v5trip.extract_bundle(bundle, out)
        self.assertEqual(rawshell.file_digest(gb), rawshell.file_digest(b_path))
        self.assertEqual(rawshell.file_digest(gr), rawshell.file_digest(r_path))

        # Tampered manifest is refused
        manifest.write_bytes(b"boot_sha256=" + b"0" * 64 + b"\n")
        bad_bundle = self.dir / "bad.v5u"
        with tarfile.open(bad_bundle, "w") as tf:
            tf.add(b_path, arcname="boot.img")
            tf.add(r_path, arcname="rootfs.squashfs")
            tf.add(manifest, arcname="manifest")
        with self.assertRaises(v5trip.Refused):
            v5trip.extract_bundle(bad_bundle, self.dir / "ext2")

        # Backup pair extraction selects the booted slot
        for boot_part, rootfs_part in (("p25", "p26"), ("p38", "p39")):
            self.write("bk/" + boot_part + ".img", boot_image())
            self.write("bk/" + rootfs_part + ".img", rootfs_image(used=8000, pad_to=16384))
        for slot, rootfs_part, boot_part in (("a", "p26", "p25"), ("b", "p39", "p38")):
            (self.dir / "bk" / "state.txt").write_text(
                "Linux v5\nroot=/dev/mmcblk0%s bootslot=%s\n" % (rootfs_part, slot), encoding="utf-8")
            got_b, got_r = v5trip.pair_from_backup(self.dir / "bk", self.dir / ("out-" + slot))
            self.assertEqual((got_b.name, got_r.stat().st_size), (boot_part + ".img", 8192))

    def test_ssh_pubkey_validation_and_staging(self):
        priv = self.write("agent_key", b"dummy")
        pub = self.write("agent_key.pub", b"ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAITestKey user@host\n")
        self.assertIn("ssh-ed25519", v5trip.read_ssh_pubkey(None, priv))
        bad = self.write("bad.pub", b"not-a-valid-key\n")
        with self.assertRaises(v5trip.Refused):
            v5trip.read_ssh_pubkey(bad, priv)

        digest = hashlib.sha256(pub.read_bytes()).hexdigest()
        con = FakeConsole(["R1=0\r\n", "R2=0\r\n", "V3=" + digest + "\r\n"])
        raw = rawshell.Raw(con)
        raw.hasher = "sha256sum"
        report = {}
        with mock.patch.object(rawshell.lk_write, "send_file", return_value=True), redirect_stdout(io.StringIO()):
            v5trip.stage_ssh_pubkey_raw(con, raw, pub.read_text(encoding="utf-8"), self.dir, report)
        self.assertEqual(report["ssh_pubkey_staged"], digest)
        self.assertIn("chmod 600 /mnt/data/v5/etc/authorized_keys", "\n".join(con.sent))

    # ---- rawshell transport & session ending
    def test_rawshell_console_encoding_markers_and_session_end(self):
        raw = rawshell.Raw(FakeConsole(["V1=" + MD5 + "\r\n~ # \r\n"]))
        self.assertEqual(raw.val("md5sum x | cut -c1-32"), MD5)
        raw = rawshell.Raw(FakeConsole(["R1=0\r\n"]))
        self.assertEqual(raw.sh("true")[1], 0)

        ten = bytes(range(10))
        con = FakeConsole(["R1=0\r\n", "B2=" + base64.b64encode(ten).decode() + "\r\n"])
        raw = rawshell.Raw(con)
        raw.hasher = "sha256sum"
        self.assertEqual(rawshell.read_bootctrl(raw), ten)
        self.assertTrue(con.sent[-1].startswith('echo "B2"="$(dd if=/mnt/dp1'))

        remote = "/mnt/data/v5/roundtrip/.config.tar"
        blob = b"settings" * 50
        digest = hashlib.sha256(blob).hexdigest()
        scon = StockEncoders(["V1=" + digest + "\r\n", "V2=%d\r\n" % len(blob), "", ""], {remote: blob})
        sraw = rawshell.Raw(scon)
        sraw.hasher = "sha256sum"
        self.assertEqual(rawshell.pull_small(sraw, remote, notes={}), blob)

        self.assertTrue(rawshell.shell_answers(FakeConsole(["RAW42_1\r\n"])))
        self.assertFalse(rawshell.shell_answers(FakeConsole(["RAW42_0\r\n"])))
        self.assertTrue(rawshell.boot_image_ok(self.write("b1", boot_image())))
        self.assertFalse(rawshell.boot_image_ok(self.write("b2", boot_image(b"xxxxx"))))

        self.enterContext(redirect_stdout(io.StringIO()))
        boot = "[PROFILE] ::: mt_gpio_set_default(fdt) takes 2 ms\r\n"
        nothing = (0.0, 0.0)
        self.assertEqual(rawshell.reboot_session(FakeConsole([boot]), {}, True, waits=nothing), "rebooting")
        self.assertEqual(rawshell.reboot_session(FakeConsole([]), {}, False, waits=nothing), "lk-not-caught")
        self.assertEqual(rawshell.reboot_session(FakeConsole(["", "RAW42_1\r\n", "", boot]), {}, True, waits=nothing),
                         "reboot -f")
        self.assertEqual(rawshell.reboot_session(FakeConsole(["", "RAW42_1\r\n", "", "", boot]), {}, True, waits=nothing),
                         "sysrq")
        out = io.StringIO()
        with redirect_stdout(out):
            state = rawshell.reboot_session(FakeConsole(["", "RAW42_1\r\n", "", "", ""]), {}, True, waits=nothing)
        self.assertEqual(state, "stranded")
        self.assertIn("Power-cycle it manually", out.getvalue())

    def test_hop_one_runs_end_to_end_on_a_simulated_console(self):
        boot = self.write("boot.img", boot_image())
        rootfs = self.write("rootfs.squashfs", rootfs_image())
        for name in ("p25", "p38"):
            self.write(name + ".img", boot_image())
        for name in ("p26", "p39"):
            self.write(name + ".img", rootfs_image(used=8000, pad_to=16384))
        bundle = self.dir / "root" / "data" / "v5" / "update" / "bundle"
        bundle.mkdir(parents=True)
        (bundle / "boot.img").write_bytes(boot.read_bytes())
        (bundle / "rootfs.squashfs").write_bytes(rootfs.read_bytes())
        digests = {
            part: (rawshell.padded_digest(self.dir / (part + ".img"), rawshell.PART_BYTES[part])
                   if part in ("p26", "p39") else rawshell.file_digest(self.dir / (part + ".img")))
            for part in ("p25", "p26", "p38", "p39")
        }
        con = SimConsole(self.dir / "root", digests,
                         "console=ttyS0,921600n1 init=/bin/sh root=/dev/mmcblk0p26 bootslot=a\n")
        sent_files = []
        with (mock.patch.object(v5trip, "Console", return_value=con),
              mock.patch.object(v5trip, "start_kicker", return_value=threading.Event()),
              mock.patch.object(rawshell.lk_write, "send_file",
                                side_effect=lambda c, local, remote, wait: sent_files.append(remote) or True),
              redirect_stdout(io.StringIO())):
            a = argparse.Namespace(
                port="COM0", log_dir=str(self.dir / "evidence"), trap_timeout=1.0, reboot="ssh",
                host="192.0.2.1", stock_host="", key=None,
                pc_ip=None, depot_port=0, transfer="auto", rehearse=True, backup=str(self.dir),
                stock_dir=self.dir, hold=False, timeout=1.0,
            )
            report = {}
            src = v5trip.phase_serial(a, {"boot": boot, "rootfs": rootfs}, {}, report)
        self.assertEqual(src, {"boot": "/data/v5/update/bundle/boot.img",
                               "rootfs": "/data/v5/update/bundle/rootfs.squashfs"})
        self.assertEqual((report["images_from"], report["bootslot"]), ("ticket", "a"))
        self.assertEqual((report["written"], report["hop1"]), (["p26", "p25"], "rebooting"))
        self.assertEqual(sent_files, ["v5/tmp/.lkplan.sh"])

    # ---- to-stock gates, whole-partition read-back, DHCP wait, and clean-v5-data
    def test_to_stock_helpers_and_whole_reads(self):
        self.assertTrue(v5trip.idle("running=x\npending=none\n", "active_slot=a\ntrial=none\n"))
        self.assertFalse(v5trip.idle("pending=ab-apply\n", "trial=none\n"))
        self.assertFalse(v5trip.idle("pending=none\n", "trial=600\n"))
        self.assertEqual(v5trip.try_byte({"slot_b": "pri:0x0e try:0x04 succ:0x01"}, "b"), 4)
        self.assertEqual(v5trip.pad_blocks(48607232), 20901)
        with self.assertRaises(v5trip.Refused):
            v5trip.pad_blocks(48607233)
        self.assertEqual(v5trip.need_bytes(False) - v5trip.need_bytes(True), v5trip.TICKET_BYTES)

        boot = b"ANDROID!" + bytes(32 * 1024 * 1024 - 8)
        for name, data in (("p25.img", boot), ("p38.img", boot),
                           ("p26.img", rootfs_image(8000, 8192)), ("p39.img", rootfs_image(9000, 12288))):
            self.write("cap/" + name, data)
        status = slot_status(self.dir / "cap")
        self.assertTrue(v5trip.backup_matches_status(self.dir / "cap", status))
        self.assertFalse(v5trip.backup_matches_status(self.dir / "cap", dict(status, slot_b_rootfs_sha256="0" * 64)))

        plan = v5trip.serial_plan("b" * 64, "r" * 64, "sha256", "t")
        first_boot = min(plan.index("mmcblk0p25"), plan.index("mmcblk0p38"))
        self.assertLess(plan.index("mmcblk0p26"), first_boot)
        self.assertLess(plan.index("mmcblk0p39"), first_boot)
        self.assertEqual(v5trip.FREE_CMD, "stat -f -c '%a %S' /data")

        pairs = shlex.split(v5trip.twins_cmd().split("for pair in ", 1)[1].split("; do", 1)[0])
        self.assertEqual(len(pairs), len(v5trip.TWIN_PAIRS))
        if SH is not None:
            stubs = ("v5sha256() { case \"$1\" in /proc/self/fd/0) echo \"direct $2\";; "
                     "*) echo \"buffered $1 $2\";; esac; }; dd() { echo medium; }; ")
            done = subprocess.run([SH, "-c", stubs + v5trip.whole_reads_cmd({"p38": 33554432, "p39": 8192})],
                                  capture_output=True, text=True, check=True)
            self.assertEqual(v5trip.parse_whole(done.stdout), {
                "p38": {"buffered": "buffered /dev/mmcblk0p38 33554432", "direct": "direct 33554432"},
                "p39": {"buffered": "buffered /dev/mmcblk0p39 8192", "direct": "direct 8192"}})

    def test_verify_whole_retries_stale_cache_and_wait_finds_stock_lease(self):
        hx = "b" * 64
        stale = "B p38 short\nD p38 %s\n" % hx
        good = "B p38 %s\nD p38 %s\n" % (hx, hx)
        wrong = "B p38 short\nD p38 other\n"
        answers = [stale, good]
        calls = []

        def fake_ssh(_a, cmd):
            calls.append(cmd)
            return answers[min(len(calls), len(answers)) - 1]

        report = {}
        with mock.patch.object(v5trip, "ssh", fake_ssh), mock.patch.object(v5trip.time, "sleep"), redirect_stdout(io.StringIO()):
            reads = v5trip.verify_whole(None, {"p38": 33554432}, {"p38": hx}, report, "slot b")
        self.assertEqual(reads["p38"]["buffered"], hx)
        self.assertEqual(report["readback"]["tries"], 2)

        answers[:] = [wrong]
        calls.clear()
        with mock.patch.object(v5trip, "ssh", fake_ssh), redirect_stdout(io.StringIO()):
            with self.assertRaises(v5trip.Refused):
                v5trip.verify_whole(None, {"p38": 33554432}, {"p38": hx}, {}, "slot b")

        # wait_for_stock reads vendor address across interfaces when stock comes up on another NIC
        now = [1000.0]
        state = {"table": "before", "down": False, "asked": []}
        before = [(24, stock_web.ipv4("192.168.9.0"), "", "21"), (0, 0, "192.168.9.1", "21")]
        after = [(24, stock_web.ipv4("192.168.8.0"), "", "40"), (0, 0, "192.168.8.1", "40")]
        with (mock.patch.object(v5trip.time, "time", lambda: now[0]),
              mock.patch.object(v5trip.time, "sleep", lambda s: (now.__setitem__(0, now[0] + s),
                                                                  state.__setitem__("table", "after"),
                                                                  state.__setitem__("down", True))),
              mock.patch.object(stock_web, "routes", lambda: before if state["table"] == "before" else after),
              mock.patch.object(v5trip.tripbackup, "run_text",
                                side_effect=v5trip.tripbackup.CommandError(["ssh"], 255, "no route")),
              mock.patch.object(v5trip, "ssh_ok", lambda a, cmd, host=None: not state["down"]),
              mock.patch.object(stock_web, "http_answers",
                                lambda url: (state["asked"].append(url),
                                             (200, b"frmLoad login.html") if "192.168.8.1" in url else None)[1]),
              redirect_stdout(io.StringIO())):
            a = argparse.Namespace(host="192.168.9.1", stock_host="", wait=1500.0, settle=60.0, key=Path("k"))
            rep = {}
            self.assertEqual(v5trip.wait_for_stock(a, rep), "stock")
        self.assertEqual(rep["outcome"]["address"], "192.168.8.1")

    def test_trigger_modes_clean_v5_data_and_cli_defaults(self):
        self.assertNotIn("/data/v5/run", v5trip.V5_DATA_CLEAN_TARGETS)
        self.assertNotIn(v5trip.HANG_FILE, v5trip.V5_DATA_CLEAN_TARGETS)
        self.assertIn("/data/v5/roundtrip", v5trip.V5_DATA_CLEAN_TARGETS)

        parsed = v5trip.build_parser().parse_args(["to-v5", "--yes"])
        self.assertEqual(parsed.reboot, "manual")
        with redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
            with self.assertRaises(SystemExit) as caught:
                v5trip.main(["to-v5", "--reboot", "stock-web", "--yes"])
        self.assertEqual(caught.exception.code, 2)

        rows = {"boot_a": {"sha256": "b" * 64}, "rootfs_stock": {"sha256": "r" * 64},
                "rootfs_stock_extent": {"sha256": "e" * 64}}
        ssh_cmds = []
        v5slot_help = {"txt": "switch <a|b> [--trial SEC]\n"}

        def fake_ssh(_a, cmd):
            ssh_cmds.append(cmd)
            if cmd == "v5update status":
                return "pending=none\n"
            if cmd == "v5slot status --hashes":
                return ("active_slot=a\nslot_b=pri:0x0e try:0x01 succ:0x01\n"
                        "slot_b_boot_sha256=%s\nslot_b_rootfs_sha256=%s\n" % ("b" * 64, "e" * 64))
            if "v5sha256" in cmd:
                return "B p38 %s\nD p38 %s\nB p39 %s\nD p39 %s\n" % ("b" * 64, "b" * 64, "r" * 64, "r" * 64)
            if "--help" in cmd:
                return v5slot_help["txt"]
            return "3"

        # 1. Older image without --uncommitted falls back to boot-hang=3 and preserves /data/v5/run
        a = argparse.Namespace(host="192.168.9.1", stock_host="", key=Path("k"),
                               dry_run=False, clean_v5_data=True, backup=None, wait=60.0, settle=1.0,
                               v5slot="v5slot", trigger_mode="auto")
        rep_hang = {"backup": str(self.dir)}
        with (mock.patch.object(v5trip, "ssh", fake_ssh),
              mock.patch.object(v5trip, "wait_for_stock", return_value="stock"),
              redirect_stdout(io.StringIO())):
            rc = v5trip._to_stock_trigger(a, rows, rep_hang)
        self.assertEqual(rc, 0)
        self.assertEqual(rep_hang["trigger_mode"], "boot-hang")
        clean_calls = [c for c in ssh_cmds if c.startswith("rm -rf ")]
        self.assertEqual(len(clean_calls), 1)
        self.assertNotIn("/data/v5/run", clean_calls[0])

        # 2. --trigger-mode switch refuses if v5slot lacks --uncommitted
        a_sw = argparse.Namespace(**{**vars(a), "trigger_mode": "switch"})
        with mock.patch.object(v5trip, "ssh", fake_ssh), redirect_stdout(io.StringIO()):
            with self.assertRaises(v5trip.Refused):
                v5trip._to_stock_trigger(a_sw, rows, {"backup": str(self.dir)})

        # 3. With --uncommitted present, auto selects fast switch instead of boot-hang
        ssh_cmds.clear()
        v5slot_help["txt"] = "switch <a|b> [--uncommitted] [--yes]\n"
        rep_sw = {"backup": str(self.dir)}
        with (mock.patch.object(v5trip, "ssh", fake_ssh),
              mock.patch.object(v5trip, "wait_for_stock", return_value="stock"),
              redirect_stdout(io.StringIO())):
            rc = v5trip._to_stock_trigger(a, rows, rep_sw)
        self.assertEqual(rc, 0)
        self.assertEqual(rep_sw["trigger_mode"], "switch-uncommitted")
        self.assertIn("v5slot switch b --uncommitted --allow-vendor-forensics --yes", ssh_cmds)
        self.assertFalse(any("boot-hang" in c and "printf" in c for c in ssh_cmds))
        sw_idx = next(i for i, c in enumerate(ssh_cmds) if "v5slot switch " in c)
        rm_idx = next(i for i, c in enumerate(ssh_cmds) if c.startswith("rm -rf "))
        self.assertLess(sw_idx, rm_idx, "clean-v5-data must run after v5slot switch")

        with mock.patch("socket.gethostbyname_ex", return_value=("h", [], ["10.192.53.120", "169.254.162.221"])):
            self.assertEqual(v5trip.detect_pc_ip("192.168.9.1"), "169.254.162.221")

        boot = self.write("boot.img", boot_image())
        rootfs = self.write("rootfs.squashfs", rootfs_image())
        for argv in (["to-v5", "--boot", str(boot), "--rootfs", str(rootfs)],
                     ["to-stock"],
                     ["restore-settings", "--dir", str(self.dir), "--target", "v5"]):
            with redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as caught:
                    v5trip.main(argv)
            self.assertEqual(caught.exception.code, 2)

    def test_backup_report_carries_the_real_rc_when_capture_raises(self):
        out = self.dir / "backup"
        log_dir = self.dir / "evidence"
        error = v5trip.tripbackup.CommandError(
            ["ssh", "dd if=/dev/mmcblk0p1 bs=1 skip=2060 count=10 | od -An -tx1"],
            127, "ash: line 0: od: not found")
        with (mock.patch.dict(os.environ, {"V5_LOCAL_DIR": str(self.dir / "local")}),
              mock.patch.object(v5trip.tripbackup, "capture", side_effect=error),
              redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO())):
            rc = v5trip.main(["backup", "--host", "192.0.2.10",
                              "--out", str(out), "--log-dir", str(log_dir)])
        self.assertEqual(rc, 1)
        report = json.loads((log_dir / "report.json").read_text(encoding="utf-8"))
        self.assertEqual(report["rc"], 1)
        self.assertIn("od: not found", report["error"])


if __name__ == "__main__":
    unittest.main()
