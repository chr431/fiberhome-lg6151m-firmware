"""S05v5logd's kernel-record archive and panic budget, the script run whole.

A panic leaves its record in a ramoops zone the kernel shows again at the
next boot. S05v5logd copies it to /data/v5/crash and counts it for the
panic budget (ADR-0050: three in a row switch the slot). Measured on the box
on 2026-12-02: the storage pass had deleted the copies while the records
stayed in the zone, so every boot re-copied them as new panics and walked
the budget up - and the counter it walked was in the same trimmable class,
so it never reached three either way.

The script now runs whole on a host: its V5_* defaults are the box's paths
(tests/unit/test_image_pstore.py keeps the statement order), and these tests
point them at a venue - a directory for the zone, a file for the bootctrl
partition, stubs for mount, v5slot, reboot and v5logd - and boot it the way
the box does: /run empty, the records the previous boot left, one new boot
id.

The same venue shows what the script says as well as what it does (2026-12-05:
a panic was a file and a counter and nothing else - no line in the log, no row
in the ledger). The v5ctl stub records the lines it is asked to log; the
intake file is the one v5health reads.
"""
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from typing import Callable

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc" / "rc.d" / "S05v5logd"
SH = shutil.which("sh")
EPOCH = 1_700_000_000
BOOT_A = "11111111-1111-4111-8111-111111111111"
BOOT_B = "22222222-2222-4222-8222-222222222222"
# bootctrl in /dev/mmcblk0p1 (ADR-0050): A at 2060..2062, B at 2065..2067.
P1_A_PRI, P1_A_TRY, P1_B_PRI, P1_B_TRY = 2060, 2061, 2065, 2066

RECORDING = 'printf "%s %s\\n" "${0##*/}" "$*" >> "$EVENTS"\nexit 0\n'
# The kernel zone refuses an unlink: what a backend without erase looks like.
RM_REFUSING_ZONE = """#!/bin/sh
[ "$1" = "-f" ] && shift
for p in "$@"; do
    case "$p" in
        "$V5_PSTORE"/*) exit 1 ;;
    esac
done
exec /bin/rm "$@"
"""


def dump(text: str, mtime: int) -> tuple[str, int]:
    return (text, mtime)


class Venue:
    """One box: its /data, /run, the zone, the bootctrl partition and the stubs."""

    def __init__(self, base: Path):
        self.base = base
        self.logs = base / "data/v5/logs"
        self.logs.mkdir(parents=True)
        self.archive = base / "data/v5/crash"
        self.run = base / "run"
        self.zone = base / "zone"
        self.bin = base / "bin"
        self.refusing = base / "refusing"
        for path in (self.run, self.zone, self.bin, self.refusing):
            path.mkdir()
        self.events = base / "events"
        self.cmdline = base / "cmdline"
        self.boot_id = base / "boot_id"
        self.p1 = base / "mmcblk0p1"
        self.mounts = base / "mounts"
        self.kmsg = base / "kmsg"
        self.mounts.write_text("", encoding="utf-8")
        # /data/v5/run: where a staged request lives until the boot reads it.
        self.data_run = base / "data/v5/run"
        self.data_run.mkdir(parents=True)
        self.requested = self.data_run / "reboot.requested"
        self.reset_marker = self.data_run / "v5reset.requested"
        self.pending = base / "data/v5/update/pending"
        self.stub(self.bin, "mount", RECORDING)
        self.v5slot = self.stub(self.bin, "v5slot", RECORDING)
        self.reboot = self.stub(self.bin, "reboot", RECORDING)
        self.stub(self.bin, "sync", RECORDING)
        self.stub(self.bin, "v5logd", RECORDING)
        self.v5ctl = self.stub(self.bin, "v5ctl", RECORDING)
        self.stub(self.bin, "umount", RECORDING)
        self.stub(self.bin, "dmesg", 'printf "the boot ring\\n"\n')
        self.stub(self.refusing, "rm", RM_REFUSING_ZONE)

    @staticmethod
    def stub(where: Path, name: str, body: str) -> Path:
        path = where / name
        path.write_text("#!/bin/sh\n" + body, encoding="utf-8", newline="\n")
        path.chmod(0o755)
        return path

    def boot(self, records: dict[str, tuple[str, int]] | None = None, boot_id: str = BOOT_A,
             slot: str = "a", peer_try: int = 0, refusing_release: bool = False,
             p1: bool = True, failing_copy: bool = False, requested: bool = False,
             pending: str | None = None, reset: bool = False,
             before: Callable[[], object] | None = None) -> subprocess.CompletedProcess:
        """What a reboot into `slot` finds: /run empty, the zone as the previous
        boot left it, the peer's TRY as Preloader keeps it - and what, if
        anything, says the last boot was meant to end: init's marker
        (`requested`), the update's pending job (`pending`, its text), the
        reset key's staged request (`reset`). `before` runs once the venue is
        reset and before the script: where a test plays the previous boot."""
        records = records or {}
        for stale in self.run.iterdir():
            stale.unlink()
        for stale in self.data_run.iterdir():
            stale.unlink()
        if self.pending.exists():
            self.pending.unlink()
        if before is not None:
            before()
        if requested:
            self.requested.write_text("%s\n" % BOOT_B, encoding="utf-8")
        if pending is not None:
            self.pending.parent.mkdir(parents=True, exist_ok=True)
            self.pending.write_text(pending, encoding="utf-8")
        if reset:
            self.reset_marker.write_text("staged\n", encoding="utf-8")
        for stale in self.zone.iterdir():
            stale.unlink()
        for name, (text, mtime) in records.items():
            record = self.zone / name
            record.write_text(text, encoding="utf-8", newline="\n")
            os.utime(record, (mtime, mtime))
        self.boot_id.write_text(boot_id + "\n", encoding="utf-8")
        self.cmdline.write_text("console=ttyS0 root=/dev/mmcblk0p26 bootslot=%s\n" % slot,
                                encoding="utf-8")
        if p1:
            raw = bytearray(4096)
            raw[P1_A_PRI] = 0x01 if slot == "a" else 0x00
            raw[P1_B_PRI] = 0x01 if slot == "b" else 0x00
            raw[P1_A_TRY if slot == "b" else P1_B_TRY] = peer_try
            self.p1.write_bytes(bytes(raw))
        elif self.p1.exists():
            self.p1.unlink()
        first = self.refusing if refusing_release or failing_copy else self.bin
        env = {
            "PATH": "%s:%s:/usr/bin:/bin" % (first, self.bin),
            "EVENTS": str(self.events),
            "V5_RUN": str(self.run),
            "V5_DATA": str(self.base / "data/v5"),
            "V5_CRASH": str(self.archive),
            "V5_PSTORE": str(self.zone),
            "V5_MOUNTS": str(self.mounts),
            "V5_BOOT_ID": str(self.boot_id),
            "V5_P1": str(self.p1),
            "V5_CMDLINE": str(self.cmdline),
            "V5_V5SLOT": str(self.v5slot),
            "V5_REBOOT": str(self.reboot),
            "V5_V5LOGD": str(self.bin / "v5logd"),
            "V5_V5CTL": str(self.v5ctl),
            "V5_KMSG": str(self.kmsg),
            "V5_REBOOT_REQUESTED": str(self.requested),
            "V5_PENDING": str(self.pending),
            "V5_RESET_MARKER": str(self.reset_marker),
        }
        if failing_copy:
            Venue.stub(self.refusing, "cp", "exit 1\n")
        return subprocess.run([SH, str(SCRIPT)], capture_output=True, text=True,
                              env=env, timeout=60)

    def said(self) -> list[tuple[str, str]]:
        """What the script put in the log, as (level, text), in order."""
        out = []
        for line in self.recorded("v5ctl"):
            found = re.search(r" logline --src \S+ --level (\S+) (.*)$", line)
            if found:
                out.append((found.group(1), found.group(2)))
        return out

    def intake(self) -> list[list[str]]:
        """The incident ledger's intake, row by row, field by field."""
        path = self.run / "incidents.intake"
        if not path.exists():
            return []
        return [line.split("\t") for line in path.read_text(encoding="utf-8").splitlines()]

    def archived(self) -> dict[str, str]:
        return {p.name: p.read_text(encoding="utf-8")
                for p in sorted(self.archive.iterdir())} if self.archive.exists() else {}

    def in_zone(self) -> list[str]:
        return sorted(p.name for p in self.zone.iterdir())

    def streak(self) -> str:
        path = self.logs / "panic-streak"
        return path.read_text(encoding="utf-8").strip() if path.exists() else "-"

    def recorded(self, *tools: str) -> list[str]:
        """What the stubs were asked, one line each; only `tools` when named."""
        if not self.events.exists():
            return []
        lines = [" ".join(line.split())
                 for line in self.events.read_text(encoding="utf-8").splitlines()]
        if tools:
            lines = [line for line in lines if line.split()[0] in tools]
        return lines

    def decisions(self) -> list[str]:
        """The lines that move the box: a slot switch, the flush, a reboot."""
        return self.recorded("v5slot", "sync", "reboot")


@unittest.skipIf(SH is None, "no POSIX sh available")
class PanicArchiveTests(unittest.TestCase):
    def setUp(self):
        self.base = Path(tempfile.mkdtemp(prefix="v5-panic-archive-"))
        self.addCleanup(shutil.rmtree, self.base, True)
        self.box = Venue(self.base)

    def boot(self, **kw):
        result = self.box.boot(**kw)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "", "a step complained: it is not best-effort")
        return result

    def test_a_dump_is_saved_by_its_own_time_and_released(self):
        self.boot(records={"dmesg-ramoops-0": dump("a panic\n", EPOCH)})
        self.assertEqual(self.box.archived(), {"%d-dmesg-ramoops-0" % EPOCH: "a panic\n"})
        self.assertEqual(self.box.in_zone(), [], "a saved record still holds its zone")
        self.assertEqual(self.box.streak(), "1")

    def test_a_record_the_zone_would_not_release_is_counted_once(self):
        records = {"dmesg-ramoops-0": dump("a panic\n", EPOCH)}
        self.boot(records=records, refusing_release=True)
        self.assertEqual(self.box.in_zone(), ["dmesg-ramoops-0"])
        self.assertEqual(self.box.streak(), "1")
        # Three more boots over the same record, the zone still refusing.
        for _ in range(3):
            self.boot(records=records, refusing_release=True)
        self.assertEqual(self.box.streak(), "1", "one panic was counted at every boot")
        self.assertEqual(self.box.archived(), {"%d-dmesg-ramoops-0" % EPOCH: "a panic\n"})
        # The zone gives it up at last: released, and still not a new panic.
        self.boot(records=records)
        self.assertEqual(self.box.in_zone(), [])
        self.assertEqual(self.box.streak(), "1")
        self.assertEqual(self.box.decisions(), [], "nothing was switched or rebooted")

    def test_a_second_dump_in_the_same_second_is_not_the_saved_one(self):
        saved = "5-dmesg-ramoops-0"
        self.box.archive.mkdir()
        (self.box.archive / saved).write_text("the crash before\n", encoding="utf-8")
        self.boot(records={"dmesg-ramoops-0": dump("a panic before the clock\n", 5)})
        self.assertEqual(self.box.archived(), {
            saved: "the crash before\n",
            "5.%s-dmesg-ramoops-0" % BOOT_A: "a panic before the clock\n"})
        self.assertEqual(self.box.streak(), "1")
        self.assertEqual(self.box.in_zone(), [])

    def test_a_console_tail_is_named_by_the_boot_that_reads_it(self):
        self.boot(records={"console-ramoops-0": dump("the tail of boot one\n", 4)})
        self.assertEqual(self.box.archived(), {"%s-console-ramoops-0" % BOOT_A: "the tail of boot one\n"})
        self.boot(records={"console-ramoops-0": dump("the tail of boot two\n", 4)},
                 boot_id=BOOT_B)
        self.assertEqual(sorted(self.box.archived()), [
            "%s-console-ramoops-0" % BOOT_A, "%s-console-ramoops-0" % BOOT_B])
        self.assertEqual(self.box.streak(), "-", "a console tail is not a panic")
        self.assertEqual(self.box.in_zone(), [])

    def test_a_copy_that_fails_leaves_the_record_in_the_zone(self):
        self.boot(records={"dmesg-ramoops-0": dump("a panic\n", EPOCH)}, failing_copy=True)
        self.assertEqual(self.box.in_zone(), ["dmesg-ramoops-0"],
                         "a record was released without a copy")
        self.assertEqual(self.box.streak(), "-")

    def test_three_panics_in_a_row_switch_to_the_peer_and_reboot(self):
        for n in range(3):
            self.boot(records={"dmesg-ramoops-0": dump("panic %d\n" % n, EPOCH + n)},
                     boot_id=BOOT_A if n % 2 == 0 else BOOT_B)
        self.assertEqual(self.box.decisions(),
                         ["v5slot switch b --yes", "sync", "reboot -f"],
                         "the switch must be on the disk before the box goes down")
        self.assertEqual(self.box.streak(), "0", "the switch spent the budget")

    def test_from_slot_b_the_peer_is_a(self):
        for n in range(3):
            self.boot(records={"dmesg-ramoops-0": dump("panic %d\n" % n, EPOCH + n)}, slot="b")
        self.assertEqual(self.box.decisions(), ["v5slot switch a --yes", "sync", "reboot -f"])

    def test_a_refused_switch_keeps_the_count_and_says_why(self):
        """The box, 2026-12-02: three panics, the counter at 0, the box still
        on its slot, and nothing in the log - v5slot had been refused and its
        stderr thrown away. A refusal is spoken now, and the budget is not
        spent by it: the next panic asks again."""
        Venue.stub(self.box.bin, "v5slot",
                   'echo "v5slot: cannot mkdir /mnt/v5slot-gate" >&2\nexit 1\n')
        for n in range(3):
            result = self.boot(records={"dmesg-ramoops-0": dump("panic %d\n" % n, EPOCH + n)})
        self.assertEqual(self.box.decisions(), [], "a refused switch still rebooted")
        self.assertEqual(self.box.streak(), "3", "a refused switch spent the budget")
        self.assertIn("panic budget: v5slot switch b refused, the count stays at 3: "
                      "v5slot: cannot mkdir /mnt/v5slot-gate", result.stdout)
        # The fourth panic asks again, with the same answer.
        result = self.boot(records={"dmesg-ramoops-0": dump("panic 4\n", EPOCH + 4)})
        self.assertEqual(self.box.streak(), "4")
        self.assertIn("the count stays at 4", result.stdout)

    def test_a_peer_at_its_own_limit_is_not_switched_to(self):
        for n in range(3):
            self.boot(records={"dmesg-ramoops-0": dump("panic %d\n" % n, EPOCH + n)},
                     peer_try=4)
        self.assertEqual(self.box.decisions(), [], "two failing slots and the box switched")
        self.assertEqual(self.box.streak(), "3")

    def test_an_unreadable_peer_never_switches(self):
        for n in range(3):
            self.boot(records={"dmesg-ramoops-0": dump("panic %d\n" % n, EPOCH + n)}, p1=False)
        self.assertEqual(self.box.decisions(), [])

    def test_no_record_is_no_panic(self):
        self.boot()
        self.assertEqual(self.box.streak(), "-")
        (self.box.logs / "panic-streak").write_text("2\n", encoding="utf-8")
        self.boot()
        self.assertEqual(self.box.streak(), "2", "a quiet boot moved the budget")

    def test_the_zone_is_mounted_once_and_not_again_once_listed(self):
        self.boot(records={"dmesg-ramoops-0": dump("a panic\n", EPOCH)})
        self.assertEqual(self.box.recorded("mount"),
                         ["mount -n -t pstore pstore %s" % self.box.zone])
        self.assertEqual(self.box.archived(), {"%d-dmesg-ramoops-0" % EPOCH: "a panic\n"})
        self.box.mounts.write_text("none %s pstore rw 0 0\n" % self.box.zone, encoding="utf-8")
        self.box.events.unlink()
        self.boot()
        self.assertEqual(self.box.recorded("mount"), [],
                         "a zone /proc/mounts already lists was mounted again")

    # --- what the script says ------------------------------------------------

    PANIC = "Kernel panic - not syncing: Fatal exception\n"

    def test_an_archived_record_is_in_the_log_and_a_panic_is_the_ledgers(self):
        """Until 2026-12-05 a panic was a file and a counter: not one line in
        important.log, not one row in the incident ledger. A dump is said as
        crit and is the ledger's to hear about; a console tail is a warn."""
        self.boot(records={"dmesg-ramoops-0": dump(self.PANIC, EPOCH),
                           "console-ramoops-0": dump("the tail\n", 4)})
        said = self.box.said()
        self.assertIn(("crit", "kernel panic record archived: crash/%d-dmesg-ramoops-0" % EPOCH),
                      said)
        self.assertIn(("warn", "kernel console tail archived: crash/%s-console-ramoops-0" % BOOT_A),
                      said)
        rows = self.box.intake()
        self.assertEqual([[f for f in row[:5]] for row in rows],
                         [["SEV1", "system", "kernel.panic", "0",
                           "crash/%d-dmesg-ramoops-0" % EPOCH]])
        self.assertEqual(len(rows[0]), 6, "an intake row is six fields to its reader")

    def test_an_oops_the_box_survived_is_named_an_oops(self):
        """A dump is also taken for an oops that killed one task and not the
        box; the panic budget counts it (conservatively, as before), but the
        record must not call it what it is not. It does not explain how the
        boot ended: no marker, and that is still said."""
        self.boot(records={"dmesg-ramoops-0": dump("Unable to handle kernel paging request\n", EPOCH)})
        self.assertIn(("crit", "kernel oops record archived: crash/%d-dmesg-ramoops-0" % EPOCH),
                      self.box.said())
        self.assertEqual([row[2] for row in self.box.intake()], ["kernel.oops", "boot.unclean"])
        self.boot(records={"dmesg-ramoops-0": dump("Internal error: Oops: 96000021 [#1]\n", EPOCH + 1)},
                 requested=True)
        self.assertEqual([row[2] for row in self.box.intake()], ["kernel.oops"])

    def test_a_record_whose_copy_failed_is_not_said_to_be_archived(self):
        """The record stays in its zone for the next boot; saying it was saved
        would be a lie the ledger keeps for 90 days."""
        self.boot(records={"dmesg-ramoops-0": dump(self.PANIC, EPOCH)}, failing_copy=True)
        self.assertEqual([text for _, text in self.box.said() if "archived" in text], [])
        self.assertNotIn("kernel.panic", [row[2] for row in self.box.intake()])

    def test_the_bootstrap_sink_follows_the_ring_and_feeds_the_ledger(self):
        self.boot()
        self.assertEqual(self.box.recorded("v5logd"), [
            "v5logd --log-dir %s --socket %s/log.sock --state-socket %s/state.sock "
            "--min-free 64M --max-bytes 2M --keep 6 --kmsg %s --intake %s/incidents.intake"
            % (self.box.logs, self.box.run, self.box.run, self.box.kmsg, self.box.run)])

    # --- how the last boot ended ---------------------------------------------

    def test_a_boot_with_no_word_from_the_last_one_says_so(self):
        """A panic, a reset, a power cut or a forced reboot leaves the next
        boot nothing to read. That absence is the record: crit, and a row for
        the ledger - an unattended box must be able to say it went down."""
        self.boot()
        said = self.box.said()
        self.assertIn("no orderly shutdown", " ".join(text for level, text in said if level == "crit"))
        self.assertEqual([row[:3] for row in self.box.intake()], [["SEV1", "system", "boot.unclean"]])

    def test_a_shutdown_init_was_asked_for_is_orderly_and_its_marker_consumed(self):
        self.boot(requested=True)
        self.assertNotIn("no orderly shutdown", " ".join(t for _, t in self.box.said()))
        self.assertFalse(self.box.requested.exists(), "the marker is this boot's to consume")
        self.assertEqual(self.box.intake(), [])
        # And the boot after that one has no marker to find: it says nothing.
        self.boot()
        self.assertFalse(self.box.requested.exists())

    def test_the_update_chains_own_reboot_is_orderly(self):
        """v5update reboots with -f, past init, so it leaves no marker of
        init's; its pending job is the word. On the job's slot only: a trial
        that returned by itself is a failure, and the boot that follows must
        not read as a clean one."""
        job = "mode=ab-apply\nversion=5.0.0-alpha.44.dev.1\ntarget_slot=a\npeer_slot=b\nphase=done\n"
        self.boot(pending=job)
        self.assertNotIn("no orderly shutdown", " ".join(t for _, t in self.box.said()))
        self.assertEqual(self.box.intake(), [])
        self.assertTrue(self.box.pending.exists(), "the pending job is v5update's to clear")
        self.boot(pending=job.replace("target_slot=a", "target_slot=b"))
        self.assertEqual([row[2] for row in self.box.intake()], ["boot.unclean"])

    def test_a_staged_rollback_read_as_the_updates_reboot(self):
        self.boot(pending="mode=rollback\nversion=unknown\nphase=staged\n")
        self.assertEqual(self.box.intake(), [])

    def test_the_reset_keys_reboot_is_orderly_and_its_request_left_for_s08(self):
        self.boot(reset=True)
        self.assertEqual(self.box.intake(), [])
        self.assertTrue(self.box.reset_marker.exists(), "S08v5reset performs the reset")

    def test_the_marker_this_boot_reads_is_the_one_v5shutdown_writes(self):
        """End to end: init runs v5shutdown for ::shutdown, and the marker it
        leaves is the one this script finds on the boot that follows."""
        v5shutdown = SCRIPT.parents[1] / "init.d" / "v5shutdown"

        def the_previous_boot_stops():
            stopped = subprocess.run([SH, str(v5shutdown)], capture_output=True, text=True,
                                     timeout=30, env={
                                         "PATH": "%s:/usr/bin:/bin" % self.box.bin,
                                         "EVENTS": str(self.box.events), "STUB_RC": "0",
                                         "V5_DATA_RUN": str(self.box.data_run),
                                         "V5_REBOOT_REQUESTED": str(self.box.requested),
                                         "V5_UMOUNT": str(self.box.bin / "umount"),
                                         "V5_BOOT_ID": str(self.box.boot_id),
                                     })
            self.assertEqual((stopped.returncode, stopped.stderr), (0, ""), stopped.stderr)
            self.assertTrue(self.box.requested.exists())
            self.assertEqual(self.box.recorded("umount"), ["umount -a -r"])

        self.boot(before=the_previous_boot_stops)
        self.assertEqual(self.box.intake(), [])
        self.assertFalse(self.box.requested.exists())

    def test_a_panic_is_said_whatever_else_is_on_the_disk(self):
        """An orderly marker says how the box meant to end, not how it did."""
        self.boot(records={"dmesg-ramoops-0": dump(self.PANIC, EPOCH)}, requested=True)
        self.assertEqual([row[2] for row in self.box.intake()], ["kernel.panic"])
        self.assertIn("panic", " ".join(t for l, t in self.box.said() if l == "crit").lower())
        self.assertFalse(self.box.requested.exists(), "the marker is consumed either way")


if __name__ == "__main__":
    unittest.main()
