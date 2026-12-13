#!/usr/bin/env python3
"""Host unit tests for tools/devkit/stocktrip.py (ADR-0068 V6 <-> Stock round trip)."""
from __future__ import annotations

import hashlib
import io
import os
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import rawshell  # noqa: E402
import stocktrip  # noqa: E402

V6_PASS = {
    "checks": {
        "openwrt_release": True,
        "procd_exec": True,
        "boot_done_exec": True,
        "no_vendor_boot_done": True,
    },
    "pass": True,
}


def make_boot_bytes(marker: bytes = b"cert1") -> bytes:
    data = bytearray(rawshell.PART_BYTES["p25"])
    data[:8] = b"ANDROID!"
    data[4096:4096 + len(marker)] = marker
    return bytes(data)


def make_rootfs_bytes(used: int = 8192) -> bytes:
    data = bytearray(used)
    data[:4] = b"hsqs"
    data[40:48] = used.to_bytes(8, "little")
    return bytes(data)


class StocktripTests(unittest.TestCase):
    def test_extract_bundle_control_and_verify_v6_pair(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            boot_bytes = make_boot_bytes()
            rootfs_bytes = make_rootfs_bytes()
            bsha = hashlib.sha256(boot_bytes).hexdigest()
            rsha = hashlib.sha256(rootfs_bytes).hexdigest()
            tar_path = td_p / "lg6151m-v6-sysupgrade.tar"
            with tarfile.open(tar_path, "w") as tf:
                ctrl = f"boot_sha256={bsha}\nrootfs_sha256={rsha}\n".encode()
                for name, raw in (("CONTROL", ctrl), ("boot.img", boot_bytes), ("rootfs.squashfs", rootfs_bytes)):
                    ti = tarfile.TarInfo(name)
                    ti.size = len(raw)
                    tf.addfile(ti, io.BytesIO(raw))

            ext_b, ext_r = stocktrip.extract_bundle(tar_path, td_p / "out")
            dig = stocktrip.verify_v6_pair(ext_b, ext_r, set(), "", allow_custom=True, gate=lambda _: V6_PASS)
            self.assertEqual(dig["boot"], bsha)
            self.assertEqual(dig["rootfs"], rsha)

            bad_gate = {"checks": {"no_vendor_boot_done": False}, "pass": False}
            with self.assertRaises(stocktrip.Refused):
                stocktrip.verify_v6_pair(ext_b, ext_r, set(), "", allow_custom=True, gate=lambda _: bad_gate)

    def test_v6_rootfs_gate_parser_and_page_is_stock(self) -> None:
        self.assertTrue(stocktrip.idle("pending=none\n", "active_slot=a\ntrial=none\n"))
        self.assertFalse(stocktrip.idle("pending=6.0.0\n", "trial=none\n"))
        self.assertFalse(stocktrip.idle("pending=none\n", "trial=b\n"))

        self.assertFalse(stocktrip.page_is_stock(b"<html><a href='/cgi-bin/luci'>OpenWrt LuCI</a></html>"))
        self.assertFalse(stocktrip.page_is_stock(b"<html>/api/v1 status</html>"))
        self.assertTrue(stocktrip.page_is_stock(b"<html><script src='/fhrom/login.html'></script></html>"))

    def test_to_stock_trigger_uses_uncommitted_switch_and_verifies_ticket(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            s_boot = td_p / "stock-boot.img"
            s_rootfs = td_p / "stock-rootfs.squashfs"
            s_boot.write_bytes(make_boot_bytes())
            s_rootfs.write_bytes(make_rootfs_bytes())
            rows = {
                "boot_a": {"sha256": rawshell.file_digest(s_boot)},
                "rootfs_stock_extent": {"sha256": rawshell.file_digest(s_rootfs)},
                "rootfs_stock": {"sha256": rawshell.padded_digest(s_rootfs, rawshell.PART_BYTES["p26"])},
            }
            v6_b = hashlib.sha256(b"v6b").hexdigest()
            v6_r = hashlib.sha256(b"v6r").hexdigest()
            slot_st = (
                f"active_slot=a\ntrial=none\n"
                f"slot_a_boot_sha256={v6_b}\nslot_a_rootfs_sha256={v6_r}\n"
                f"slot_b_boot_sha256={rows['boot_a']['sha256']}\n"
                f"slot_b_rootfs_sha256={rows['rootfs_stock_extent']['sha256']}\n"
            )
            calls: list[str] = []

            def fake_ssh(_a, cmd: str) -> str:
                calls.append(cmd)
                if "lg6151m-upgrade status" in cmd:
                    return "pending=none\n"
                if "lg6151m-slot status --hashes" in cmd:
                    return slot_st
                if "cat /data/v6/roundtrip/ticket.tsv" in cmd:
                    return f"boot\t{v6_b}\t/data/v6/roundtrip/boot.img\nrootfs\t{v6_r}\t/data/v6/roundtrip/rootfs.squashfs\n"
                if "lg6151m-sha256" in cmd or "sha256sum" in cmd:
                    return f"{v6_b}\n{v6_r}\n"
                return ""

            ns = mock.Mock(host="192.168.9.1", key=td_p / "id", clean_v6_data=False,
                           slot_bin="lg6151m-slot", dry_run=False, wait=1.0, settle=0.0, backup=None)
            with mock.patch.object(stocktrip, "ssh", side_effect=fake_ssh), \
                 mock.patch.object(stocktrip, "wait_for_stock", return_value="stock"):
                rc = stocktrip._to_stock_trigger(ns, rows, {})
            self.assertEqual(rc, 0)
            self.assertTrue(any("lg6151m-slot switch b --uncommitted --allow-vendor-forensics --yes" in c
                                for c in calls))

    def test_clean_v6_data_refuses_without_verified_backup(self) -> None:
        rows = {
            "boot_a": {"sha256": "a" * 64},
            "rootfs_stock_extent": {"sha256": "b" * 64},
        }
        slot_st = (
            "active_slot=a\ntrial=none\n"
            "slot_b_boot_sha256=" + ("a" * 64) + "\n"
            "slot_b_rootfs_sha256=" + ("b" * 64) + "\n"
        )
        ns = mock.Mock(host="192.168.9.1", key=Path("k"), clean_v6_data=True,
                       slot_bin="lg6151m-slot", dry_run=False, backup=None)
        with mock.patch.object(stocktrip, "ssh", side_effect=["pending=none\n", slot_st]):
            with self.assertRaises(stocktrip.Refused):
                stocktrip._to_stock_trigger(ns, rows, {})

    def test_requires_yes_for_mutating_commands(self) -> None:
        with self.assertRaises(SystemExit) as ctx:
            stocktrip.main(["to-stock"])
        self.assertEqual(ctx.exception.code, 2)
        with self.assertRaises(SystemExit) as ctx2:
            stocktrip.main(["to-v6"])
        self.assertEqual(ctx2.exception.code, 2)

    def test_free_cmd_uses_df_not_stat_and_push_uses_root_user(self) -> None:
        self.assertIn("df -kP", stocktrip.FREE_CMD)
        self.assertNotIn("stat ", stocktrip.FREE_CMD)
        ns = mock.Mock(host="192.168.9.1", key=Path("k"))
        with mock.patch.object(stocktrip.subprocess, "run", return_value=mock.Mock(returncode=0, stdout="", stderr="")) as m_run:
            stocktrip.push(ns, Path("local.bin"), "/tmp/remote.bin")
        argv = m_run.call_args[0][0]
        self.assertIn("--user", argv)
        self.assertEqual(argv[argv.index("--user") + 1], "root")


if __name__ == "__main__":
    unittest.main()
