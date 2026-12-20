"""Unit tests for tools/check/run_gates.py."""
from __future__ import annotations

import contextlib
import importlib.util
import io
import os
import sys
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("run_gates", ROOT / "tools" / "check" / "run_gates.py")
assert SPEC and SPEC.loader
run_gates = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = run_gates
SPEC.loader.exec_module(run_gates)


class RunGatesTests(unittest.TestCase):
    def test_all_gates_pass_and_verbose_prints_output(self) -> None:
        gates = [
            run_gates.Gate("first", "loop", (sys.executable, "-c", "import time; time.sleep(0.05); print('a ok')")),
            run_gates.Gate("second", "gate", (sys.executable, "-c", "print('b ok')")),
        ]
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = run_gates.run_gates(gates, jobs=2, cwd=ROOT, verbose=True)
        self.assertEqual(rc, 0)
        out = buf.getvalue()
        self.assertLess(out.index("first"), out.index("second"))
        self.assertIn("a ok", out)
        self.assertIn("b ok", out)

    def test_failure_and_oserror_return_nonzero(self) -> None:
        gates = [
            run_gates.Gate("ok-a", "loop", (sys.executable, "-c", "print('ok')")),
            run_gates.Gate("bad-b", "gate", (sys.executable, "-c", "import sys; print('boom'); sys.exit(3)")),
            run_gates.Gate("missing-c", "gate", ("/nonexistent/lg-no-such-bin",)),
        ]
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = run_gates.run_gates(gates, jobs=2, cwd=ROOT)
        self.assertEqual(rc, 1)
        out = buf.getvalue()
        self.assertIn("FAIL(rc=3)", out)
        self.assertIn("FAIL(rc=127)", out)
        self.assertIn("boom", out)

    def test_main_forwards_verbose_and_leak_env(self) -> None:
        captured: dict = {}

        def fake_run(gates, jobs, verbose=False):
            captured["gates"] = gates
            captured["verbose"] = verbose
            return 0

        env = {"LEAK_TERMS_FILE": "custom.txt", "LEAK_REQUIRE_TERMS": "1", "LEAK_ARGS": "--tracked-only"}
        with mock.patch.dict(os.environ, env, clear=False), mock.patch.object(run_gates, "run_gates", fake_run):
            rc = run_gates.main(["--group", "gate", "--verbose"])
        self.assertEqual(rc, 0)
        self.assertTrue(captured["verbose"])
        leak_argv = next(g for g in captured["gates"] if g.name == "leak").argv
        self.assertIn("--require-terms", leak_argv)
        self.assertIn("--tracked-only", leak_argv)
        self.assertIn("custom.txt", leak_argv)

    def test_build_gates_matches_expected_groups(self) -> None:
        gates = run_gates.build_gates(sys.executable, "_local/leak_terms.txt", False, [])
        names = [g.name for g in gates]
        self.assertEqual(len(names), 16)
        self.assertEqual(len(names), len(set(names)))
        self.assertEqual([g.name for g in gates if g.group == "gate"], ["linkcheck", "leak"])
        self.assertNotIn("--require-terms", next(g for g in gates if g.name == "leak").argv)
        req = run_gates.build_gates(sys.executable, "_local/leak_terms.txt", True, ["--tracked-only"])
        leak_argv = next(g for g in req if g.name == "leak").argv
        self.assertIn("--require-terms", leak_argv)
        self.assertIn("--tracked-only", leak_argv)


if __name__ == "__main__":
    unittest.main()
