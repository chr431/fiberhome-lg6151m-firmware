"""The committed traces, replayed against a freshly built daemon.

`test_fsd_replay.py` judges the replayer with fixtures it builds itself. This
file judges the *daemon*: it compiles `lg6151m-mdfs` from the tree, replays each
captured vendor boot against it, and fails if an answer that used to match
stops matching, if an explanation has gone stale, or if an unexplained
difference appears. It needs a pty and a compiler, so it skips where there is
no Linux (the CI runner is Linux; a Windows workstation skips it).
"""

import pytest

pytestmark = [pytest.mark.gate, pytest.mark.needs('cc', 'pty')]


import concurrent.futures
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
REPLAY = ROOT / "tools" / "devkit" / "fsd_replay.py"
DATA = ROOT / "tests" / "data"

SOURCES = [
    "src/lg6151m-mdfs/lg6151m-mdfs.c",
    "src/lg6151m-mdfs/fs_serve.c",
    "src/lg6151m-mdfs/fs_serve_dir.c",
    "src/lg6151m-mdfs/fs_serve_find.c",
    "src/lg6151m-mdfs/fs_msg.c",
    "src/lg6151m-mdfs/fs_binregion.c",
    "src/common/port_write.c",
    "src/common/lg_ccci.c",
]

# two captured vendor boots, each 37 exchanges; the counters are the verdict
CASES = ("fsd-trace-dev5", "fsd-trace-dev7")
VERDICT = "33 matched, 4 explained, 0 unexplained"


@unittest.skipUnless(sys.platform.startswith("linux"), "the replay needs a pty")
class ReplayLive(unittest.TestCase):
    cached = {}

    @classmethod
    def setUpClass(cls):
        if shutil.which("gcc") is None:
            raise unittest.SkipTest("no gcc on this host")
        try:
            os.close(os.openpty()[0])
        except OSError as exc:  # no /dev/ptmx in this sandbox
            raise unittest.SkipTest("no pty: %s" % exc) from exc
        cls.tmp = tempfile.mkdtemp(prefix="fsd-replay-")
        cls.binary = os.path.join(cls.tmp, "lg6151m-mdfs")
        cmd = [
            "gcc", "-O1", "-std=c11", "-Wall", "-Wextra", "-D_GNU_SOURCE",
            "-Isrc/common", "-Isrc/lg6151m-mdfs", "-o", cls.binary,
        ] + [str(ROOT / s) for s in SOURCES]
        built = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        if built.returncode != 0:
            # A build break must be red, not skipped. A stale SOURCES list
            # turned the proof of part two into `skipped` for two rounds
            # (round forty-three) and `make check` stayed green through it.
            raise AssertionError("gcc cannot build the daemon here: "
                                 + built.stderr.strip()[-800:])
        source = DATA / (CASES[0] + ".explained")
        cls.tampered = os.path.join(cls.tmp, "dropped.explained")
        nl, tab = chr(10), chr(9)
        kept = [line for line in source.read_text().splitlines()
                if not line.startswith("13" + tab)]
        with open(cls.tampered, "w", encoding="utf-8") as handle:
            handle.write(nl.join(kept) + nl)
        # The six replays are independent subprocesses on their own roots and
        # ptys; run them together, then the tests read the cached answers. A
        # prefetch that fails is not cached, and the test that needs it runs
        # again and fails with its own detail.
        worker = cls("test_the_recorded_boots_replay_against_this_tree")
        jobs = [(case, None, (), ()) for case in CASES]
        jobs += [(case, None, ("--reuse-handles",), ("--compare-handles",)) for case in CASES]
        jobs += [(CASES[0], None, ("--no-reuse-handles",), ("--compare-handles",)),
                 (CASES[0], cls.tampered, (), ())]
        with concurrent.futures.ThreadPoolExecutor(max_workers=min(len(jobs), os.cpu_count() or 2)) as pool:
            futures = [pool.submit(worker.replay, *job) for job in jobs]
            for future in futures:
                try:
                    future.result()
                except Exception:
                    pass

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def replay(self, case, explained=None, daemon_args=(), replay_args=()):
        key = (case, str(explained), tuple(daemon_args), tuple(replay_args))
        if key in ReplayLive.cached:
            return ReplayLive.cached[key]
        digest = hashlib.sha1(repr(key).encode()).hexdigest()[:12]
        roots = os.path.join(self.tmp, "roots-" + case + "-" + digest)
        binary = " ".join((self.binary,) + tuple(daemon_args))
        proc = subprocess.run(
            [sys.executable, str(REPLAY),
             "--fixture", str(DATA / (case + ".tsv")),
             "--explained", str(explained or DATA / (case + ".explained")),
             "--replay", "--binary", binary, "--roots", roots]
            + list(replay_args),
            cwd=ROOT, capture_output=True, text=True, timeout=300)
        result = (proc.returncode, proc.stdout + proc.stderr)
        ReplayLive.cached[key] = result
        return result

    def first(self, case):
        """Each replay takes ~7 s on a pty; the class prefetches it once."""
        return self.replay(case)

    def test_the_recorded_boots_replay_against_this_tree(self):
        for case in CASES:
            with self.subTest(case=case):
                code, out = self.first(case)
                self.assertEqual(code, 0, out[-2000:])
                self.assertIn(VERDICT, out)
                self.assertNotIn("MISMATCH", out)

    def test_the_lost_write_is_the_only_explanation(self):
        for case in CASES:
            with self.subTest(case=case):
                _, out = self.first(case)
                self.assertIn("EXPLAINED row 13", out)
                self.assertIn("885", out)

    def test_the_vendor_handle_rule_reproduces_every_vendor_number(self):
        """A handle is compared, not excused, when the daemon numbers the
        vendor's way.

        The replay's default translates handles by the path they stand for,
        because this daemon issues each number once per boot and the vendor
        hands a slot's number out again as soon as the modem closes it. With
        `--compare-handles` that translation stops being a licence and becomes a
        test: every open's number is compared against the captured one. The
        daemon's `--reuse-handles` selects the vendor's rule (the default since
        round forty-six), and on both
        captured boots it reproduces every number position for position -
        33 matched, 4 explained and nothing left over, the same verdict the
        translated replay gives (the four are the 885-byte lost write).
        """
        for case in CASES:
            with self.subTest(case=case):
                code, out = self.replay(case, daemon_args=("--reuse-handles",),
                                        replay_args=("--compare-handles",))
                self.assertEqual(code, 0, out[-2000:])
                self.assertIn(VERDICT, out)

    def test_a_handle_is_not_excused_when_it_is_compared(self):
        """...and the comparison is load-bearing: the counter numbering, which
        never reuses a number, has to disagree with the capture.

        `--no-reuse-handles` is named here because round forty-six made the
        vendor's rule the daemon's default: comparing that default against the
        capture is *supposed* to agree, so a test that wants the counter has to
        ask for it. Without the flag this test asserted the old default and
        failed on the first Linux runner that actually ran it."""
        code, out = self.replay(CASES[0], daemon_args=("--no-reuse-handles",),
                                replay_args=("--compare-handles",))
        self.assertNotEqual(code, 0, "compared handles still matched")
        self.assertIn("MISMATCH row", out)
        self.assertIn("unexplained", out)

    def test_a_dropped_explanation_turns_the_row_into_a_failure(self):
        code, out = self.replay(CASES[0], self.tampered)
        self.assertNotEqual(code, 0, "the replay passed without row 13's reason")
        self.assertIn("unexplained", out)


RPC_SOURCES = [
    "src/lg6151m-rpcd/lg6151m-rpcd.c",
    "src/lg6151m-rpcd/rpc_msg.c",
    "src/lg6151m-rpcd/drdi.c",
    "src/common/port_write.c",
    "src/common/lg_ccci.c",
]
RPC_FIXTURE = DATA / "rpc-trace-dev7.tsv"
# one captured vendor boot: the init command, 43 copies and the copy that asks
# for version 0, 45 exchanges in all
RPC_VERDICT = "45 matched, 0 explained, 0 unexplained"


@unittest.skipUnless(sys.platform.startswith("linux"), "the replay needs a pty")
class RpcReplayLive(unittest.TestCase):
    """The recorded RPC conversation, replayed against a built responder.

    The responder reads the modem image and answers a copy command out of it, so
    the replay hands it a fixture image that carries the header it scans for and
    nothing else, and a window that is anonymous instead of the port's mapping.
    What is left to compare is the answer, byte for byte - which is the whole of
    what the modem reads back from this port.
    """

    @classmethod
    def setUpClass(cls):
        if shutil.which("gcc") is None:
            raise unittest.SkipTest("no gcc on this host")
        try:
            os.close(os.openpty()[0])
        except OSError as exc:
            raise unittest.SkipTest("no pty: %s" % exc) from exc
        cls.tmp = tempfile.mkdtemp(prefix="rpc-replay-")
        cls.binary = os.path.join(cls.tmp, "lg6151m-rpcd")
        cmd = ["gcc", "-O1", "-std=c11", "-Wall", "-Wextra", "-pthread",
               "-Isrc/common", "-Isrc/lg6151m-rpcd", "-o", cls.binary]
        built = subprocess.run(cmd + [str(ROOT / s) for s in RPC_SOURCES],
                               cwd=ROOT, capture_output=True, text=True)
        if built.returncode != 0:
            # Same rule on this side: no compiler is a skip, a broken build is
            # a failure - the responder's proof is the only thing that keeps
            # part two of the protocol from disappearing again.
            raise AssertionError("gcc cannot build the responder here: "
                                 + built.stderr.strip()[-800:])

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def replay(self, fixture, json_path=None):
        cmd = [sys.executable, str(REPLAY), "--port", "rpc",
               "--fixture", str(fixture), "--replay", "--binary", self.binary]
        if json_path:
            cmd += ["--json", json_path]
        proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                              timeout=300)
        return proc.returncode, proc.stdout + proc.stderr

    def test_the_recorded_rpc_boot_replays_against_this_tree(self):
        code, out = self.replay(RPC_FIXTURE)
        self.assertEqual(code, 0, out[-2000:])
        self.assertIn(RPC_VERDICT, out)

    def test_the_init_answer_says_version_three(self):
        # the one answer the modem acts on before it sends a single copy
        result = os.path.join(self.tmp, "init.json")
        code, out = self.replay(RPC_FIXTURE, result)
        self.assertEqual(code, 0, out[-2000:])
        with open(result, encoding="utf-8") as handle:
            rows = json.load(handle)["results"]
        self.assertEqual(rows[0]["got"],
                         "0xffff4014:2:4,8:00000000,0001000003000000")
        self.assertEqual(rows[0]["expect"], rows[0]["got"])
        self.assertEqual(len(rows), 45)

    def test_a_tampered_answer_fails_the_replay(self):
        # a gate that cannot fail is not a gate: one version word, changed
        tampered = os.path.join(self.tmp, "tampered.tsv")
        text = RPC_FIXTURE.read_text(encoding="utf-8")
        edited = text.replace(",0001000003000000", ",0001000002000000")
        self.assertNotEqual(text, edited, "the row to tamper with moved")
        with open(tampered, "w", encoding="utf-8", newline="") as handle:
            handle.write(edited)
        code, out = self.replay(tampered)
        self.assertNotEqual(code, 0, "the replay passed with a wrong version word")
        self.assertIn("MISMATCH row 0", out)
        self.assertIn("element 1", out)

if __name__ == "__main__":
    unittest.main()
