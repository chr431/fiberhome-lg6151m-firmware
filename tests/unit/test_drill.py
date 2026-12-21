import pytest

pytestmark = [pytest.mark.docs, pytest.mark.needs('sh')]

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
import io
import json
import os
import shutil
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


class RecoverMarkerTest(unittest.TestCase):
    """recover() must read the console's answer, not its own echo (2026-12-12).

    The console echoes the typed command line. The probe's marker carries `$$`,
    which the echo prints literally and the shell expands to its pid, so only a
    line that actually ran can match it.
    """

    def test_the_echo_of_the_probe_is_not_the_answer(self):
        probe = _drill().RECOVER_PROBE
        stream = ("$ tools/devkit/serial_cmd.py -c " + probe + "\n"
                  "$ " + probe + "\n"
                  + probe + "\n"
                  "V5R_4711\n"
                  "~ # echo M14375000135=$?\n"
                  "M14375000135=0\n"
                  "~ #\n")
        # A substring test on the booted marker would be fooled by this stream.
        self.assertIn("V5B_", stream)
        self.assertEqual(_drill().recover_state(stream), "raw-shell")

    def test_todays_false_already_booted_stream(self):
        # 26-stage1-drill-internal.log lines 41-44, verbatim: the probe printed
        # RAWSHELL, the echoed command line carried BOOTED, and the old
        # `"BOOTED" in p.stdout` read the box as already booted - so the drill
        # skipped the `exec /sbin/init` and left it at the raw shell.
        stream = ("$ C:\\...\\serial_cmd.py -c test -d /run/v5 && echo BOOTED || echo RAWSHELL\n"
                  "$ test -d /run/v5 && echo BOOTED || echo RAWSHELL\n"
                  "test -d /run/v5 && echo BOOTED || echo RAWSHELL\n"
                  "RAWSHELL\n"
                  "~ # echo M14375000135=$?\n"
                  "M14375000135=0\n"
                  "~ #\n")
        self.assertTrue("BOOTED" in stream, "the old substring rule is fooled by this stream")
        self.assertNotEqual(_drill().recover_state(stream), "already-booted")
        self.assertEqual(_drill().recover_state(stream), "console-deaf",
                         "no marker of this probe's shape: say so, do not exec init")

    def test_a_booted_answer_is_already_booted(self):
        stream = "V5B_4711\n~ # echo M1=$?\nM1=0\n~ #\n"
        self.assertEqual(_drill().recover_state(stream), "already-booted")

    def test_an_echo_with_no_answer_is_not_a_verdict(self):
        probe = _drill().RECOVER_PROBE
        self.assertEqual(_drill().recover_state("$ " + probe + "\n" + probe + "\n"),
                         "console-deaf")

    def test_recover_does_not_call_todays_stream_already_booted(self):
        # The same stream, through recover() itself with a stand-in serial
        # driver: the old code answered "already-booted" here and skipped the
        # exec /sbin/init, which is the 2026-12-12 failure reproduced.
        drill = _drill()
        stream = ("$ C:\\...\\serial_cmd.py -c test -d /run/v5 && echo BOOTED || echo RAWSHELL\n"
                  "test -d /run/v5 && echo BOOTED || echo RAWSHELL\n"
                  "RAWSHELL\n"
                  "~ # echo M14375000135=$?\n"
                  "M14375000135=0\n"
                  "~ #\n")

        class Result:
            returncode = 0

            def __init__(self, stdout):
                self.stdout = stdout

        def fake_sh(argv, log, timeout):
            return Result(stream if "serial_cmd.py" in " ".join(str(a) for a in argv)
                          else "SSH_OK\n")

        real = drill.sh
        drill.sh = fake_sh
        self.addCleanup(lambda: setattr(drill, "sh", real))
        self.assertNotEqual(drill.recover(io.StringIO()), "already-booted")


class RecoverContinuationTest(unittest.TestCase):
    """A `>` continuation swallows the probe; one Ctrl-C first breaks it.

    Measured 2026-12-12: a decode line the console cut short left the shell
    waiting for the rest of the command, and the probe plus its marker were
    typed into the continuation, so recover() read the box as console-deaf and
    did nothing. The drill now sends one Ctrl-C before the probe.
    """

    def test_the_continuation_is_broken_before_the_probe(self):
        drill = _drill()
        calls = []
        broken = {"value": False}

        class Result:
            returncode = 0

            def __init__(self, stdout=""):
                self.stdout = stdout

        def fake_sh(argv, log, timeout):
            args = [str(a) for a in argv]
            calls.append(args)
            if "serial_cmd.py" not in " ".join(args):
                return Result()
            if "--ctrl-c" in args:
                broken["value"] = True
                return Result("^C\n~ #\n")
            if not broken["value"]:
                # Still at the continuation: the typed line joins it and the
                # shell answers nothing.
                return Result("> \n> \n")
            return Result(drill.RECOVER_PROBE + "\nV5R_4711\n")

        real_sh, real_ssh = drill.sh, drill.ssh
        drill.sh = fake_sh
        drill.ssh = lambda cmd, *a, **k: Result("SSH_OK\n")
        self.addCleanup(lambda: (setattr(drill, "sh", real_sh),
                                 setattr(drill, "ssh", real_ssh)))
        state = drill.recover(io.StringIO())
        self.assertEqual(calls[0][-1], "--ctrl-c",
                         "the Ctrl-C must go first, before the probe")
        self.assertEqual(state, "raw-shell-recovered")


class BootctrlReaderTest(unittest.TestCase):
    """The bootctrl read: hexdump first, od as the fallback (V6 has no od)."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        self.source = self.dir / "p1"
        data = bytearray(2060 + 10)
        data[2060:] = bytes.fromhex("0f000100000e00010000")
        self.source.write_bytes(bytes(data))

    def _run(self, names):
        where = self.dir / ("bin-" + "-".join(names))
        where.mkdir(exist_ok=True)
        for name in names:
            os.symlink(shutil.which(name), where / name)
        return subprocess.run(["/bin/sh", "-c", _drill().bootctrl_read(str(self.source))],
                              env={"PATH": str(where)}, capture_output=True, text=True,
                              timeout=30)

    def test_hexdump_is_tried_first(self):
        p = self._run(["dd", "tr", "hexdump"])
        self.assertIn("BC=0f000100000e00010000", p.stdout)

    def test_od_is_the_fallback_when_hexdump_is_absent(self):
        p = self._run(["dd", "tr", "od"])
        self.assertIn("BC=0f000100000e00010000", p.stdout)

    def test_no_reader_says_so_instead_of_inventing_bytes(self):
        p = self._run(["dd", "tr"])
        self.assertIn("BC=\n", p.stdout)

    def test_the_pre_state_read_uses_the_same_reader(self):
        # pre_state is where the field comes from; the old command asked only
        # od, which V6 does not have.
        drill = _drill()
        seen = {}

        class Result:
            returncode = 0
            stdout = "BC=0f000100000e00010000\n"

        real_ssh, real_health = drill.ssh, drill.health_snapshot
        drill.ssh = lambda cmd, log, timeout=60: (seen.setdefault("cmd", cmd), Result())[1]
        drill.health_snapshot = lambda log: ("?", {})
        self.addCleanup(lambda: (setattr(drill, "ssh", real_ssh),
                                 setattr(drill, "health_snapshot", real_health)))
        out = drill.pre_state(io.StringIO())
        self.assertEqual(out["bootctrl"], "0f000100000e00010000")
        self.assertIn("hexdump -v -e", seen["cmd"])
        self.assertIn("od -An -tx1", seen["cmd"])


class StagingDirsTest(unittest.TestCase):
    """The drill makes /data/v5/update and /data/v5/tmp itself (V6 has neither)."""

    class _Result:
        def __init__(self, returncode):
            self.returncode = returncode
            self.stdout = ""

    def setUp(self):
        self.drill = _drill()
        self.real_ssh = self.drill.ssh
        self.addCleanup(lambda: setattr(self.drill, "ssh", self.real_ssh))

    def test_both_directories_are_made_before_the_first_byte(self):
        seen = []
        self.drill.ssh = lambda cmd, log, timeout=30: (seen.append(cmd)
                                                       or self._Result(0))
        self.drill.prepare_staging(io.StringIO())
        self.assertIn("mkdir -p /data/v5/update /data/v5/tmp", seen[0])
        self.assertIn("test -d /data/v5/update", seen[0])
        self.assertIn("test -d /data/v5/tmp", seen[0])

    def test_a_refusal_names_the_command_to_run(self):
        self.drill.ssh = lambda cmd, log, timeout=30: self._Result(1)
        with self.assertRaises(RuntimeError) as caught:
            self.drill.prepare_staging(io.StringIO())
        self.assertIn("mkdir -p /data/v5/update /data/v5/tmp", str(caught.exception))


class StageUserTest(unittest.TestCase):
    """Staging names the SSH user; the V6 box authorises root only."""

    def test_the_push_is_told_the_user(self):
        drill = _drill()
        seen = {}

        class Result:
            returncode = 0
            stdout = ""

        def fake_sh(argv, log, timeout):
            seen["argv"] = argv
            return Result()

        real = drill.sh
        drill.sh = fake_sh
        self.addCleanup(lambda: setattr(drill, "sh", real))
        with tempfile.NamedTemporaryFile(suffix=".img") as fh:
            drill.stage(Path(fh.name), io.StringIO())
        argv = " ".join(seen["argv"])
        self.assertIn("--user root", argv)


class SkipRowsTest(unittest.TestCase):
    """--skip-rows is the venue's exemption: passed through, never silent."""

    def setUp(self):
        self.drill = _drill()
        self.real = self.drill.boot_audit.audit
        self.addCleanup(lambda: setattr(self.drill.boot_audit, "audit", self.real))

    def test_the_exemption_reaches_the_audit(self):
        seen = {}

        def fake_audit(rootfs, boot, log, **kw):
            seen.update(kw)
            return {"checks": [], "rows": [], "skipped": ["uplink.login"],
                    "verdict": "ok"}

        self.drill.boot_audit.audit = fake_audit
        checks, rows = self.drill.accept(b"", b"", io.StringIO(),
                                         skip_rows=["uplink.login"])
        self.assertEqual(seen["skip_rows"], ["uplink.login"])
        self.assertEqual(seen["bar"], "health")
        self.assertEqual((checks, rows), ([], []))

    def test_help_names_the_exemption(self):
        p = subprocess.run([sys.executable, str(TOOL), "--help"], cwd=str(ROOT),
                           capture_output=True, text=True, timeout=60)
        self.assertIn("--skip-rows", p.stdout)


class BootHostKeyTest(unittest.TestCase):
    """A flash replaces the dropbear identity; the pin must go before the first SSH.

    Measured 2026-12-12: the flash said `ALL OK`, the box came back on
    5.0.0-beta.1, and the boot step spent its window on `Host key for
    192.168.9.1 has changed` while the box was already up - the V6 pin was
    still in _local/known_hosts. The drill now drops the entry itself,
    immediately before the first probe, so that probe records the new key.
    """

    @unittest.skipUnless(shutil.which("ssh-keygen"), "ssh-keygen not installed")
    def test_the_stale_pin_is_dropped_before_the_first_post_reboot_ssh(self):
        drill = _drill()
        with tempfile.TemporaryDirectory() as tmp:
            known_hosts = Path(tmp) / "known_hosts"
            known_hosts.write_text(
                "192.168.9.1 ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIV6oldkey\n"
                "192.168.9.2 ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIOtherkey\n",
                encoding="utf-8")
            self.assertIn("192.168.9.1", known_hosts.read_text(encoding="utf-8"))
            seen = []

            class Result:
                returncode = 0
                stdout = "SSH_OK\n"

            def fake_ssh(cmd, log, timeout=20):
                seen.append((cmd, known_hosts.read_text(encoding="utf-8")))
                return Result()

            real_ssh = drill.ssh
            drill.ssh = fake_ssh
            self.addCleanup(lambda: setattr(drill, "ssh", real_ssh))
            log = io.StringIO()
            how = drill.boot_step(log, repin=True, known_hosts=known_hosts)

        self.assertEqual(len(seen), 1, "the fake answered the first probe")
        cmd, pin = seen[0]
        self.assertEqual(cmd, "echo SSH_OK")
        self.assertNotIn("192.168.9.1", pin,
                         "the first SSH after the reboot still saw the stale pin")
        self.assertIn("192.168.9.2", pin,
                      "clearing one host must not forget another")
        self.assertIn("dropped the stale pin", log.getvalue())
        self.assertIn("SSH after", how)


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
