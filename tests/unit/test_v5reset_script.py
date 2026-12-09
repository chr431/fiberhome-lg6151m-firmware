"""v5reset and S08v5reset, run for real (ADR-0043).

/usr/sbin/v5reset is a busybox sh script, so its host test executes it under
the workstation's POSIX sh (Git Bash on Windows, bash anywhere else) against
a /data of its own making - the script takes V5_* overrides for exactly this
venue, so the test runs the artifact and not a copy of it.

What these tests hold: `plan` writes nothing; `request` refuses without
--yes and while an update is pending; `boot` removes every `remove` row,
recreates the directories with their modes, keeps every `keep` row and
anything no row names, and takes the marker only at the end; a table that
names a path a reset may not touch removes nothing; and the rc.d step exits
zero whatever happens, because a reset must never cost a boot.

Two checks depend on a POSIX filesystem - the recreated modes, and a symlink
being removed rather than followed. On a host without them (Windows) those
two checks prove less; the gate runs on Linux, where they run in full.
"""
from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _update_harness import find_sh, msys_path  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
V5RESET = ROOT / "rootfs/usr/sbin/v5reset"
S08 = ROOT / "rootfs/etc/rc.d/S08v5reset"
TABLE = ROOT / "configs/reset/paths.tsv"

# The venue: one file under every remove row, one under the rows that must
# stay, and two paths no row names at all.
REMOVED = {
    "v5/etc/wifi.json": '{"ssid":"mine"}\n',
    "v5/etc/macs.conf": "# the operator's MAC override (no address in this tree)\n",
    "v5/etc/nested/deep.conf": "x\n",
    "v5/secrets/wifi_psk": "not-a-real-one\n",
    "v5/plugins/uplink-authd": "#!/bin/sh\nexit 0\n",
    "v5/dropbear/dropbear_ed25519_host_key": "key\n",
    "v5/stats/2026-11.tsv": "a\tb\n",
    "v5/dnsmasq.leases": "one lease line, its address left out of this tree\n",
}
KEPT = {
    "v5/update/state": "floor=5.0.0-alpha.39.dev.1\n",
    "v5/rollback/pair": "x\n",
    "v5/logs/messages.log": "line\n",
    "v5/logs/boot.log": "line\n",
    "v5/incidents.tsv": "row\n",
    "v5/dnsmasq.conf": "conf\n",
    "v5/dnsmasq.d/upstream.conf": "server=x\n",
    "v5/run/dnsmasq.pid": "123\n",
    "v5/storage.pin": "/data/v5/rollback/pair\n",
    "v5/state/s0/x": "x\n",
    "v5/bin/nft": "x\n",
    "v5/modem/record": "x\n",
}
UNNAMED = {
    "v5/something-no-row-names/thing": "x\n",
    "elsewhere/thing": "x\n",
}
MARKER = "v5/run/v5reset.requested"
POSIX_FS = os.name != "nt"


def table_rows() -> list[list[str]]:
    rows = []
    for line in TABLE.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#") or line.startswith("action\t"):
            continue
        rows.append(line.split("\t"))
    return rows


def snapshot(root: Path) -> tuple[dict, set]:
    """Every file's digest and every directory: what "writes nothing" means."""
    files, dirs = {}, set()
    for p in root.rglob("*"):
        rel = p.relative_to(root).as_posix()
        if p.is_symlink():
            files[rel] = "link:" + os.readlink(p)
        elif p.is_dir():
            dirs.add(rel)
        else:
            files[rel] = hashlib.sha256(p.read_bytes()).hexdigest()
    return files, dirs


class V5ResetScriptTest(unittest.TestCase):
    def setUp(self):
        if find_sh() is None:
            self.skipTest("no POSIX sh available")
        self.tmp = Path(tempfile.mkdtemp(prefix="v5reset-test-"))
        self.data = self.tmp / "data"
        self.update = self.data / "v5/update"
        self.table = TABLE
        for rel, text in {**REMOVED, **KEPT, **UNNAMED}.items():
            p = self.data / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text, encoding="utf-8")
        self.log = self.tmp / "boot.log"

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def env(self, extra: dict | None = None) -> dict:
        env = {k: v for k, v in os.environ.items() if not k.startswith("V5_")}
        env.update({
            "V5_DATA": msys_path(self.data),
            "V5_RESET_PATHS": msys_path(self.table),
            "V5_UPDATE_DIR": msys_path(self.update),
        })
        env.update(extra or {})
        return env

    def run_reset(self, *argv: str, extra: dict | None = None) -> subprocess.CompletedProcess:
        command = 'exec "$@"'
        return subprocess.run(["sh", "-c", command, "sh", msys_path(V5RESET), *argv],
                              env=self.env(extra), capture_output=True, encoding="utf-8",
                              errors="replace", timeout=120)

    def run_boot_step(self, reset: Path = V5RESET) -> subprocess.CompletedProcess:
        env = self.env({"V5_RESET": msys_path(reset), "V5_LOG": msys_path(self.log)})
        return subprocess.run(["sh", msys_path(S08)], env=env, capture_output=True,
                              encoding="utf-8", errors="replace", timeout=120)

    def marker(self) -> Path:
        return self.data / MARKER

    # ---- plan ------------------------------------------------------------
    def test_plan_names_every_row_and_writes_nothing(self):
        before = snapshot(self.data)
        p = self.run_reset("plan")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("request=(none)", p.stdout)
        for action, rel, mode, _owner, _holds in table_rows():
            self.assertRegex(p.stdout, r"(?m)^%s\s+%s\s+%s\s+" % (action, re.escape(rel), re.escape(mode)),
                             "plan does not name %s %s\n%s" % (action, rel, p.stdout))
        # three files and the directory one of them is in: the count is of
        # everything below the row, not of the directory's own entries.
        self.assertIn("directory, 4 entries", p.stdout, "v5/etc has three files below it")
        self.assertEqual(snapshot(self.data), before, "plan wrote something")

    def test_plan_refuses_a_missing_table(self):
        p = self.run_reset("plan", extra={"V5_RESET_PATHS": msys_path(self.tmp / "no such table")})
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("no table", p.stderr)

    # ---- request ---------------------------------------------------------
    def test_request_needs_an_explicit_yes(self):
        p = self.run_reset("request", "--by", "key")
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("refusing without --yes", p.stderr)
        self.assertFalse(self.marker().exists())

    def test_request_is_refused_while_an_update_is_pending(self):
        self.update.mkdir(parents=True, exist_ok=True)
        (self.update / "pending").write_text("job\n", encoding="utf-8")
        p = self.run_reset("request", "--yes", "--by", "key")
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("update job is pending", p.stderr)
        self.assertFalse(self.marker().exists())

    def test_request_stages_a_marker_and_removes_nothing(self):
        before = snapshot(self.data)
        p = self.run_reset("request", "--yes", "--by", "key")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("staged", p.stdout)
        text = self.marker().read_text(encoding="utf-8")
        self.assertIn("format=v5.reset.request.v1\n", text)
        self.assertIn("by=key\n", text)
        self.assertRegex(text, r"(?m)^utc=\d{4}-\d{2}-\d{2}T")
        after = snapshot(self.data)
        for rel, digest in before[0].items():
            self.assertEqual(after[0].get(rel), digest, "request changed %s" % rel)
        self.assertNotIn("v5reset.requested.new", {k.rsplit("/", 1)[-1] for k in after[0]})

    def test_request_refuses_a_table_that_escapes_v5(self):
        bad = self.tmp / "bad.tsv"
        bad.write_text(TABLE.read_text(encoding="utf-8") +
                       "remove\tv5/../elsewhere\t0755\tnobody\ta row that must never run\n",
                       encoding="utf-8")
        p = self.run_reset("request", "--yes", extra={"V5_RESET_PATHS": msys_path(bad)})
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("may not touch", p.stderr)
        self.assertFalse(self.marker().exists())

    # ---- boot ------------------------------------------------------------
    def test_boot_without_a_request_is_a_no_op(self):
        before = snapshot(self.data)
        p = self.run_reset("boot")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout, "")
        self.assertEqual(snapshot(self.data), before)

    def test_boot_removes_the_table_and_keeps_the_rest(self):
        self.assertEqual(self.run_reset("request", "--yes", "--by", "key").returncode, 0)
        p = self.run_reset("boot")
        self.assertEqual(p.returncode, 0, p.stderr)
        for rel in REMOVED:
            self.assertFalse((self.data / rel).exists(), "a remove row survived: %s" % rel)
        for rel in KEPT:
            self.assertEqual((self.data / rel).read_text(encoding="utf-8"), KEPT[rel],
                             "boot touched %s" % rel)
        for rel in UNNAMED:
            self.assertTrue((self.data / rel).exists(), "a path no row names was taken: %s" % rel)
        # The directories come back: an owner that writes /data/v5/etc/x.json
        # must not be the first thing to find the directory missing.
        for action, rel, _mode, _owner, _holds in table_rows():
            if action == "remove" and rel != "v5/dnsmasq.leases":
                self.assertTrue((self.data / rel).is_dir(), "%s did not come back" % rel)
        self.assertFalse(self.marker().exists(), "the marker stayed after a finished reset")
        self.assertRegex(p.stdout, r"(?m)^emptied v5/etc \(mode 0755\)$")
        self.assertRegex(p.stdout, r"(?m)^removed v5/dnsmasq\.leases$")
        self.assertRegex(p.stdout, r"(?m)^reset done by=key requested=\d{4}-")

    def test_boot_is_idempotent_and_quiet_the_second_time(self):
        self.assertEqual(self.run_reset("request", "--yes").returncode, 0)
        self.assertEqual(self.run_reset("boot").returncode, 0)
        before = snapshot(self.data)
        p = self.run_reset("boot")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout, "")
        self.assertEqual(snapshot(self.data), before)

    def test_the_directories_come_back_with_their_modes(self):
        self.assertEqual(self.run_reset("request", "--yes").returncode, 0)
        self.assertEqual(self.run_reset("boot").returncode, 0)
        for action, rel, mode, _owner, _holds in table_rows():
            if action != "remove" or mode == "-":
                continue
            got = oct(os.stat(self.data / rel).st_mode & 0o777)
            want = "0o%o" % int(mode, 8)  # the table says 0755; Python prints 0o755
            if POSIX_FS or got != "0o777":
                self.assertEqual(got, want, "%s came back as %s, the table says %s" % (rel, got, mode))

    def test_a_symlink_is_taken_away_and_never_followed(self):
        target = self.data / "target"
        target.mkdir()
        (target / "precious").write_text("keep me\n", encoding="utf-8")
        etc = self.data / "v5/etc"
        shutil.rmtree(etc)
        try:
            etc.symlink_to(target, target_is_directory=True)
        except (OSError, NotImplementedError):
            return  # this host cannot make a symlink; the gate's Linux run can
        self.assertEqual(self.run_reset("request", "--yes").returncode, 0)
        p = self.run_reset("boot")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertFalse(etc.is_symlink(), "the link is still there")
        self.assertTrue((target / "precious").exists(), "the reset followed the link")
        self.assertTrue(etc.is_dir())

    def test_a_table_that_changed_under_a_staged_request_removes_nothing(self):
        self.assertEqual(self.run_reset("request", "--yes").returncode, 0)
        before = snapshot(self.data)
        bad = self.tmp / "bad.tsv"
        bad.write_text("remove\tv5\t0755\tnobody\tthe whole tree\n", encoding="utf-8")
        p = self.run_reset("boot", extra={"V5_RESET_PATHS": msys_path(bad)})
        self.assertNotEqual(p.returncode, 0)
        self.assertTrue(self.marker().exists(), "a failed reset lost its request")
        after = snapshot(self.data)
        for rel, digest in before[0].items():
            self.assertEqual(after[0].get(rel), digest, "a refused table changed %s" % rel)
        self.assertEqual(before[1], after[1])

    # ---- cancel ----------------------------------------------------------
    def test_cancel_withdraws_a_staged_request(self):
        self.assertEqual(self.run_reset("request", "--yes").returncode, 0)
        p = self.run_reset("cancel")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("withdrawn", p.stdout)
        self.assertFalse(self.marker().exists())
        self.assertEqual(self.run_reset("boot").stdout, "", "the withdrawn request still ran")

    def test_cancel_with_nothing_staged_says_so(self):
        p = self.run_reset("cancel")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("nothing to withdraw", p.stdout)

    def test_the_usage_names_the_four_commands_and_an_unknown_one_exits_two(self):
        p = self.run_reset("--help")
        self.assertEqual(p.returncode, 0)
        for word in ("plan", "request", "cancel", "boot"):
            self.assertIn(word, p.stdout)
        self.assertEqual(self.run_reset("explode").returncode, 2)

    # ---- the rc.d step ---------------------------------------------------
    def test_the_boot_step_exits_zero_and_logs_what_happened(self):
        before = snapshot(self.data)
        p = self.run_boot_step()
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertFalse(self.log.exists() and "emptied" in self.log.read_text(encoding="utf-8"),
                         "the boot step removed something with no request staged")
        self.assertEqual(self.run_reset("request", "--yes", "--by", "key").returncode, 0)
        p = self.run_boot_step()
        self.assertEqual(p.returncode, 0, p.stderr)
        text = self.log.read_text(encoding="utf-8")
        self.assertIn("emptied v5/etc (mode 0755)", text)
        self.assertRegex(text, r"reset done by=key")
        for rel in REMOVED:
            self.assertFalse((self.data / rel).exists(), rel)
        for rel in KEPT:
            self.assertTrue((self.data / rel).exists(), rel)

    def test_the_boot_step_exits_zero_without_the_tool(self):
        p = self.run_boot_step(reset=self.tmp / "no-such-v5reset")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("nothing done", self.log.read_text(encoding="utf-8"))

    def make_leds(self) -> Path:
        led_root = self.tmp / "leds"
        for ch in ("lg6851f:5g-good", "lg6851f:5g-bad", "lg6851f:5g-fair",
                   "lg6851f:4g-good", "lg6851f:4g-fair", "lg6851f:4g-bad",
                   "lg6851f:wifi"):
            d = led_root / ch
            d.mkdir(parents=True)
            (d / "brightness").write_text("99\n", encoding="utf-8")
        return led_root

    def test_early_boot_reset_key_stages_with_yes_executes_and_blinks_red(self):
        keyd = self.tmp / "v5keyd-stub"
        keyd.write_text("#!/bin/sh\nexit 10\n", encoding="utf-8")
        keyd.chmod(0o755)
        led_root = self.make_leds()
        env = self.env({
            "V5_RESET": msys_path(V5RESET),
            "V5_LOG": msys_path(self.log),
            "V5_KEYD": msys_path(keyd),
            "V5_LED_ROOT": msys_path(led_root),
            "V5_LED_DELAY": "0",
        })
        p = subprocess.run(["sh", msys_path(S08)], env=env, capture_output=True,
                           encoding="utf-8", errors="replace", timeout=120)
        self.assertEqual(p.returncode, 0, p.stderr)
        text = self.log.read_text(encoding="utf-8")
        self.assertIn("physical Reset key held >= 5s", text)
        self.assertIn("emptied v5/etc (mode 0755)", text)
        self.assertIn("reset done by=boot-key", text)
        for rel in REMOVED:
            self.assertFalse((self.data / rel).exists(), rel)
        for rel in KEPT:
            self.assertTrue((self.data / rel).exists(), rel)
        self.assertEqual((led_root / "lg6851f:5g-fair/brightness").read_text(encoding="utf-8").strip(), "0")
        self.assertEqual((led_root / "lg6851f:4g-bad/brightness").read_text(encoding="utf-8").strip(), "0")
        self.assertEqual((led_root / "lg6851f:wifi/brightness").read_text(encoding="utf-8").strip(), "0")

    def test_early_boot_wps_key_switches_slot_and_blinks_green(self):
        keyd = self.tmp / "v5keyd-stub"
        keyd.write_text("#!/bin/sh\nexit 11\n", encoding="utf-8")
        keyd.chmod(0o755)
        slot_calls = self.tmp / "slot.calls"
        slot_stub = self.tmp / "v5slot-stub"
        slot_stub.write_text(
            f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{msys_path(slot_calls)}"\nexit 0\n',
            encoding="utf-8",
        )
        slot_stub.chmod(0o755)
        cmdline = self.tmp / "cmdline"
        cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8")
        led_root = self.make_leds()
        reboot_log = self.tmp / "reboot.log"
        rb = self.tmp / "reboot-stub"
        rb.write_text(f'#!/bin/sh\nprintf "reboot %s\\n" "$*" > "{msys_path(reboot_log)}"\nexit 0\n', encoding="utf-8")
        rb.chmod(0o755)
        env = self.env({
            "V5_RESET": msys_path(V5RESET),
            "V5_LOG": msys_path(self.log),
            "V5_KEYD": msys_path(keyd),
            "V5_V5SLOT": msys_path(slot_stub),
            "V5_PROC_CMDLINE": msys_path(cmdline),
            "V5_LED_ROOT": msys_path(led_root),
            "V5_LED_DELAY": "0",
            "V5_REBOOT": msys_path(rb),
        })
        p = subprocess.run(["sh", msys_path(S08)], env=env, capture_output=True,
                           encoding="utf-8", errors="replace", timeout=120)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(slot_calls.read_text(encoding="utf-8").strip(), "switch a --yes")
        self.assertEqual(reboot_log.read_text(encoding="utf-8").strip(), "reboot -f")
        self.assertIn("physical WPS key held >= 5s at boot; switching to slot a",
                      self.log.read_text(encoding="utf-8"))
        self.assertEqual((led_root / "lg6851f:5g-good/brightness").read_text(encoding="utf-8").strip(), "0")
        self.assertEqual((led_root / "lg6851f:4g-good/brightness").read_text(encoding="utf-8").strip(), "0")
        self.assertEqual((led_root / "lg6851f:wifi/brightness").read_text(encoding="utf-8").strip(), "0")


if __name__ == "__main__":
    unittest.main()
