"""S98v5boot's two A/B branches, run from the script's own statements.

The rest of S98v5boot is judged by test_image_bootdone, read rather than run:
its paths are the box's. The two branches ADR-0050 added to it decide more
than the TRY byte they touch, and neither had a test (audit 2026-12-02,
finding 4):

- the trial branch: on a slot that is still in an uncommitted trial the TRY
  clear waits for `v5slot commit`, so Preloader keeps counting a bad trial
  towards the peer;
- the burial: a pending A/B job whose slot is not this one is over - its
  trial returned by itself - and the file is removed here, once, for every
  way back (v5trial, the watchdog, the panic budget, the WPS key, Preloader).

Each is a top-level `if` block. This module slices the block out of the
script by anchor and runs it under `sh` in a venue, with the variables and
the `log` the script gives it. Nothing is retyped: a reworded block runs the
same, and a removed one fails here.
"""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _sh_structure import block, statements  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc/rc.d/S98v5boot"
SH = shutil.which("sh")
REACHED = "reached-the-try-clear"

JOB = "mode=ab-apply\nversion=5.0.0-alpha.42.dev.6\ntarget_slot=%s\npeer_slot=%s\nphase=done\n"
TRIAL = "slot=%s\npeer=%s\ndeadline_s=600\n"


def top_level_block(script: str, *tokens: str) -> str:
    """The text of the top-level `if` whose header names every token."""
    for step in statements(script):
        if step.head == "if" and not step.parents and all(t in step.words for t in tokens):
            return block(script, step)
    raise AssertionError("no top-level if with %s" % (tokens,))


@unittest.skipIf(SH is None, "no POSIX sh available")
class BootDoneTrialTests(unittest.TestCase):
    def setUp(self):
        self.script = SCRIPT.read_text(encoding="utf-8")
        self.base = Path(tempfile.mkdtemp(prefix="v5-bootdone-"))
        self.addCleanup(shutil.rmtree, self.base, True)
        self.trial = self.base / "trial"
        self.pending = self.base / "pending"
        self.log = self.base / "log"

    def run_block(self, which: str, slot: str) -> subprocess.CompletedProcess:
        """One branch with SLOT=slot; what follows it in the script is a marker."""
        if which == "trial":
            text = top_level_block(self.script, '"$TRIAL_FILE"', "-f")
        else:
            text = top_level_block(self.script, '"$PENDING_FILE"', "-f")
        prelude = (
            "SLOT=%s\nTRIAL_FILE=%s\nPENDING_FILE=%s\n"
            "log() { printf '%%s\\n' \"$*\" >> %s; }\n"
            "sync() { :; }\n" % (slot, self.trial, self.pending, self.log))
        done = subprocess.run([SH, "-c", prelude + text + "\necho %s\n" % REACHED],
                              capture_output=True, text=True,
                              env={"PATH": "/usr/bin:/bin"}, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done

    def logged(self) -> str:
        return self.log.read_text(encoding="utf-8") if self.log.exists() else ""

    # --- the burial ----------------------------------------------------------

    def test_a_job_of_another_slot_is_buried_with_its_trial(self):
        self.pending.write_text(JOB % ("b", "a"), encoding="utf-8")
        self.trial.write_text(TRIAL % ("b", "a"), encoding="utf-8")
        self.run_block("pending", "a")
        self.assertFalse(self.pending.exists())
        self.assertFalse(self.trial.exists())
        self.assertIn("burying it", self.logged())

    def test_the_jobs_own_slot_keeps_its_job(self):
        """On the slot the job targeted, the trial is alive: commit decides."""
        self.pending.write_text(JOB % ("b", "a"), encoding="utf-8")
        self.trial.write_text(TRIAL % ("b", "a"), encoding="utf-8")
        self.run_block("pending", "b")
        self.assertTrue(self.pending.exists())
        self.assertTrue(self.trial.exists())
        self.assertEqual(self.logged(), "")

    def test_a_legacy_two_phase_job_is_left_alone(self):
        self.pending.write_text("mode=apply\nversion=5.0.0-alpha.31\nphase=staged\n",
                                encoding="utf-8")
        self.run_block("pending", "a")
        self.assertTrue(self.pending.exists())
        self.assertEqual(self.logged(), "")

    def test_a_trial_of_this_slot_does_not_go_with_a_dead_job(self):
        """A job that targeted the other slot, and a trial that names this
        one: the job is dead, the trial is not its file to take."""
        self.pending.write_text(JOB % ("b", "a"), encoding="utf-8")
        self.trial.write_text(TRIAL % ("a", "b"), encoding="utf-8")
        self.run_block("pending", "a")
        self.assertFalse(self.pending.exists())
        self.assertTrue(self.trial.exists())

    def test_no_job_leaves_no_trace(self):
        self.run_block("pending", "a")
        self.assertFalse(self.pending.exists())
        self.assertEqual(self.logged(), "")

    # --- the trial branch ----------------------------------------------------

    def test_a_slot_in_its_own_trial_does_not_reach_the_try_clear(self):
        self.trial.write_text(TRIAL % ("a", "b"), encoding="utf-8")
        done = self.run_block("trial", "a")
        self.assertNotIn(REACHED, done.stdout)
        self.assertIn("in trial", self.logged())

    def test_a_slot_outside_the_trial_goes_on_to_the_try_clear(self):
        self.trial.write_text(TRIAL % ("b", "a"), encoding="utf-8")
        done = self.run_block("trial", "a")
        self.assertIn(REACHED, done.stdout)

    def test_no_trial_goes_on_to_the_try_clear(self):
        done = self.run_block("trial", "a")
        self.assertIn(REACHED, done.stdout)

    def test_a_trial_file_that_names_no_slot_goes_on(self):
        self.trial.write_text("", encoding="utf-8")
        done = self.run_block("trial", "a")
        self.assertIn(REACHED, done.stdout)


if __name__ == "__main__":
    unittest.main()
