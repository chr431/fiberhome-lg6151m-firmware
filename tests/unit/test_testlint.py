"""testlint: each pin is refused, a marker with a reason is the only way through.

The lint is a tool like any other (ADR-0045, R4): what is proved here is its
refusal path - a source-text pin, an absence pin, a clock assertion and a
write into the tree are each named - and the two things it must not do:
pass a linter with more than five tests, or call a program's own output a pin.
"""
import pathlib
import shutil
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import testlint  # noqa: E402

PINNED = '''\
import pathlib
import time
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "rootfs" / "etc" / "x.sh"
EVIDENCE = ROOT / "_local" / "evidence"
OUT = ROOT / "out" / "x"
MARK


class T(unittest.TestCase):
    data = {"elapsed_ms": 900.0}

    def test_pins(self):
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("set -eu", text)R1
        self.assertNotIn("reboot", text)R2
        self.assertLessEqual(self.data["elapsed_ms"], 1000.0)R3
        time.sleep(3)R3
        EVIDENCE.mkdir(parents=True, exist_ok=True)R7
        (OUT / "a.json").write_text("{}", encoding="utf-8")R7
'''
BEHAVIOUR = '''\
import pathlib
import subprocess
import tempfile
import unittest


class T(unittest.TestCase):
    def test_behaviour(self):
        with tempfile.TemporaryDirectory() as td:
            log = pathlib.Path(td) / "log"
            log.write_text("started ok\\n", encoding="utf-8")
            done = subprocess.run(["cat", str(log)], capture_output=True, text=True)
            self.assertIn("ok", done.stdout)
            self.assertIn("ok", log.read_text(encoding="utf-8"))
            self.assertLessEqual(len(done.stdout), 20)
'''
WINDOWS = ('import sys, unittest\n\n\nclass T(unittest.TestCase):\n'
           '    def test_x(self):\n        if sys.' + 'platform == "win32":\n'
           '            self.skipTest("not here")\n')


def tree(case: unittest.TestCase, unit: dict[str, str], tools: dict[str, int] | None = None) -> pathlib.Path:
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="testlint-"))
    case.addCleanup(lambda: shutil.rmtree(tmp, ignore_errors=True))
    (tmp / "tests" / "unit").mkdir(parents=True)
    for name, text in unit.items():
        (tmp / "tests" / "unit" / (name + ".py")).write_text(text, encoding="utf-8", newline="\n")
    for tool, count in (tools or {}).items():
        (tmp / "tools" / "check").mkdir(parents=True, exist_ok=True)
        (tmp / "tools" / "check" / (tool + ".py")).write_text("", encoding="utf-8")
        body = "import unittest\n\n\nclass T(unittest.TestCase):\n" + "".join(
            "    def test_%d(self):\n        self.assertTrue(True)\n" % n for n in range(count))
        (tmp / "tests" / "unit" / ("test_%s.py" % tool)).write_text(body, encoding="utf-8")
    return tmp


def rules(tmp: pathlib.Path, tier: str = "loop") -> list[str]:
    rows = {name: (tier, "-") for name in ("test_pins", "test_behaviour", "test_windows")}
    findings, _table, _total = testlint.audit(tmp, rows)
    return sorted({f.rule.split()[0] for f in findings}, key=lambda r: (len(r), r))


class LintTests(unittest.TestCase):
    def test_each_pin_is_refused_and_a_marker_is_the_only_way_through(self):
        bare = PINNED.replace("R1", "").replace("R2", "").replace("R3", "").replace("R7", "") \
                     .replace("MARK", "")
        tmp = tree(self, {"test_pins": bare})
        self.assertEqual(rules(tmp), ["R1", "R2", "R3", "R7"])
        marked = (PINNED.replace("R1", "  # v5t: text-ok the file is the interface")
                       .replace("R2", "  # v5t: invariant it must never reboot")
                       .replace("R3", "  # v5t: clock-ok the loop may wait")
                       .replace("R7", "  # v5t: evidence-ok the write is the point")
                       .replace("MARK", ""))
        tmp = tree(self, {"test_pins": marked})
        self.assertEqual(rules(tmp), [])
        # The clock is the contracts tier's own: there it is not a finding.
        tmp = tree(self, {"test_pins": PINNED.replace("R1", "").replace("R2", "")
                          .replace("R3", "").replace("R7", "").replace("MARK", "")})
        self.assertNotIn("R3", rules(tmp, tier="contracts"))

    def test_a_linter_may_not_carry_more_than_five_tests(self):
        tmp = tree(self, {}, {"fake": 6})
        findings, _table, _total = testlint.audit(tmp, {})
        self.assertEqual([f.rule.split()[0] for f in findings], ["R4"])
        self.assertIn("6 tests for tools/check/fake.py (max 5)", findings[0].text)
        tmp = tree(self, {}, {"fake": 5})
        self.assertEqual(testlint.audit(tmp, {})[0], [])

    def test_a_windows_branch_is_a_need_and_a_programs_output_is_not_a_pin(self):
        tmp = tree(self, {"test_windows": WINDOWS, "test_behaviour": BEHAVIOUR})
        findings, table, _total = testlint.audit(tmp, {})
        self.assertEqual([f.rule for f in findings], ["win"])
        self.assertEqual([f.module for f in findings], ["test_windows"])
        self.assertEqual([row[0] for row in table], ["test_behaviour", "test_windows"])


if __name__ == "__main__":
    unittest.main()
