# The drill is the loop around a flash: it holds the lock, moves two images,
# drives lk_flash's trap, waits for the boot and judges acceptance. A host test
# cannot own a device, so what is proved here is the plan: that --dry-run names
# the steps in the order the tool runs them, that it works on a checkout
# with no images, and that a missing image is reported rather than discovered
# halfway through a flash. The decision and verdict logic is pure, so its
# tests are direct: when the drill skips, when a red is a tail rather than a
# re-flash, and what a resumed session may and may not continue toward.
import hashlib
import inspect
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "devkit" / "drill.py"

P25 = "aa" * 32
P26 = "bb" * 32


def dry(*args):
    return subprocess.run([sys.executable, str(TOOL), "--dry-run", *args],
                          cwd=str(ROOT), capture_output=True, text=True, timeout=120)


class DrillPlanTest(unittest.TestCase):
    def test_the_plan_is_the_steps_in_order(self):
        p = dry()
        self.assertEqual(p.returncode, 0, p.stderr)
        order = [line.split()[1] for line in p.stdout.splitlines()
                 if line.strip()[:2] in tuple("%d." % i for i in range(1, 8))]
        self.assertEqual(order, ["preflight", "decision", "stage", "flash",
                                 "boot", "accept", "report"])

    def test_dry_run_touches_nothing_and_says_so(self):
        p = dry()
        self.assertIn("nothing was touched", p.stdout)
        # No device command may appear in a dry run: the plan names tools, it
        # does not run them.
        self.assertNotIn("$ ", p.stdout)

    def test_dry_run_works_without_any_image(self):
        p = dry("--rootfs", "does-not-exist.squashfs", "--boot", "nor-this.img")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("missing", p.stdout)
        self.assertIn("nothing was touched", p.stdout)

    def test_help_names_the_escape_hatches(self):
        p = subprocess.run([sys.executable, str(TOOL), "--help"],
                           cwd=str(ROOT), capture_output=True, text=True, timeout=60)
        for flag in ("--dry-run", "--rootfs", "--boot", "--keep-lock", "--purpose",
                     "--skip-flash", "--force-flash", "--resume", "--settle",
                     "--trap-timeout", "--flash-timeout", "--port"):
            self.assertIn(flag, p.stdout)

    def test_dry_run_with_skip_flash_still_names_every_step(self):
        p = dry("--skip-flash")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("nothing was touched", p.stdout)

    def test_settle_window_default_covers_the_measured_slow_boot(self):
        # The fw-schedule round watched the plane take ~7 min on a green boot;
        # the old 420 s bound redred a healthy tail. The default is part of the
        # contract, so pin it.
        default = inspect.signature(_drill().accept).parameters["settle_s"].default
        self.assertGreaterEqual(default, 600.0)


def _drill():
    sys.path.insert(0, str(ROOT / "tools" / "devkit"))
    import drill  # noqa: E402  (path first, import second)
    return drill


class DrillPreStateTest(unittest.TestCase):
    """The pre-state parser is the part of the read a host test can own."""

    def test_prefixed_lines_become_fields(self):
        sha = "0c135cb1" * 8
        text = ("some console noise\r\n"
                "K=6.18.44-v5\r\n"
                "P25=%s\r\n"
                "P26=%s\r\n"
                'REL={"version":"5.0.0-alpha.30","dirty":false}\r\n'
                "BC=0f000100000e000100000000\r\n"
                "DEVDIR=absent\r\n"
                "DATA_DEV=/dev/mmcblk0p46\r\n"
                "DATA_FREE=149728 4096\r\n" % (sha, P26))
        doc = _drill().parse_pre_state(text)
        self.assertEqual(doc["kernel"], "6.18.44-v5")
        self.assertEqual(doc["p25"], sha)
        self.assertEqual(doc["p26"], P26)
        self.assertEqual(doc["release"]["version"], "5.0.0-alpha.30")
        self.assertFalse(doc["release"]["dirty"])
        self.assertEqual(doc["bootctrl"], "0f000100000e000100000000")
        self.assertEqual(doc["dev_dir"], "absent")
        self.assertEqual(doc["data_dev"], "/dev/mmcblk0p46")
        self.assertEqual(doc["data_free"], "149728 4096")

    def test_a_field_that_is_missing_stays_missing(self):
        doc = _drill().parse_pre_state("K=6.18.44-v5\r\nDATA_FREE=unknown\r\n")
        self.assertNotIn("p25", doc)          # never invented, never shifted
        self.assertNotIn("p26", doc)
        self.assertNotIn("release", doc)
        self.assertEqual(doc["data_free"], "unknown")

    def test_a_broken_release_body_is_kept_verbatim(self):
        doc = _drill().parse_pre_state('REL={"version":\r\n')
        self.assertNotIn("release", doc)
        self.assertEqual(doc["release_raw"], '{"version":')


class DrillPlanDecisionTest(unittest.TestCase):
    """The decision is the rule "when a flash is needed" made mechanical."""

    def test_a_slot_already_holding_both_images_is_not_flashed(self):
        action, why = _drill().plan_decision({"p25": P25, "p26": P26},
                                             {"p25": P25, "p26": P26})
        self.assertEqual(action, "skip")
        self.assertIn(P25[:8], why)
        self.assertIn(P26[:8], why)

    def test_one_changed_partition_still_flashes(self):
        # The common iteration: a new rootfs on an unchanged boot image. The
        # whole flash step runs; the plan's own skip-if-match spares the p25 dd.
        action, why = _drill().plan_decision({"p25": P25, "p26": "cc" * 32},
                                             {"p25": P25, "p26": P26})
        self.assertEqual(action, "flash")
        self.assertIn("p26", why)
        self.assertNotIn("p25", why)

    def test_an_unreadable_hash_is_never_a_match(self):
        # A hash that preflight could not read must default to the write: the
        # safe direction for a decision this consequential.
        action, _ = _drill().plan_decision({"p25": "?"}, {"p25": P25, "p26": P26})
        self.assertEqual(action, "flash")

    def test_force_flash_overrides_a_perfect_match(self):
        # Suspected bit rot or a damaged partition is the operator's call; the
        # tool asks for a write and the gates still verify it.
        action, why = _drill().plan_decision({"p25": P25, "p26": P26},
                                             {"p25": P25, "p26": P26},
                                             force_flash=True)
        self.assertEqual(action, "flash")
        self.assertIn("--force-flash", why)


class DrillJudgeAcceptTest(unittest.TestCase):
    """A plane miss is a tail to re-judge; an identity miss is a real failure."""

    @staticmethod
    def _checks(health="ok", p25=P25, version="5.0.0-alpha.31.dev.3"):
        return [
            ("health.overall", "ok", health),
            ("release.version", "5.0.0-alpha.31.dev.3", version),
            ("release.dirty", "False", "False"),
            ("p25.sha256", P25, p25),
            ("p26.prefix_sha256", P26, P26),
        ]

    def test_everything_ok(self):
        self.assertEqual(_drill().judge_accept(self._checks()), "ok")

    def test_a_plane_only_miss_is_pending_not_failed(self):
        # Measured 2026-11-18: 10 s after one boot, 266 s after the next, same
        # images. A still-converging plane must not red a proven flash.
        self.assertEqual(_drill().judge_accept(self._checks(health="unknown")),
                         "plane-pending")

    def test_an_identity_miss_is_a_real_failure(self):
        self.assertEqual(_drill().judge_accept(self._checks(p25="00" * 32)),
                         "failed")

    def test_identity_and_plane_together_stay_a_real_failure(self):
        checks = self._checks(health="down", version="5.0.0-alpha.30")
        self.assertEqual(_drill().judge_accept(checks), "failed")


class DrillResumeTest(unittest.TestCase):
    """state.json records; the device decides. The guard is the point."""

    @staticmethod
    def _session(root, name, result, images=None):
        d = Path(root) / name
        d.mkdir(parents=True, exist_ok=True)
        (d / "state.json").write_text(json.dumps({"result": result,
                                                  "images": images or {}}),
                                      encoding="utf-8")
        return d

    def test_newest_resumable_skips_green_and_broken_sessions(self):
        with tempfile.TemporaryDirectory() as td:
            self._session(td, "2026-11-18-2100-drill", "ok")
            (Path(td) / "2026-11-18-2110-drill").mkdir()  # no state.json at all
            broken = Path(td) / "2026-11-18-2115-drill"
            broken.mkdir()
            (broken / "state.json").write_text("{not json", encoding="utf-8")
            self._session(td, "2026-11-18-2120-drill", "plane-pending")
            self.assertEqual(_drill().newest_resumable(Path(td)).name,
                             "2026-11-18-2120-drill")

    def test_newest_resumable_returns_none_when_everything_is_green(self):
        with tempfile.TemporaryDirectory() as td:
            self._session(td, "2026-11-18-2100-drill", "ok")
            self.assertIsNone(_drill().newest_resumable(Path(td)))

    def test_resume_refuses_images_the_session_was_not_flashing(self):
        # --resume may only continue toward the pair it recorded; anything else
        # is a new drill wearing an old session's name. The refusal happens
        # before the lock is taken, so a host test may drive it end to end.
        with tempfile.TemporaryDirectory() as td:
            rootfs = Path(td) / "rootfs-5.0.0-alpha.31.dev.3.squashfs"
            rootfs.write_bytes(os.urandom(4096))
            boot = Path(td) / "boot-g16.img"
            boot.write_bytes(os.urandom(4096))
            session = self._session(
                td, "2026-11-18-2300-drill", "failed",
                images={
                    "rootfs": {"path": "out/release/rootfs-other.squashfs",
                               "sha256": "0" * 64, "size": 12345},
                    "boot": {"path": str(boot),
                             "sha256": hashlib.sha256(boot.read_bytes()).hexdigest(),
                             "size": boot.stat().st_size},
                })
            out = subprocess.run(
                [sys.executable, str(TOOL), "--rootfs", str(rootfs),
                 "--boot", str(boot), "--resume", str(session)],
                cwd=str(ROOT), capture_output=True, text=True, timeout=120)
            self.assertEqual(out.returncode, 2)
            self.assertIn("refusing to resume", out.stderr)


class DrillImageVersionTest(unittest.TestCase):
    """Acceptance compares the box with the image that was flashed, not with VERSION."""

    def test_a_release_name_is_the_version(self):
        self.assertEqual(_drill().image_version("out/release/rootfs-5.0.0-alpha.30.squashfs"),
                         "5.0.0-alpha.30")

    def test_an_intermediate_name_is_the_version(self):
        # The rule from AGENTS.md 5: an intermediate is alpha.<next>.dev.<N>.
        self.assertEqual(_drill().image_version("rootfs-5.0.0-alpha.31.dev.1.squashfs"),
                         "5.0.0-alpha.31.dev.1")

    def test_a_long_run_keeps_the_lock_fresh(self):
        # A drill outlives the lock's 900 s staleness window (measured 981 s
        # end to end), so the run touches the lock while it holds it - a
        # stale-looking holder is how a second session takes the box over
        # mid-flash (2026-11-21 audit).
        src = inspect.getsource(_drill())
        self.assertIn('device_lock.Heartbeat("drill")', src)

    def test_an_unnamed_file_falls_back_to_version(self):
        # A hand-copied image keeps the old behaviour rather than inventing one.
        want = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
        self.assertEqual(_drill().image_version("/tmp/hand-rolled.img"), want)


if __name__ == "__main__":
    unittest.main()


class FlashStepTests(unittest.TestCase):
    """The flash step's own wiring: the argv lk_flash gets, and the reboot.

    `flash()` called `subprocess.Popen` while the module never imported
    `subprocess`, so a real flash died at 0.0 s with
    `name 'subprocess' is not defined` and nothing was written (measured
    2026-11-25). The plan tests above run `--dry-run`, which never reaches it.
    """

    def setUp(self) -> None:
        if str(ROOT / "tools" / "devkit") not in sys.path:
            sys.path.insert(0, str(ROOT / "tools" / "devkit"))
        import drill
        self.drill = drill

    def test_a_real_flash_names_both_partitions_the_bootctrl_and_the_port(self) -> None:
        drill = self.drill
        self.assertTrue(hasattr(drill, "subprocess"),
                        "the module must import the stdlib it calls")
        seen = {}

        class FakeProc:
            def __init__(self, argv, cwd=None, stdout=None, stderr=None, **_kw):
                seen["argv"] = argv
                stdout.write("arm the Ctrl-C trap\nALL OK\n")
                stdout.flush()
                self.polls = 0

            def poll(self):
                self.polls += 1
                return None if self.polls < 3 else 0

            def wait(self, timeout=None):
                return 0

            def kill(self):
                pass

        reboots = []
        real_popen, real_ssh = drill.subprocess.Popen, drill.ssh
        drill.subprocess.Popen = FakeProc
        drill.ssh = lambda cmd, *a, **k: reboots.append(cmd)
        try:
            with tempfile.TemporaryDirectory() as tmp:
                log = open(os.path.join(tmp, "drill.log"), "w", encoding="utf-8")
                try:
                    drill.flash("/data/v5/update/boot.img", "/data/v5/update/root.img",
                                P25, P26, 1024, log, trap_timeout=5, flash_timeout=5)
                finally:
                    log.close()
        finally:
            drill.subprocess.Popen, drill.ssh = real_popen, real_ssh

        argv = " ".join(str(a) for a in seen["argv"])
        self.assertIn("lk_flash.py", argv)
        self.assertIn("--part p26=/data/v5/update/root.img", argv)
        self.assertIn("--part p25=/data/v5/update/boot.img", argv)
        self.assertIn("--sum p25=sha256:" + P25, argv)
        self.assertIn("--bootctrl a COM6", argv)
        self.assertEqual(reboots, ["sync; reboot"], "one soft reboot, once the trap is armed")
