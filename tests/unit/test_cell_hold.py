"""Host tests for tools/devkit/cell_hold.py.

The tool is read-only and takes every reading through --root, so the whole
instrument is exercised here against a fixture tree: no device, no root and
no waiting.
"""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.needs('sh')


import contextlib
import hashlib
import io
import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.devkit import cell_hold


class Fixture:
    """A tree that looks like a booted device, as far as the tool reads."""

    def __init__(self, base: Path, md: str | None = "md1:4\n") -> None:
        self.base = base
        (base / "proc").mkdir(parents=True)
        (base / "sys/kernel/ccci").mkdir(parents=True)
        if md is not None:
            (base / cell_hold.CCCI_BOOT).write_text(md, encoding="utf-8")
        self.log = base / "lg6151m-mdfs.log"
        self.log.write_text("", encoding="utf-8")

    def process(self, pid: int, exe: str) -> None:
        d = self.base / "proc" / str(pid)
        d.mkdir(parents=True, exist_ok=True)
        os.symlink(exe, d / "exe")

    def run(self, *extra: str) -> tuple[int, str]:
        argv = ["--root", str(self.base), "--interval", "0",
                "--log", str(self.log), "--out", str(self.base / "hold.tsv")]
        argv += list(extra)
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            code = cell_hold.main(argv)
        return code, buf.getvalue()


class CellHoldTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_md_state_reads_the_kernel_line(self) -> None:
        fx = Fixture(self.base)
        self.assertEqual(cell_hold.md_state(fx.base, 1), 4)
        self.assertIsNone(cell_hold.md_state(fx.base, 2))
        (fx.base / cell_hold.CCCI_BOOT).write_text("md1:3\n", encoding="utf-8")
        self.assertEqual(cell_hold.md_state(fx.base, 1), 3)

    def test_md_state_absent_is_none(self) -> None:
        fx = Fixture(self.base, md=None)
        self.assertIsNone(cell_hold.md_state(fx.base, 1))

    def test_processes_for_is_the_set_not_one_instance(self) -> None:
        fx = Fixture(self.base)
        fx.process(11, "/usr/sbin/lg6151m-mdfs")
        fx.process(12, "/usr/sbin/lg6151m-mdfs")
        fx.process(13, "/usr/sbin/lg6151m-rpcd")
        self.assertEqual(cell_hold.processes_for(fx.base, "/usr/sbin/lg6151m-mdfs"), [11, 12])
        self.assertEqual(cell_hold.processes_for(fx.base, "/usr/sbin/lg6151m-rpcd"), [13])
        self.assertEqual(cell_hold.processes_for(fx.base, "/usr/sbin/absent"), [])

    def test_a_deleted_binary_still_matches(self) -> None:
        fx = Fixture(self.base)
        fx.process(21, "/usr/sbin/lg6151m-mdfs (deleted)")
        self.assertEqual(cell_hold.processes_for(fx.base, "/usr/sbin/lg6151m-mdfs"), [21])

    def test_a_wrapper_is_not_the_daemon(self) -> None:
        """A path that merely contains the name is a different identity."""
        fx = Fixture(self.base)
        fx.process(31, "/usr/bin/env")
        fx.process(32, "/data/v5/modem-watch/ccci_fsd")
        self.assertEqual(cell_hold.processes_for(fx.base, "/usr/sbin/ccci_fsd"), [])

    def test_a_quiet_hold_passes_and_writes_every_sample(self) -> None:
        fx = Fixture(self.base)
        fx.process(41, "/usr/sbin/lg6151m-mdfs")
        fx.process(42, "/usr/sbin/lg6151m-rpcd")
        code, out = fx.run("--samples", "3")
        self.assertEqual(code, 0, out)
        rows = (self.base / "hold.tsv").read_text(encoding="utf-8").splitlines()
        self.assertEqual(rows[0].split("\t")[:4], ["sample", "at", "md", "lg6151m-rpcd"])
        self.assertEqual(len(rows), 5)  # header, three samples, verdict
        self.assertTrue(rows[-1].startswith("VERDICT\tpass"), rows[-1])

    def test_a_missing_role_fails_the_hold(self) -> None:
        fx = Fixture(self.base)
        fx.process(41, "/usr/sbin/lg6151m-rpcd")
        code, out = fx.run("--samples", "2")
        self.assertEqual(code, 1)
        self.assertIn("lg6151m-mdfs is not running", out)

    def test_a_marker_from_an_earlier_boot_is_reported_not_ignored(self) -> None:
        """The log appends across boots: say so rather than read as clean."""
        fx = Fixture(self.base)
        fx.process(41, "/usr/sbin/lg6151m-mdfs")
        fx.process(42, "/usr/sbin/lg6151m-rpcd")
        fx.log.write_text("boot: ok\nassert: dev_fs.c:818\n", encoding="utf-8")
        code, out = fx.run("--samples", "1")
        self.assertEqual(code, 0, out)
        self.assertIn("pre-existing", out)
        self.assertIn("dev_fs.c:818=1", out)

    def test_a_marker_that_appears_during_the_hold_fails(self) -> None:
        rows = [
            {"at": "t1", "md": 4, "roles": {"lg6151m-mdfs": [1], "lg6151m-rpcd": [2]},
             "markers": {"mdfs.err": 1}},
            {"at": "t2", "md": 4, "roles": {"lg6151m-mdfs": [1], "lg6151m-rpcd": [2]},
             "markers": {"mdfs.err": 3}},
        ]
        ok, why = cell_hold.verdict(rows, cell_hold.DEFAULT_ROLES)
        self.assertFalse(ok)
        self.assertIn("sample 2: mdfs.err appeared (2 lines)", why)

    def test_a_modem_that_never_reached_ready_fails(self) -> None:
        fx = Fixture(self.base, md="md1:3\n")
        fx.process(41, "/usr/sbin/lg6151m-mdfs")
        fx.process(42, "/usr/sbin/lg6151m-rpcd")
        code, out = fx.run("--samples", "2")
        self.assertEqual(code, 1)
        self.assertIn("below 4", out)

    def test_one_good_sample_is_not_a_hold(self) -> None:
        """The verdict is the series: a role that dies is caught at any sample."""
        fx = Fixture(self.base)
        fx.process(41, "/usr/sbin/lg6151m-mdfs")
        fx.process(42, "/usr/sbin/lg6151m-rpcd")
        rows = [
            {"at": "t1", "md": 4, "roles": {"lg6151m-mdfs": [1], "lg6151m-rpcd": [2]}, "markers": {}},
            {"at": "t2", "md": 4, "roles": {"lg6151m-mdfs": [], "lg6151m-rpcd": [2]}, "markers": {}},
        ]
        ok, why = cell_hold.verdict(rows, cell_hold.DEFAULT_ROLES)
        self.assertFalse(ok)
        self.assertIn("sample 2", why)

    def test_a_marker_that_was_already_there_is_the_baseline(self) -> None:
        """The hold measures what appeared while it ran, not the boot before it."""
        rows = [
            {"at": "t1", "md": 4, "roles": {"lg6151m-mdfs": [1], "lg6151m-rpcd": [2]},
             "markers": {"mdfs.err": 2}},
            {"at": "t2", "md": 4, "roles": {"lg6151m-mdfs": [1], "lg6151m-rpcd": [2]},
             "markers": {"mdfs.err": 2}},
        ]
        ok, why = cell_hold.verdict(rows, cell_hold.DEFAULT_ROLES)
        self.assertTrue(ok, why)

    def test_no_proc_is_a_precondition_failure(self) -> None:
        code = cell_hold.main(["--root", str(self.base), "--samples", "1"])
        self.assertEqual(code, 2)


    # --- the ssh transport: one block format, one judgment -----------------

    def test_the_block_round_trips_through_the_parser(self) -> None:
        fx = Fixture(self.base)
        fx.process(41, "/usr/sbin/lg6151m-mdfs")
        fx.process(42, "/usr/sbin/lg6151m-mdfs")
        fx.process(43, "/usr/sbin/lg6151m-rpcd")
        fx.log.write_text("dev_fs.c:818 bad\ndev_fs.c:818 again\n", encoding="utf-8")
        text = cell_hold.render_local(
            self.base, cell_hold.DEFAULT_ROLES, [fx.log],
            cell_hold.DEFAULT_MARKERS, 1, False)
        parsed = cell_hold.parse_block(text, cell_hold.DEFAULT_ROLES,
                                       cell_hold.DEFAULT_MARKERS)
        direct = cell_hold.sample(self.base, cell_hold.DEFAULT_ROLES, [fx.log],
                                  cell_hold.DEFAULT_MARKERS, 1, False)
        self.assertEqual(parsed['md'], direct['md'])
        self.assertEqual(parsed['roles'], direct['roles'])
        self.assertEqual(parsed['markers'], direct['markers'])
        self.assertEqual(parsed['roles']['lg6151m-mdfs'], [41, 42])
        self.assertEqual(parsed['markers']['dev_fs.c:818'], 2)

    def test_a_remote_block_is_a_sample(self) -> None:
        text = 'MD 4\nROLE 0 1234\nROLE 0 1240\nROLE 1 1300\nMARK 0 1\nMARK 3 2\n'
        row = cell_hold.parse_block(text, cell_hold.DEFAULT_ROLES,
                                    cell_hold.DEFAULT_MARKERS)
        self.assertEqual(row['md'], 4)
        self.assertEqual(row['roles']['lg6151m-rpcd'], [1234, 1240])
        self.assertEqual(row['roles']['lg6151m-mdfs'], [1300])
        self.assertEqual(row['markers']['dev_fs.c:818'], 1)
        self.assertEqual(row['markers']['mdfs.err'], 2)
        self.assertNotIn('FS_OP_CMPTREAD[fs_ret:-', row['markers'])

    def test_an_index_the_run_was_not_told_about_is_ignored(self) -> None:
        text = 'MD 4\nROLE 7 99\nMARK 99 5\n'
        row = cell_hold.parse_block(text, cell_hold.DEFAULT_ROLES,
                                    cell_hold.DEFAULT_MARKERS)
        self.assertEqual(row['roles'], {'lg6151m-rpcd': [], 'lg6151m-mdfs': []})
        self.assertEqual(row['markers'], {})

    def test_the_remote_command_quotes_every_path_and_marker(self) -> None:
        cmd = cell_hold.remote_command(
            (('r', '/usr/sbin/with space'),), ['/data/v5/logs/a log'],
            ('a b', 'FS_OP_CMPTREAD[fs_ret:-'), 1, True)
        self.assertIn("'/usr/sbin/with space'", cmd)
        self.assertIn("'a b'", cmd)
        self.assertIn("'FS_OP_CMPTREAD[fs_ret:-'", cmd)
        self.assertIn('grep -c -F -e', cmd)
        self.assertIn("'/data/v5/logs/a log'", cmd)
        self.assertIn('dmesg', cmd)
        self.assertIn('md1', cmd)

    def test_the_sample_block_is_portable_to_the_device_shell(self) -> None:
        """A brace group inside `$( )` is a bash reading, not a POSIX one.

        Measured 2026-11-15 on the device's own sh: `$({ cat a; dmesg; } | grep
        -c ...)` is refused outright ("syntax error: unexpected \")\" (expecting
        \"}\"")"), so the first sample of a hold failed before it could measure
        anything. The counts are separate and added up instead.
        """
        cmd = cell_hold.remote_command(
            (('r', '/usr/sbin/r'),), ['/data/v5/logs/a'], ('m',), 1, True)
        self.assertNotIn('$({', cmd)
        self.assertIn(
            "c=$(cat /data/v5/logs/a 2>/dev/null | grep -c -F -e m)", cmd)
        self.assertIn(
            "c=$((c + $(dmesg 2>/dev/null | grep -c -F -e m)))", cmd)
        plain = cell_hold.remote_command(
            (('r', '/usr/sbin/r'),), ['/data/v5/logs/a'], ('m',), 1, False)
        self.assertNotIn('dmesg', plain)

    def test_a_sample_with_no_log_never_reads_stdin(self) -> None:
        """`cat` with no operand eats the script, and the script is stdin.

        Measured 2026-11-15: a hold taken with no `--log` (markers from dmesg
        alone) emitted `c=$(cat  2>/dev/null | grep -c ...)`, the device's own
        `cat` consumed the rest of the block and the shell stopped with
        "unterminated quoted string" after the fifth marker - a sample that
        looks like a device fault and is the instrument's own doing.
        """
        cmd = cell_hold.remote_command(
            (('r', '/usr/sbin/r'),), [], ('m',), 1, False)
        self.assertIn("c=$(cat /dev/null 2>/dev/null | grep -c -F -e m)", cmd)
        self.assertNotIn("cat  2>", cmd)

    def test_the_sample_block_goes_in_on_stdin_not_in_argv(self) -> None:
        """ssh joins its remote argv and lets the far side re-split it.

        Measured 2026-11-15: `ssh HOST sh -c <block>` arrived as several
        commands, so the block's `for ... do ... done` never closed ("unexpected
        end of file (expecting done)"). The bytes go in on stdin, which no shell
        re-reads.
        """
        seen = {}

        class Done:
            returncode = 0
            stdout = b'MD 4\n'
            stderr = b''

        def fake_run(argv, **kwargs):
            seen['argv'] = list(argv)
            seen['input'] = kwargs.get('input')
            return Done()

        original = cell_hold.subprocess.run
        cell_hold.subprocess.run = fake_run
        try:
            run = cell_hold.ssh_runner('box', ['-i', 'key'], 5.0)
            self.assertEqual(run('MD 4\nROLE 0 1'), 'MD 4\n')
        finally:
            cell_hold.subprocess.run = original
        self.assertEqual(seen['argv'][-3:], ['box', 'sh', '-s'])
        self.assertNotIn('ROLE 0 1', ' '.join(seen['argv']))
        self.assertEqual(seen['input'], b'MD 4\nROLE 0 1')

    def test_a_device_that_stops_answering_fails_the_hold(self) -> None:
        def runner(_cmd: str) -> str:
            raise OSError('exit 255: Connection timed out')
        row = cell_hold.sample_ssh(runner, cell_hold.DEFAULT_ROLES, [],
                                   cell_hold.DEFAULT_MARKERS, 1, False)
        self.assertIn('Connection timed out', row['error'])
        ok, why = cell_hold.verdict([row], cell_hold.DEFAULT_ROLES)
        self.assertFalse(ok)
        self.assertIn('sample 1: ssh:', why)

    def test_ssh_main_takes_and_records_a_hold(self) -> None:
        zeros = ' '.join('MARK %d 0' % i for i in range(len(cell_hold.DEFAULT_MARKERS)))
        block = 'MD 4\nROLE 0 11\nROLE 1 12\n' + zeros + '\n'
        calls = []
        def fake_runner(host, options, timeout):
            def run(cmd: str) -> str:
                calls.append(cmd)
                return block
            return run
        original = cell_hold.ssh_runner
        cell_hold.ssh_runner = fake_runner
        try:
            out = self.base / 'hold.tsv'
            code = cell_hold.main(['--ssh', 'box', '--samples', '2',
                                   '--interval', '0', '--out', str(out)])
        finally:
            cell_hold.ssh_runner = original
        self.assertEqual(code, 0)
        self.assertEqual(len(calls), 2)
        body = out.read_text(encoding='utf-8')
        self.assertIn('VERDICT\tpass', body)
        self.assertEqual(body.count('\t4\t'), 2)

    def test_a_role_needs_an_absolute_path(self) -> None:
        import argparse

        with self.assertRaises(argparse.ArgumentTypeError):
            cell_hold.parse_role("lg6151m-mdfs=usr/sbin/lg6151m-mdfs")
        with self.assertRaises(argparse.ArgumentTypeError):
            cell_hold.parse_role("lg6151m-mdfs")


class WatchTest(unittest.TestCase):
    """A watched node is a reading: the copy is the record, the line its name.

    Why the sampler has this at all (2026-11-15): the modem's branch is a
    question about *state*, and the two nodes that carry it are not logs -
    `/sys/kernel/ccci/md_chn` holds the driver's last ~1 KiB of channel
    events, and `/dev/ccci_md1_sta` is a queue of status records whose read
    blocks. A hold that cannot record them measures the daemon's log only,
    which is the side the branch is already proved not to be on.
    """

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_a_watched_node_is_copied_once_per_sample(self) -> None:
        fx = Fixture(self.base)
        fx.process(41, "/usr/sbin/lg6151m-mdfs")
        fx.process(42, "/usr/sbin/lg6151m-rpcd")
        node = fx.base / "sys/kernel/ccci/md_chn"
        node.write_text("md0: port ccci_fs close\n", encoding="utf-8")
        code, _ = fx.run("--samples", "2", "--watch", "/sys/kernel/ccci/md_chn")
        self.assertEqual(code, 0)
        copies = sorted((fx.base / "watch").glob("*.bin"))
        self.assertEqual([p.name for p in copies], ["001-0.bin", "002-0.bin"])
        first = copies[0].read_bytes()
        self.assertEqual(first, node.read_bytes())
        body = (fx.base / "hold.tsv").read_text(encoding="utf-8")
        self.assertIn("watch", body.splitlines()[0])
        self.assertIn("%d:%s" % (len(first),
                                  hashlib.sha256(first).hexdigest()[:8]), body)

    def test_a_node_that_is_not_there_is_a_reading_too(self) -> None:
        """`-` is a fact about the node, not a failure of the hold.

        A hold may watch a node that exists in only one configuration (the
        cell's daemon has a status file, the vendor's does not), so an
        unreadable node is recorded and the verdict is unchanged.
        """
        fx = Fixture(self.base)
        fx.process(41, "/usr/sbin/lg6151m-mdfs")
        fx.process(42, "/usr/sbin/lg6151m-rpcd")
        code, _ = fx.run("--samples", "1", "--watch", "/dev/ccci_md1_sta")
        self.assertEqual(code, 0)
        body = (fx.base / "hold.tsv").read_text(encoding="utf-8")
        # "<index>:<path>=<bytes>:<sha8>": the index is the block line's, so a
        # reader can find the reading this cell came from.
        self.assertIn("0:/dev/ccci_md1_sta=-:-", body)

    def test_the_watch_cell_keeps_the_index_the_block_carried(self) -> None:
        """The block is ordered by argument; the record must not lose that.

        The readings are keyed by path, so writing them sorted by path renames
        the rows: a reader could no longer tell which node index 1 of
        `READ 1 ...` was, and the TSV would name nodes in an order no argument
        asked for.
        """
        rows = [{"at": "2026-11-15T00:00:00Z", "md": 4, "roles": {"r": [1]},
                 "markers": {"m": 0},
                 "reads": {"/sys/kernel/ccci/md_chn":
                           {"index": 1, "bytes": 8, "sha8": "aaaaaaaa"},
                           "/dev/ccci_md1_sta":
                           {"index": 0, "bytes": 56, "sha8": "bbbbbbbb"}},
                 "error": ""}]
        out = self.base / "hold.tsv"
        cell_hold.write_tsv(out, rows, (("r", "/usr/sbin/r"),), True, "held")
        cells = out.read_text(encoding="utf-8").splitlines()[1].split("\t")
        self.assertEqual(cells[-2],
                         "0:/dev/ccci_md1_sta=56:bbbbbbbb"
                         " 1:/sys/kernel/ccci/md_chn=8:aaaaaaaa")

    def test_a_failed_local_read_removes_the_copy_it_denies(self) -> None:
        """The device side unlinks its copy; the tree side has to as well.

        A copy left by an earlier run of the same sample number is not this
        sample's record, and a `-` beside a file that looks like a reading is a
        record that contradicts itself.
        """
        watch_dir = self.base / "watch"
        watch_dir.mkdir()
        stale = watch_dir / "001-0.bin"
        stale.write_bytes(b"an earlier run's bytes")
        row = cell_hold.sample(
            self.base, (("r", "/usr/sbin/r"),), [], ("m",), 1, False,
            watch=("/dev/absent",), watch_dir=watch_dir.as_posix(), sample_no=1)
        self.assertIsNone(row["reads"]["/dev/absent"]["bytes"])
        self.assertFalse(stale.exists(), "a failed read kept the stale copy")

    def test_a_zero_watch_timeout_is_refused(self) -> None:
        """`timeout 0` is "no limit" to coreutils, so 0 is not "do not wait".

        A zero removes the bound a queue node needs, the sample blocks until
        the ssh timeout, and the hold reports a device that stopped answering
        - the instrument's fault read as the device's.
        """
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            code = cell_hold.main([
                "--ssh", "box", "--watch", "/dev/ccci_md1_sta",
                "--watch-timeout", "0", "--out", str(self.base / "hold.tsv")])
        self.assertEqual(code, 2)
        self.assertIn("must be positive", stderr.getvalue())

    def test_the_json_summary_is_the_only_thing_on_stdout(self) -> None:
        """--json prints one document, so the lock notice goes to stderr.

        It used to go to stdout, in front of the json, and no parser can read a
        document with a progress line in front of it.
        """
        def fake_lock(verb, owner, purpose=None):
            return 0, "ok"
        def fake_runner(host, options, timeout):
            block = "MD 4" + chr(10) + "ROLE 0 11" + chr(10) + "ROLE 1 12"
            block += "".join(chr(10) + "MARK %d 0" % i
                             for i in range(len(cell_hold.DEFAULT_MARKERS)))
            return lambda cmd: block
        original_lock, original_runner = cell_hold.lock_call, cell_hold.ssh_runner
        cell_hold.lock_call, cell_hold.ssh_runner = fake_lock, fake_runner
        out, err = io.StringIO(), io.StringIO()
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = cell_hold.main([
                    "--ssh", "box", "--samples", "1",
                    "--watch", "/sys/kernel/ccci/md_chn", "--json",
                    "--out", str(self.base / "hold.tsv")])
        finally:
            cell_hold.lock_call = original_lock
            cell_hold.ssh_runner = original_runner
        self.assertEqual(code, 0)
        payload = json.loads(out.getvalue())
        self.assertTrue(payload["held"])
        self.assertIn("device lock held", err.getvalue())

    def test_the_remote_read_is_bounded_and_quoted(self) -> None:
        """An unbounded `cat` of a queue hangs the sample, not just the read.

        Measured on this board: `timeout 2 cat /dev/ccci_md1_sta` returns one
        56-byte record and exit 143; without the timeout it never returns, and
        a hold that cannot take a sample reports a device that stopped
        answering - the instrument's fault read as the device's.
        """
        cmd = cell_hold.remote_command(
            (("r", "/usr/sbin/r"),), [], ("m",), 1, False,
            watch=("/dev/ccci_md1_sta", "/sys/kernel/ccci/md_chn"),
            watch_dir="/data/v5/run/w", watch_timeout=3, sample_no=7)
        self.assertIn("mkdir -p /data/v5/run/w", cmd)
        self.assertIn("timeout 3 cat /dev/ccci_md1_sta > /data/v5/run/w/007-0.bin", cmd)
        self.assertIn("timeout 3 cat /sys/kernel/ccci/md_chn > /data/v5/run/w/007-1.bin",
                      cmd)
        # A directory with a space must arrive as one word, like every other
        # path in the block.
        spacey = cell_hold.remote_command(
            (("r", "/usr/sbin/r"),), [], ("m",), 1, False,
            watch=("/dev/x",), watch_dir="/data/v5/run/w s")
        self.assertIn("mkdir -p '/data/v5/run/w s'", spacey)
        self.assertIn("'/data/v5/run/w s/001-0.bin'", spacey)
        self.assertIn("sha256sum", cmd)
        # The read keeps the status of cat: a node that is not there must
        # leave no copy behind and say so, not become a zero-byte reading.
        self.assertIn("rc=$?", cmd)
        self.assertIn("rm -f /data/v5/run/w/007-0.bin", cmd)
        self.assertIn("echo READ 0 - -", cmd)
        self.assertIn("echo READ 0 $n $h", cmd)

    def test_a_rewritten_device_path_is_refused(self) -> None:
        """MSYS2 turns an absolute POSIX argument into a host path.

        Measured 2026-11-15 on this workstation: `--watch
        /sys/kernel/ccci/md_chn` reached Python as
        `C:/Users/.../sys/kernel/ccci/md_chn`, the device had no such file, and
        the hold recorded `-` for a node it never read - a measurement that
        measured nothing, which is worse than a failed one.
        """
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            code = cell_hold.main([
                "--ssh", "box", "--watch", "C:/x/sys/kernel/ccci/md_chn",
                "--out", str(self.base / "hold.tsv")])
        self.assertEqual(code, 2)
        self.assertIn("MSYS_NO_PATHCONV", stderr.getvalue())

    def test_a_reading_for_a_node_this_run_was_not_told_about_is_ignored(self) -> None:
        row = cell_hold.parse_block("READ 3 10 aabbccdd\n", (), (), ("/a",))
        self.assertEqual(row["reads"], {})

    def test_a_failed_read_is_not_recorded_as_an_empty_one(self) -> None:
        """The shell creates the copy before cat runs, so absence is not zero.

        Measured 2026-11-15 by the review: `timeout 2 cat /dev/x > copy` on a
        node that does not exist leaves a zero-byte copy behind, and the sample
        read it as `READ 0 0 e3b0c442` - a node that never answered, recorded as
        a node that answered nothing, with the hash of the empty string as the
        proof. Four cases are run through a real POSIX shell; `timeout` is a
        shell function here, so the suite needs no coreutils and no device.
        """
        sh = shutil.which("sh")
        if sh is None:
            self.skipTest("no POSIX shell on this host")
        watch_dir = (self.base / "w").as_posix()
        os.makedirs(watch_dir, exist_ok=True)
        full = self.base / "full"
        full.write_bytes(b"md1: port ccci_fs close" + bytes([10]))
        size = len(full.read_bytes())
        empty = self.base / "empty"
        empty.write_bytes(b"")

        def run(node: Path, shim: str) -> list[str]:
            copy = self.base / "w" / "001-0.bin"
            if copy.exists():
                copy.unlink()
            block = cell_hold.remote_command(
                (("r", "/usr/sbin/r"),), [], ("m",), 1, False,
                watch=(node.as_posix(),), watch_dir=watch_dir, sample_no=1)
            done = subprocess.run([sh, "-s"],
                                  input=(shim + chr(10) + block).encode(),
                                  capture_output=True)
            self.assertEqual(done.returncode, 0, done.stderr)
            return [ln for ln in done.stdout.decode().splitlines()
                    if ln.startswith("READ ")]

        plain = "timeout() { shift; \"$@\"; }"
        rows = run(full, plain)
        self.assertEqual(len(rows), 1)
        self.assertRegex(rows[0], r"^READ 0 %d ([0-9a-f]{8}|-)$" % size)
        self.assertEqual((self.base / "w" / "001-0.bin").read_bytes(),
                         full.read_bytes())

        rows = run(self.base / "absent", plain)
        self.assertEqual(rows, ["READ 0 - -"])
        self.assertFalse((self.base / "w" / "001-0.bin").exists(),
                         "a failed read left its empty copy behind")

        rows = run(empty, plain)
        self.assertRegex(rows[0], r"^READ 0 0 ([0-9a-f]{8}|-)$")
        self.assertEqual((self.base / "w" / "001-0.bin").read_bytes(), b"")

        rows = run(full, "timeout() { shift; printf abcde; return 143; }")
        self.assertRegex(rows[0], r"^READ 0 5 ([0-9a-f]{8}|-)$")
        self.assertEqual((self.base / "w" / "001-0.bin").read_bytes(),
                         b"abcde")

    def test_a_relative_device_path_is_refused(self) -> None:
        """A relative path is read under / on the device, and there it exists.

        The drive-letter test catches the MSYS rewrite; a relative path is the
        other way to read the wrong file, and it fails silently - the device has
        sys/kernel/ccci/md_chn and data/v5/..., so `sys/kernel/ccci/md_chn`
        resolves to a node that answers, just not this one.
        """
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            code = cell_hold.main([
                "--ssh", "box", "--watch", "sys/kernel/ccci/md_chn",
                "--out", str(self.base / "hold.tsv")])
        self.assertEqual(code, 2)
        self.assertIn("must be absolute", stderr.getvalue())

    def test_a_watched_hold_takes_the_device_lock_and_refreshes_it(self) -> None:
        """The copies land under /data: a watched hold is a state-changing run.

        It is also longer than the staleness window of the lock (20 samples 60 s
        apart), so taking the lock once is not enough - it is refreshed with
        every sample, or the last minutes of a hold look abandoned and the next
        session is told it may take the board.
        """
        calls = []
        def fake_lock(verb, owner, purpose=None):
            calls.append((verb, owner))
            return 0, "ok"
        def fake_runner(host, options, timeout):
            block = "MD 4" + chr(10) + "ROLE 0 11" + chr(10) + "ROLE 1 12"
            block += "".join(chr(10) + "MARK %d 0" % i
                             for i in range(len(cell_hold.DEFAULT_MARKERS)))
            return lambda cmd: block
        original_lock, original_runner = cell_hold.lock_call, cell_hold.ssh_runner
        cell_hold.lock_call, cell_hold.ssh_runner = fake_lock, fake_runner
        try:
            code = cell_hold.main([
                "--ssh", "box", "--samples", "3", "--interval", "0",
                "--watch", "/sys/kernel/ccci/md_chn",
                "--out", str(self.base / "hold.tsv")])
        finally:
            cell_hold.lock_call = original_lock
            cell_hold.ssh_runner = original_runner
        self.assertEqual(code, 0)
        self.assertEqual([v for v, _o in calls],
                         ["acquire", "touch", "touch", "touch", "release"])
        self.assertEqual({o for _v, o in calls}, {"cell-hold"})

    def test_a_hold_that_only_reads_takes_no_lock(self) -> None:
        """A sample without --watch writes nothing on the device.

        The lock exists for the copies under /data; a read-only hold is the
        instrument that can be run beside someone else work.
        """
        calls = []
        def fake_lock(verb, owner, purpose=None):
            calls.append(verb)
            return 0, "ok"
        def fake_runner(host, options, timeout):
            block = "MD 4" + chr(10) + "ROLE 0 11" + chr(10) + "ROLE 1 12"
            block += "".join(chr(10) + "MARK %d 0" % i
                             for i in range(len(cell_hold.DEFAULT_MARKERS)))
            return lambda cmd: block
        original_lock, original_runner = cell_hold.lock_call, cell_hold.ssh_runner
        cell_hold.lock_call, cell_hold.ssh_runner = fake_lock, fake_runner
        try:
            code = cell_hold.main(["--ssh", "box", "--samples", "1",
                                   "--out", str(self.base / "hold.tsv")])
        finally:
            cell_hold.lock_call = original_lock
            cell_hold.ssh_runner = original_runner
        self.assertEqual(code, 0)
        self.assertEqual(calls, [])

    def test_a_refused_lock_stops_the_hold_before_the_first_sample(self) -> None:
        """A lock that cannot be taken is a device someone else is driving.

        The copies are a write; sampling anyway would put two sessions on the
        board at once, so the hold stops before it reads anything.
        """
        sampled = []
        def fake_lock(verb, owner, purpose=None):
            return 2, "BUSY owner=lead purpose=slot switch age=12s"
        def fake_runner(host, options, timeout):
            def run(cmd: str) -> str:
                sampled.append(cmd)
                return "MD 4"
            return run
        stderr = io.StringIO()
        original_lock, original_runner = cell_hold.lock_call, cell_hold.ssh_runner
        cell_hold.lock_call, cell_hold.ssh_runner = fake_lock, fake_runner
        try:
            with contextlib.redirect_stderr(stderr):
                code = cell_hold.main([
                    "--ssh", "box", "--samples", "2", "--interval", "0",
                    "--watch", "/sys/kernel/ccci/md_chn",
                    "--out", str(self.base / "hold.tsv")])
        finally:
            cell_hold.lock_call = original_lock
            cell_hold.ssh_runner = original_runner
        self.assertEqual(code, 2)
        self.assertEqual(sampled, [])
        self.assertIn("BUSY owner=lead", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
