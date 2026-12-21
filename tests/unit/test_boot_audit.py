import pytest

pytestmark = pytest.mark.docs

# boot_audit is the one implementation of "did this boot pass": the four
# identity checks, the plane's rows, and the bar the caller asked for. A host
# test cannot own a device, so what is proved here is the judgement - which bar
# fails on what, that an exempted row is named and not failed, and that a row
# the plane holds at 'down' ends an audit at once instead of at the deadline.
#
# The deadline cases keep the *real* sleep and use a tiny poll interval and a
# sub-second window. Stubbing time.sleep out is what turned an unbounded poll
# loop into a memory event on 2026-11-20: the loop had no ceiling of its own,
# so a stubbed sleep made it run its whole window as fast as the interpreter
# could print. boot_audit now carries SPIN_CAP for that, and these tests do not
# depend on it.
import sys
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import boot_audit  # noqa: E402


def doc(rows, overall="unknown"):
    return {"overall": overall, "counts": {"ok": 1, "unknown": 1},
            "checks": {rid: {"value": v, "detail": "d"} for rid, v in rows.items()}}


IDENT = [("release.version", "5.0.0-alpha.35.dev.1", "5.0.0-alpha.35.dev.1"),
         ("release.dirty", "False", "False"),
         ("p25.sha256", "aa", "aa"),
         ("p26.prefix_sha256", "bb", "bb")]


class VerdictTest(unittest.TestCase):
    def test_all_five_checks_agreeing_is_ok(self):
        self.assertEqual(boot_audit.judge(IDENT), "ok")

    def test_a_plane_miss_on_its_own_is_a_tail_not_a_failure(self):
        checks = IDENT + [("health.rows", "none", "v5netd")]
        self.assertEqual(boot_audit.judge(checks), "plane-pending")

    def test_the_drill_can_ask_for_the_loose_reading(self):
        checks = IDENT + [("health.held_down", "none", "v5netd")]
        self.assertEqual(boot_audit.judge(checks), "failed")
        self.assertEqual(boot_audit.judge(checks, severe=()), "plane-pending")

    def test_a_plane_that_never_published_is_a_failure(self):
        # 2026-11-25, dev.8: v5health crash-looped, health.json never appeared,
        # every row list was empty and the down bar said "ok, counts {}".
        checks = IDENT + [("health.plane", "present", "absent")]
        self.assertEqual(boot_audit.judge(checks), "failed")

    def test_an_identity_miss_is_a_failure(self):
        checks = list(IDENT)
        checks[2] = ("p25.sha256", "aa", "cc")
        self.assertEqual(boot_audit.judge(checks), "failed")

    def test_a_slot_b_identity_miss_is_a_failure(self):
        checks = [("release.version", "5.0.0-alpha.42.dev.5", "5.0.0-alpha.42.dev.5"),
                  ("release.dirty", "False", "False"),
                  ("p38.sha256", "aa", "cc"),
                  ("p39.prefix_sha256", "bb", "bb")]
        self.assertEqual(boot_audit.judge(checks), "failed")


class SlotPartitionTest(unittest.TestCase):
    def test_slot_b_uses_p38_and_p39(self):
        self.assertEqual(boot_audit.slot_partitions("console=ttyS0 bootslot=b root=/dev/mmcblk0p39"),
                         ("p38", "p39"))
        self.assertEqual(boot_audit.slot_partitions("console=ttyS0 bootslot=a root=/dev/mmcblk0p26"),
                         ("p25", "p26"))
        self.assertEqual(boot_audit.slot_partitions(""), ("p25", "p26"))

    def test_identity_checks_query_active_slot_b_partitions(self):
        import io
        import tempfile
        import types
        with tempfile.TemporaryDirectory() as td:
            boot = Path(td) / "boot.img"
            rootfs = Path(td) / "rootfs-5.0.0-alpha.42.dev.5.squashfs"
            boot.write_bytes(b"boot")
            rootfs.write_bytes(b"rootfs")
            bsha = boot_audit.sha256_file(boot)
            rsha = boot_audit.sha256_file(rootfs)
            calls = []

            def fake_ssh(cmd, log, timeout=30.0, host=None):
                calls.append((cmd, host))
                if "V5_CMDLINE=" in cmd:
                    return types.SimpleNamespace(
                        returncode=0,
                        stdout='{"version":"5.0.0-alpha.42.dev.5","dirty":false}\n'
                               'V5_CMDLINE=bootslot=b root=/dev/mmcblk0p39\n')
                return types.SimpleNamespace(returncode=0, stdout="%s\n%s\n" % (bsha, rsha))

            with mock.patch.object(boot_audit, "ssh", side_effect=fake_ssh):
                checks = boot_audit.identity_checks(rootfs, boot, io.StringIO(), host="169.254.9.1")
            self.assertEqual(calls[0][1], "169.254.9.1")
            self.assertIn("/dev/mmcblk0p38", calls[1][0])
            self.assertIn("/dev/mmcblk0p39", calls[1][0])
            self.assertEqual(checks, [
                ("release.version", "5.0.0-alpha.42.dev.5", "5.0.0-alpha.42.dev.5"),
                ("release.dirty", "False", "False"),
                ("p38.sha256", bsha, bsha),
                ("p39.prefix_sha256", rsha, rsha),
            ])


class RowsTest(unittest.TestCase):
    def test_only_rows_that_are_not_ok_are_named(self):
        rows = boot_audit.row_problems(doc({"a": "ok", "b": "unknown", "c": "down"}))
        self.assertEqual([r.split("=")[0] for r in rows], ["b", "c"])
        self.assertIn("(d)", rows[0])

    def test_an_exempted_row_is_dropped_from_every_list(self):
        d = doc({"uplink.login": "down", "v5netd": "ok"})
        self.assertEqual(boot_audit.row_problems(d, {"uplink.login"}), [])
        self.assertEqual(boot_audit.down_rows(d, {"uplink.login"}), [])


class BarTest(unittest.TestCase):
    def run_audit(self, bar, snapshots, **kw):
        seq = list(snapshots)

        def fake_health(log, tries=4):
            return seq.pop(0) if len(seq) > 1 else seq[0]

        kw.setdefault("poll_s", 0.02)
        # How many health snapshots the audit took is what "does not wait"
        # means, and it is a count; the seconds it took are the host's.
        self.polls = 0
        with mock.patch.object(boot_audit, "identity_checks", return_value=list(IDENT)), \
             mock.patch.object(boot_audit, "health_snapshot", side_effect=fake_health) as probe:
            try:
                return boot_audit.audit("/tmp/rootfs-x.squashfs", "/tmp/boot.img", sys.stdout,
                                        bar=bar, **kw)
            finally:
                self.polls = probe.call_count

    def test_the_identity_bar_does_not_wait_for_rows(self):
        r = self.run_audit("identity", [("unknown", doc({"a": "unknown"}))])
        self.assertEqual(r["verdict"], "ok")
        self.assertEqual([c[0] for c in r["checks"]], [c[0] for c in IDENT])
        # One snapshot, to say whether the plane is there; never a poll for rows.
        self.assertLessEqual(self.polls, 1, "the identity bar polled the plane for rows")

    def test_the_down_bar_passes_while_rows_are_only_unknown(self):
        r = self.run_audit("down", [("unknown", doc({"a": "unknown", "b": "ok"}))],
                           settle_s=0)
        self.assertEqual(r["verdict"], "ok")
        self.assertIn("health.down_rows", [c[0] for c in r["checks"]])

    def test_the_down_bar_fails_on_a_row_that_is_down(self):
        r = self.run_audit("down", [("down", doc({"a": "down"}))], settle_s=0, hold_s=0)
        self.assertEqual(r["verdict"], "failed")

    def test_the_health_bar_judges_the_rows_not_the_overall_word(self):
        # a plane whose own summary lags behind the rows it already judged: the
        # rows are all ok, so the boot passes and no exemption is needed.
        r = self.run_audit("health", [("unknown", doc({"a": "ok", "b": "ok"}))],
                           deadline_s=1)
        self.assertEqual(r["verdict"], "ok")

    def test_the_health_bar_gives_up_at_once_on_a_held_down_row(self):
        # A long deadline, so that an audit that waited for it would be seen
        # to wait - and bounded at five seconds, so a regression is a red
        # test and not a hung one.
        r = self.run_audit("health", [("down", doc({"a": "down"}))],
                           deadline_s=5, hold_s=0)
        self.assertEqual(r["verdict"], "failed")
        self.assertLessEqual(self.polls, 1, "it kept reading after a held-down row")

    def test_the_health_bar_still_waits_out_a_slow_but_healthy_plane(self):
        seq = [("unknown", doc({"a": "unknown"})), ("ok", doc({"a": "ok"}, "ok"))]
        r = self.run_audit("health", seq, deadline_s=2)
        self.assertEqual(r["verdict"], "ok")

    def test_an_exemption_makes_a_pass_explicit(self):
        r = self.run_audit("health", [("down", doc({"uplink.login": "down"}))],
                           deadline_s=2, skip_rows={"uplink.login"})
        self.assertEqual(r["verdict"], "ok")
        self.assertEqual(r["skipped"], ["uplink.login"])
        self.assertEqual(r["rows"], [])

    def test_a_row_that_never_converges_is_a_tail_not_a_failure(self):
        r = self.run_audit("health", [("unknown", doc({"a": "unknown"}))], deadline_s=0.3)
        self.assertEqual(r["verdict"], "plane-pending")
        self.assertGreaterEqual(self.polls, 2, "it did not poll until its deadline")


class ImageVersionTest(unittest.TestCase):
    def test_the_name_is_the_truth(self):
        self.assertEqual(boot_audit.image_version("/x/rootfs-5.0.0-alpha.35.dev.2.squashfs"),
                         "5.0.0-alpha.35.dev.2")

    def test_a_hand_named_file_falls_back_to_version(self):
        self.assertEqual(boot_audit.image_version("/x/candidate.squashfs"),
                         (ROOT / "VERSION").read_text(encoding="utf-8").strip())


if __name__ == "__main__":
    unittest.main()
