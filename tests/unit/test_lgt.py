"""lgt and the runner: the refusals the test discipline stands on.

`lgt` is the front door and `unit_run.py` the engine (ADR-0045). A tool's
host test proves its refusal path, and these are the four that must never
give way: a module without a tier is refused, a skip needs a need the venue
does not meet, a module over its budget is red on the workstation and only
said where the run says so (CI judges no wall time), and the mirror takes its
modes from git and never writes to the source repository. The Windows stage's
hand-off to WSL is judged on any OS: it reads a talkative stderr while it
reads stdout, keeps every line but the launcher's notice, and lets the
mirror's git speak only when a step fails. The plan that hand-off carries is
written into `out/`, which a fresh clone does not have.
"""
import contextlib
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
import unittest.mock

ROOT = pathlib.Path(__file__).resolve().parents[2]
RUNNER = ROOT / "tools" / "check" / "unit_run.py"
sys.path.insert(0, str(ROOT / "tools" / "check"))
sys.path.insert(0, str(ROOT / "tools" / "test"))

import unit_run  # noqa: E402
import lgt  # noqa: E402

LEDGER = "module\ttier\tneeds\tbudget_s\tscope\tnote\n"
GOOD = "import unittest\n\n\nclass A(unittest.TestCase):\n    def test_ok(self):\n        self.assertTrue(True)\n"
BAD = "import unittest\n\n\nclass B(unittest.TestCase):\n    def test_no(self):\n        self.assertEqual(1, 2)\n"
SKIPPER = ("import unittest\n\n\nclass S(unittest.TestCase):\n"
           "    @unittest.skip('venue')\n    def test_skipped(self):\n        pass\n")
# A budget no module can meet: the interpreter's own start is a hundred times
# longer, so a module is over it without sleeping (the loop has no clock to wait on).
TINY = "0.001"


def write(path: pathlib.Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


def venue(case: unittest.TestCase, rows: list[str], modules: dict[str, str]) -> pathlib.Path:
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="lgt-"))
    case.addCleanup(lambda: shutil.rmtree(tmp, ignore_errors=True))
    write(tmp / "tests" / "__init__.py", "")
    write(tmp / "tests" / "unit" / "__init__.py", "")
    for name, body in modules.items():
        write(tmp / "tests" / "unit" / (name + ".py"), body)
    ledger(tmp, rows)
    return tmp


def ledger(tmp: pathlib.Path, rows: list[str]) -> None:
    write(tmp / "tests" / "TESTS.tsv", LEDGER + "".join(row + "\n" for row in rows))


def run(args: list[str], root: pathlib.Path, **env: str) -> subprocess.CompletedProcess:
    """The runner in a venue, with this shell's budget mode dropped unless a
    test names one: a CI job's LG_BUDGET must not decide a venue test."""
    full = {k: v for k, v in os.environ.items() if k != "LG_BUDGET"}
    full.update(env)
    return subprocess.run([sys.executable, str(RUNNER), "--root", str(root), *args],
                          capture_output=True, text=True, timeout=120, encoding="utf-8",
                          env=full)


class RunnerTests(unittest.TestCase):
    def test_a_module_without_a_tier_is_refused(self):
        tmp = venue(self, ["test_alpha\tloop\t-\t-\t-\t-"], {"test_alpha": GOOD, "test_orphan": GOOD})
        with self.assertRaisesRegex(SystemExit, "no row .* for test_orphan"):
            unit_run.ledger(tmp)
        (tmp / "tests" / "unit" / "test_orphan.py").unlink()
        ledger(tmp, ["test_alpha\tloop\t-\t-\t-\t-", "test_gone\tloop\t-\t-\t-\t-"])
        with self.assertRaisesRegex(SystemExit, "a module that is gone: test_gone"):
            unit_run.ledger(tmp)

    def test_a_skip_needs_a_need_the_venue_lacks_and_a_failure_is_named(self):
        rows = ["test_skips\tloop\t-\t-\t-\t-", "test_bad\tloop\t-\t-\t-\t-"]
        tmp = venue(self, rows, {"test_skips": SKIPPER, "test_bad": BAD})
        out = run([], tmp)
        self.assertEqual(out.returncode, 1, out.stdout + out.stderr)
        self.assertIn("FAILED: test_bad", out.stdout)
        self.assertIn("AssertionError", out.stdout)
        # The failure is the first finding; with it gone, the bare skip is the next.
        (tmp / "tests" / "unit" / "test_bad.py").unlink()
        ledger(tmp, rows[:1])
        out = run([], tmp)
        self.assertEqual(out.returncode, 1, out.stdout)
        self.assertIn("test_skips skipped 1", out.stdout)
        self.assertIn("skipped undeclared", out.stdout)
        # A need the venue cannot meet is the one honest reason to skip.
        ledger(tmp, ["test_skips\tloop\tcross\t-\t-\t-"])
        out = run([], tmp)
        self.assertEqual(out.returncode, 0, out.stdout)
        self.assertIn("1 test OK (skipped=1)", out.stdout)
        listed = run(["--list", "--tiers", "loop"], tmp)
        self.assertIn("(venue lacks cross)", listed.stdout)

    def test_a_module_over_its_budget_is_red(self):
        tmp = venue(self, ["test_tiny\tloop\t-\t" + TINY + "\t-\t-"], {"test_tiny": GOOD})
        out = run([], tmp)
        self.assertEqual(out.returncode, 1, out.stdout)
        self.assertIn("OVER BUDGET (0.001s)", out.stdout)
        self.assertIn("- OVER BUDGET", out.stdout)
        out = run(["--budget", "report"], tmp)
        self.assertEqual(out.returncode, 0, out.stdout)
        self.assertIn("WARN test_tiny: ", out.stdout)

    def test_ci_reports_a_budget_and_never_judges_it(self):
        """CI judges no wall time (ADR-0045, amended 2026-12-01): with the
        run's LG_BUDGET=report a module over its budget is said and not red,
        its budget is no longer its deadline, the flag still wins over the
        variable, the workstation keeps enforce, and a word that is neither
        mode is refused."""
        tmp = venue(self, ["test_tiny\tloop\t-\t" + TINY + "\t-\t-"], {"test_tiny": GOOD})
        out = run([], tmp, LG_BUDGET="report")
        self.assertEqual(out.returncode, 0, out.stdout)
        self.assertIn("budgets are reported here, not judged", out.stdout)
        self.assertIn("OVER BUDGET (0.001s)", out.stdout)      # measured, and said
        self.assertIn("WARN test_tiny: ", out.stdout)
        self.assertNotIn("- OVER BUDGET", out.stdout)
        self.assertEqual(run([], tmp).returncode, 1)           # no variable: enforce
        self.assertEqual(run([], tmp, LG_BUDGET="enforce").returncode, 1)
        self.assertEqual(run(["--budget", "enforce"], tmp, LG_BUDGET="report").returncode, 1)
        out = run([], tmp, LG_BUDGET="widen")
        self.assertEqual(out.returncode, 2, out.stdout + out.stderr)
        self.assertIn("enforce or report", out.stderr)
        # a budget that is only reported is not the module's deadline either
        self.assertEqual(unit_run.module_timeout(0.0, 0.5), 30.0)
        self.assertEqual(unit_run.module_timeout(0.0, 0.5, reported=True), 600.0)
        self.assertEqual(unit_run.module_timeout(0.0, 200.0, reported=True), 1200.0)
        # the mode itself: the flag, then the variable, then enforce. The shell's
        # own LG_BUDGET - CI runs this module with it set - decides nothing here.
        with unittest.mock.patch.dict(os.environ, {"LG_BUDGET": "report"}):
            self.assertEqual(unit_run.budget_mode(None), "report")
            self.assertEqual(lgt.budget_mode("enforce"), "enforce")
        with unittest.mock.patch.dict(os.environ):
            os.environ.pop("LG_BUDGET", None)
            self.assertEqual(lgt.budget_mode(None), "enforce")
            self.assertEqual(unit_run.budget_mode("report"), "report")
        with self.assertRaisesRegex(ValueError, "enforce or report"):
            lgt.budget_mode("widen")


class MirrorTests(unittest.TestCase):
    def test_the_mirror_takes_its_modes_from_git_and_never_writes_the_source(self):
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="lgt-mirror-"))
        self.addCleanup(lambda: shutil.rmtree(tmp, ignore_errors=True))
        src, dst = tmp / "src", tmp / "mirror"
        src.mkdir()

        def git(*args: str) -> str:
            return subprocess.check_output(["git", "-C", str(src), *args], text=True,
                                           encoding="utf-8").strip()

        git("init", "-q")
        git("config", "user.email", "lgt@test")
        git("config", "user.name", "lgt")
        git("config", "core.autocrlf", "false")
        write(src / "run.sh", "#!/bin/sh\necho ran\n")
        write(src / "plain.txt", "plain\n")
        git("add", "run.sh", "plain.txt")
        git("update-index", "--chmod=+x", "run.sh")
        git("commit", "-q", "-m", "two files")
        head = git("rev-parse", "HEAD")
        # A mount that reports 777 for everything and 644 for a script.
        (src / "plain.txt").chmod(0o777)
        (src / "run.sh").chmod(0o644)

        stats = lgt.sync(src, dst)
        self.assertTrue(stats["fresh"] and stats["files"] == 2, stats)
        self.assertEqual((dst / "run.sh").stat().st_mode & 0o777, 0o755)
        self.assertEqual((dst / "plain.txt").stat().st_mode & 0o777, 0o644)

        git("rm", "-q", "-f", "plain.txt")
        git("commit", "-q", "-m", "one file")
        write(src / "run.sh", "#!/bin/sh\necho changed\n")
        lgt.sync(src, dst)
        self.assertFalse((dst / "plain.txt").exists(), "a file the tree dropped stayed")
        self.assertIn("changed", (dst / "run.sh").read_text(encoding="utf-8"))
        self.assertEqual(subprocess.check_output(
            ["git", "-C", str(dst), "rev-parse", "HEAD"], text=True).strip(),
            git("rev-parse", "HEAD"))
        self.assertNotEqual(git("rev-parse", "HEAD"), head)
        self.assertEqual(git("status", "--porcelain").split(None, 1), ["M", "run.sh"],
                         "the source was written to")


class SyncPlanTests(unittest.TestCase):
    """The Windows stage's sync plan, written before the hand-off to WSL."""

    def test_a_tree_with_no_out_directory_gets_its_plan_where_the_mirror_reads_it(self):
        """A fresh clone has no out/ (it is gitignored), and the first command
        on Windows writes the plan before WSL runs (2026-12-12: `lgt doctor`
        on a fresh clone died with FileNotFoundError on
        out/lgt-sync.<pid>.plan.json). The plan lands under out/ and the
        mirror consumes it."""
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="lgt-plan-"))
        self.addCleanup(lambda: shutil.rmtree(tmp, ignore_errors=True))
        src, dst = tmp / "src", tmp / "mirror"
        src.mkdir()
        write(src / ".gitignore", "out/\n")
        write(src / "a.txt", "a\n")

        def git(*args: str) -> str:
            return subprocess.check_output(["git", "-C", str(src), *args], text=True,
                                           encoding="utf-8").strip()

        git("init", "-q")
        git("config", "user.email", "lgt@test")
        git("config", "user.name", "lgt")
        git("config", "core.autocrlf", "false")
        git("add", ".gitignore", "a.txt")
        git("commit", "-q", "-m", "one tree")
        self.assertFalse((src / "out").exists(), "the venue already had out/")

        plan = lgt.sync_plan(src)  # the call that raised on a fresh clone
        self.assertEqual(plan.parent, src / "out")
        spec = json.loads(plan.read_text(encoding="utf-8"))  # what the WSL stage reads
        self.assertEqual(spec["head"], git("rev-parse", "HEAD"))
        self.assertEqual(sorted(spec["manifest"]), [".gitignore", "a.txt"])
        self.assertEqual(sorted(spec["changed"]), [".gitignore", "a.txt"])

        lgt.sync(src, dst, spec)
        self.assertEqual((dst / "a.txt").read_text(encoding="utf-8"), "a\n")
        self.assertEqual(git("status", "--porcelain"), "", "the source was written to")


class HandOffTests(unittest.TestCase):
    """The Windows stage's hand-off to the venue, on whatever OS runs this."""

    # A child that says more on stderr than any pipe holds before it says
    # anything on stdout.
    TALKATIVE = ("import sys\n"
                 "sys.stderr.write('w' * 400000 + '\\n')\n"
                 "sys.stdout.write('out\\n')\n")

    def test_stderr_is_read_while_stdout_is_read(self):
        """A child with a talkative stderr still runs to its end and its stdout
        arrives. A reader that takes stderr only after stdout never gets there:
        the child blocks on a full pipe and stdout never ends (2026-12-04: the
        workstation's `lgt loop` hung with its output complete)."""
        proc = subprocess.Popen([sys.executable, "-c", self.TALKATIVE],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(proc.kill)
        shown, kept = io.StringIO(), []
        worker = threading.Thread(target=lambda: kept.append(lgt.hand_off(proc)), daemon=True)
        with contextlib.redirect_stdout(shown):
            worker.start()
            worker.join(60)  # a guard, not a measurement: it turns a deadlock into a red
        self.assertFalse(worker.is_alive(), "the hand-off is still waiting for the end of stdout")
        self.assertEqual(shown.getvalue(), "out\n")
        self.assertTrue(kept and kept[0] == b"w" * 400000 + b"\n", "stderr came back %d bytes" % (
            len(kept[0]) if kept else -1))
        self.assertEqual(proc.wait(timeout=30), 0)

    def test_the_paths_of_the_venue_are_rewritten_and_the_rest_is_passed(self):
        proc = subprocess.Popen([sys.executable, "-c", "print('/mnt/d/a/b/x')\nprint('plain')"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(proc.kill)
        shown = io.StringIO()
        with contextlib.redirect_stdout(shown):
            self.assertEqual(lgt.hand_off(proc, ("/mnt/d/a/b/", "D:/a/b/")), b"")
        self.assertEqual(shown.getvalue(), "D:/a/b/x\nplain\n")
        self.assertEqual(proc.wait(timeout=30), 0)

    def test_only_the_launchers_notice_is_dropped(self):
        """The launcher's proxy notice goes, in UTF-16 or in UTF-8, and every
        other line of the same stream stays (2026-12-04: with the notice
        present, the whole stream went with it, and a hand-off that died left
        nothing to read but its exit code)."""
        notice16 = "wsl: 检测到 localhost 代理配置，但未镜像到 WSL。".encode("utf-16-le")
        self.assertEqual(lgt.wsl_notices(b""), [])
        self.assertEqual(lgt.wsl_notices(notice16 + "\r\n".encode("utf-16-le")), [])
        self.assertEqual(lgt.wsl_notices(notice16 + "\n\x00".encode() + b"fatal: boom\n"), ["fatal: boom"])
        utf8 = "wsl: 检测到 localhost 代理配置，但未镜像到 WSL。\n".encode("utf-8")
        self.assertEqual(lgt.wsl_notices(utf8 + b"fatal: boom\npython3: can't open file 'x'\n"),
                         ["fatal: boom", "python3: can't open file 'x'"])
        # the launcher's own bad news, with no notice in front of it
        message = "wsl: 没有正在运行的分发。".encode("utf-16-le") + "\n".encode("utf-16-le")
        self.assertEqual(lgt.wsl_notices(message), ["wsl: 没有正在运行的分发。"])

    def test_the_mirrors_git_steps_speak_only_when_one_fails(self):
        """What the mirror's git says is plumbing, not the run's output: a step
        that succeeds prints nothing, a step that fails names git's own reason
        and stops the run (2026-12-04: the fetch's refspec warnings were 4 KB
        on the venue's stderr, one pipe more than the hand-off held)."""
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="lgt-git-"))
        self.addCleanup(lambda: shutil.rmtree(tmp, ignore_errors=True))
        quiet = subprocess.run(
            [sys.executable, "-c", "import sys; sys.path.insert(0, %r); import lgt; lgt.git_step('--version')"
             % str(ROOT / "tools" / "test")], capture_output=True, text=True, timeout=60)
        self.assertEqual((quiet.returncode, quiet.stdout, quiet.stderr), (0, "", ""), quiet.stderr)
        failing = ["-C", str(tmp), "fetch", "--quiet", "origin", "+refs/*:refs/*"]  # no repository there
        git_says = subprocess.run(["git", *failing], capture_output=True, text=True).stderr.strip()
        self.assertTrue(git_says, "the command was meant to fail")
        with self.assertRaises(SystemExit) as stopped:
            lgt.git_step(*failing)
        self.assertIn(git_says, str(stopped.exception))


class LocalLayoutTests(unittest.TestCase):
    """_local/ is untracked, not unregistered: doctor names what the page omits."""

    def test_a_directory_the_layout_page_does_not_register_is_named(self):
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="lgt-local-"))
        self.addCleanup(lambda: shutil.rmtree(tmp, ignore_errors=True))
        write(tmp / "docs" / "reference" / "local-layout.md",
              "# layout\n\n| What | Where |\n|---|---|\n| Build output | `_local/build/**` |\n")
        (tmp / "_local" / "build").mkdir(parents=True)
        (tmp / "_local" / "scratch").mkdir()
        write(tmp / "_local" / "flash-state.tsv", "slot\n")  # a file is not a directory
        self.assertEqual(lgt.unregistered_local_roots(tmp), ["scratch"])

    def test_a_tree_with_no_local_directory_registers_nothing(self):
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="lgt-local-"))
        self.addCleanup(lambda: shutil.rmtree(tmp, ignore_errors=True))
        write(tmp / "docs" / "reference" / "local-layout.md", "`_local/build/`\n")
        self.assertEqual(lgt.unregistered_local_roots(tmp), [])


class ClassifyTests(unittest.TestCase):
    """Changes under openwrt/ are never classified as docs-only (PR-7.4)."""

    def test_openwrt_paths_are_not_docs_only(self):
        for path in (
            "openwrt/README.md",
            "openwrt/feeds.lock",
            "openwrt/scripts/v6_prepare_tree.sh",
            "openwrt/target/overlay.tsv",
        ):
            self.assertFalse(lgt.DOC_ONLY.match(path), path)
        self.assertTrue(lgt.DOC_ONLY.match("docs/runbooks/v6-drill.md"))


if __name__ == "__main__":
    unittest.main()
