#!/usr/bin/env python3
"""testlint.py - the test discipline's mechanical checks.

This is the tripwire for the rules a reader cannot see at a glance, judged on
the syntax tree of every module under tests/unit/:

  R1  a source-text pin: an assertion of a substring, or of an equality with
      a literal, over text read from src/, rootfs/, board/, configs/ or
      docs/. A test judges what the code does, not how it is spelled.
  R2  an absence pin: an assertion that a scan of the tree is empty, or that
      a source file does not mention something. It pins what is not
      implemented today; the day that changes, the test has to go.
  R3  a wall-clock assertion, or a sleep longer than a second, in a module
      of the loop or gate tier. Timing is the contracts tier's, judged
      against a guard band, never an assertion in the loop.
  R7  a write into the repository tree, to a fixed path under _local/ or
      out/. A test builds its venue and leaves nothing behind.

and two additional checks: a module that reads a document or a ledger without
`pytest.mark.docs` (R5), and a Windows-only branch (Windows is not a venue).

A finding is refused unless its line carries a marker with its reason:

  # lgt: text-ok <why this file is the interface and not the spelling>
  # lgt: invariant <why this absence must hold forever>
  # lgt: clock-ok <why the loop may wait this long>
  # lgt: evidence-ok <why this write is the point>  (or a LG_TEST_EVIDENCE gate)

`--audit` adds the per-module audit table, which is the audit the
discipline asks for at every release; `--report` does not fail. In the gate
the run is one summary line until it is clean.

usage: testlint.py [--report] [--audit] [--root DIR]
"""
from __future__ import annotations

import argparse
import ast
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from _common import ROOT  # noqa: E402

SOURCE_SEGMENTS = ("src", "openwrt", "board", "configs", "docs")
FIXED_SEGMENTS = ("_local", "out")
READ_ATTRS = ("read_text", "read_bytes")
SCAN_ATTRS = ("rglob", "glob", "iterdir", "walk")
HAYSTACK_ASSERTS = ("assertIn", "assertNotIn", "assertRegex", "assertNotRegex")
CLOCK_WORDS = re.compile(r"elapsed|latency|duration|seconds|_ms\b|_secs?\b|took", re.I)
MARKERS = ("text-ok", "invariant", "clock-ok", "evidence-ok")
WINDOWS_BRANCH = re.compile(
    r'os\.name\s*==\s*"nt"|sys\.platform\s*==\s*"win32"|platform\.system\(\)\s*==\s*"Windows"')
WRITE_ATTRS = ("write_text", "write_bytes", "mkdir", "touch", "symlink_to", "unlink",
               "mkfifo", "rmtree")
RULES = ("R1", "R2", "R3", "R7", "R5", "win")
# What makes a module a document join: it reads one of these, so a docs-only
# change can break it, so CI's docs job has to run it (scope=docs).
LEDGERS = ("VERSION", "CHANGELOG.md", "VERSIONS.tsv", "flash-state.tsv")
IN_DOCS = re.compile(r"(?:^|/)docs/")


def marker(line: str) -> str:
    """The marker a source line carries, or ""."""
    found = re.search(r"#\s*lgt:\s*(%s)\b" % "|".join(MARKERS), line)
    return found.group(1) if found else ""


def strings_in(node: ast.AST) -> list[str]:
    return [n.value for n in ast.walk(node)
            if isinstance(n, ast.Constant) and isinstance(n.value, str)]


def names_in(node: ast.AST) -> set[str]:
    out = set()
    for n in ast.walk(node):
        if isinstance(n, ast.Name):
            out.add(n.id)
        elif isinstance(n, ast.Attribute):
            out.add(n.attr)
    return out


def mentions_file(node: ast.AST) -> bool:
    return any(isinstance(n, ast.Name) and n.id == "__file__" for n in ast.walk(node))


def is_source_string(text: str) -> bool:
    return text in SOURCE_SEGMENTS or re.search(
        r"(?:^|/)(%s)/" % "|".join(SOURCE_SEGMENTS), text) is not None


def is_fixed_string(text: str) -> bool:
    return text in FIXED_SEGMENTS or re.search(
        r"(?:^|/)(%s)(/|$)" % "|".join(FIXED_SEGMENTS), text) is not None


class Finding:
    def __init__(self, module: str, line: int, rule: str, text: str, source: str):
        self.module, self.line, self.rule, self.text, self.source = module, line, rule, text, source

    def __str__(self) -> str:
        return "%s:%d: %s %s: %s" % (self.module, self.line, self.rule, self.text,
                                     self.source.strip()[:110])


class Module:
    """One module under tests/unit/, read once and judged on its tree."""

    def __init__(self, path: pathlib.Path):
        self.path = path
        self.name = path.stem
        self.lines = path.read_text(encoding="utf-8").splitlines()
        self.tree = ast.parse("\n".join(self.lines))
        self.parents: dict[ast.AST, ast.AST] = {}
        for parent in ast.walk(self.tree):
            for child in ast.iter_child_nodes(parent):
                self.parents[child] = parent
        self.tests = sum(1 for n in ast.walk(self.tree)
                         if isinstance(n, ast.FunctionDef) and n.name.startswith("test_"))
        self.findings: list[Finding] = []
        # names of paths: into the source trees, or fixed inside the tree
        self.source_paths: set[str] = set()
        self.fixed_paths: set[str] = set()
        # functions of this module that read a file, or scan a tree
        self.readers: set[str] = set()
        self.scanners: set[str] = set()
        # names bound to source text (or derived from it), or to a scan of a tree
        self.texts: set[str] = set()
        self.scans: set[str] = set()
        self.reads_ledger = False
        self._pass_paths()
        self.reads_ledger = self._ledger_read()
        self._pass_helpers()
        self._pass_flow()

    # -- reading the tree -------------------------------------------------

    def line_of(self, node: ast.AST) -> str:
        lineno = getattr(node, "lineno", 0)
        return self.lines[lineno - 1] if 0 < lineno <= len(self.lines) else ""

    def assigns(self) -> list[ast.Assign]:
        return [n for n in ast.walk(self.tree) if isinstance(n, ast.Assign)]

    def _pass_paths(self) -> None:
        """ROOT is where __file__ says - in this module, or in the helper it
        imports the name from (a module that takes `ROOT` from `_c_suite` reads
        the same tree as one that computes it)."""
        roots = {"__file__"}
        for node in ast.walk(self.tree):
            if isinstance(node, ast.ImportFrom):
                for alias in node.names:
                    if alias.name in ("ROOT", "REPO"):
                        roots.add(alias.asname or alias.name)
        assigns = self.assigns()
        for _ in range(3):  # ROOT = parents[2] of __file__; REPO = ROOT; ...
            for node in assigns:
                target = node.targets[0]
                value = node.value
                if isinstance(target, ast.Name) and not isinstance(value, (ast.List, ast.Dict, ast.Set)):
                    if (names_in(value) & roots) or mentions_file(value):
                        roots.add(target.id)
        self.roots = roots
        for node in assigns:
            target, value = node.targets[0], node.value
            if not isinstance(target, ast.Name) or isinstance(value, (ast.List, ast.Dict, ast.Set)):
                continue
            if not ((names_in(value) & roots) or mentions_file(value)):
                continue
            texts = strings_in(value)
            if any(is_source_string(s) for s in texts):
                self.source_paths.add(target.id)
            if any(is_fixed_string(s) for s in texts):
                self.fixed_paths.add(target.id)

    def _ledger_read(self) -> bool:
        """A document or a ledger *of this tree*: the path hangs off a root.

        A fixture named flash-state.tsv under a temp directory is not a join;
        `<ROOT> / "VERSION"` is.
        """
        for node in ast.walk(self.tree):
            if not (isinstance(node, ast.Constant) and isinstance(node.value, str)):
                continue
            if node.value not in LEDGERS and not IN_DOCS.search(node.value):
                continue
            expr: ast.AST = node
            for _ in range(4):
                parent = self.parents.get(expr)
                if parent is None or isinstance(parent, (ast.stmt, ast.comprehension, ast.Lambda)):
                    break
                expr = parent
                if names_in(expr) & self.roots:
                    return True
        return False

    def _into_source(self, node: ast.AST) -> bool:
        if names_in(node) & self.source_paths:
            return True
        return ((names_in(node) & self.roots) or mentions_file(node)) \
            and any(is_source_string(s) for s in strings_in(node))

    def _into_fixed(self, node: ast.AST) -> bool:
        if names_in(node) & self.fixed_paths:
            return True
        return ((names_in(node) & self.roots) or mentions_file(node)) \
            and any(is_fixed_string(s) for s in strings_in(node))

    @staticmethod
    def _is_read(call: ast.Call) -> bool:
        func = call.func
        return (isinstance(func, ast.Attribute) and func.attr in READ_ATTRS) or \
            (isinstance(func, ast.Name) and func.id == "open")

    @staticmethod
    def _is_scan(call: ast.Call) -> bool:
        return isinstance(call.func, ast.Attribute) and call.func.attr in SCAN_ATTRS

    def _pass_helpers(self) -> None:
        for node in ast.walk(self.tree):
            if isinstance(node, ast.FunctionDef):
                calls = [n for n in ast.walk(node) if isinstance(n, ast.Call)]
                if any(self._is_read(c) for c in calls):
                    self.readers.add(node.name)
                if any(self._is_scan(c) for c in calls):
                    self.scanners.add(node.name)

    def _bind(self, target: ast.expr, kind: set[str]) -> None:
        if isinstance(target, ast.Name):
            kind.add(target.id)
        elif isinstance(target, ast.Attribute):
            kind.add(target.attr)
        elif isinstance(target, (ast.Tuple, ast.List)):
            for element in target.elts:
                self._bind(element, kind)

    def _pass_flow(self) -> None:
        for node in ast.walk(self.tree):
            if isinstance(node, ast.Assign):
                target, value = node.targets[0], node.value
                if isinstance(value, ast.Call):
                    func = value.func
                    helper = func.id if isinstance(func, ast.Name) else ""
                    refs = names_in(value)
                    if self._is_read(value) or helper in self.readers:
                        if self._into_source(value) or refs & self.texts:
                            self._bind(target, self.texts)
                            continue
                    if self._is_scan(value) or helper in self.scanners:
                        if self._into_source(value) or refs & (self.source_paths | self.scans):
                            self._bind(target, self.scans)
                            continue
                if names_in(value) & self.texts and not isinstance(value, ast.Constant):
                    self._bind(target, self.texts)
                elif names_in(value) & self.scans and not isinstance(value, ast.Constant):
                    self._bind(target, self.scans)
            elif isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) \
                    and node.func.attr in ("append", "extend") \
                    and isinstance(node.func.value, ast.Name):
                name = node.func.value.id
                if any(names_in(a) & self.texts for a in node.args) or name in self.texts:
                    self.texts.add(name)
                if any(names_in(a) & self.scans for a in node.args) or name in self.scans:
                    self.scans.add(name)
            elif isinstance(node, (ast.For, ast.comprehension)):
                if names_in(node.iter) & self.texts:
                    self._bind(node.target, self.texts)
                elif names_in(node.iter) & self.scans:
                    self._bind(node.target, self.scans)

    def holds_text(self, node: ast.AST) -> bool:
        return bool(names_in(node) & self.texts) or self._into_source(node)

    def holds_scan(self, node: ast.AST) -> bool:
        return bool(names_in(node) & self.scans)

    def gated(self, node: ast.AST) -> bool:
        """Inside an `if` that names LG_TEST_EVIDENCE: the write is the point."""
        seen = set()
        while node in self.parents and id(node) not in seen:
            seen.add(id(node))
            node = self.parents[node]
            if isinstance(node, ast.If) and "LG_TEST_EVIDENCE" in ast.unparse(node.test):
                return True
        return False

    # -- the rules ----------------------------------------------------------

    def flag(self, node: ast.AST, rule: str, text: str, allowed: str) -> None:
        if marker(self.line_of(node)) != allowed:
            self.findings.append(Finding(self.name, getattr(node, "lineno", 0), rule, text, self.line_of(node)))

    def judge(self, tier: str) -> None:
        for node in ast.walk(self.tree):
            if isinstance(node, ast.Call):
                self._judge_assert(node, tier)
                self._judge_write(node)
        for number, line in enumerate(self.lines, 1):
            if WINDOWS_BRANCH.search(line):  # Windows is not a venue; name the need instead
                self.findings.append(Finding(self.name, number, "win", "a Windows-only branch", line))

    def _judge_assert(self, call: ast.Call, tier: str) -> None:
        func = call.func
        attr = func.attr if isinstance(func, ast.Attribute) else ""
        args = call.args
        if attr in HAYSTACK_ASSERTS and len(args) >= 2 and self.holds_text(args[1]):
            absence = attr in ("assertNotIn", "assertNotRegex")
            self.flag(call, "R2 absence-pin" if absence else "R1 text-pin",
                      "%s(..., <%s>)" % (attr, ast.unparse(args[1])[:50]),
                      "invariant" if absence else "text-ok")
        elif attr in ("assertEqual", "assertListEqual", "assertCountEqual") and len(args) >= 2:
            left, right = args[0], args[1]
            empty = [a for a in (left, right) if isinstance(a, ast.List) and not a.elts]
            other = right if empty and empty[0] is left else left if empty else None
            if other is not None and self.holds_scan(other):
                self.flag(call, "R2 absence-pin", "assertEqual(%s, [])" % ast.unparse(other)[:50],
                          "invariant")
                return
            held = left if self.holds_text(left) else right if self.holds_text(right) else None
            if held is not None:
                literal = right if held is left else left
                if isinstance(literal, (ast.List, ast.Tuple, ast.Set)) or (
                        isinstance(literal, ast.Constant) and isinstance(literal.value, str)):
                    self.flag(call, "R1 text-pin", "assertEqual(<literal>, <%s>)"
                              % ast.unparse(held)[:50], "text-ok")
            if any(isinstance(a, ast.Call) and isinstance(a.func, ast.Name) and a.func.id == "len"
                   and a.args and self.holds_scan(a.args[0]) for a in (left, right)):
                self.flag(call, "R2 absence-pin", "a scan judged empty", "invariant")
        elif attr in ("assertLess", "assertLessEqual", "assertGreater", "assertGreaterEqual") \
                and tier in ("loop", "gate"):
            words = [w for a in args for w in strings_in(a) + sorted(names_in(a))]
            if any(CLOCK_WORDS.search(w) for w in words):
                self.flag(call, "R3 clock-assert", "%s(... <clock> ...)" % attr, "clock-ok")
        elif attr == "sleep" and args and isinstance(args[0], ast.Constant) \
                and isinstance(args[0].value, (int, float)) and args[0].value > 1.0 \
                and tier in ("loop", "gate"):
            self.flag(call, "R3 sleep>1s", "sleep(%g) in the %s tier" % (args[0].value, tier),
                      "clock-ok")

    def _judge_write(self, call: ast.Call) -> None:
        func = call.func
        attr = func.attr if isinstance(func, ast.Attribute) else ""
        if isinstance(func, ast.Name) and func.id == "open":
            mode = "".join(str(kw.value.value) for kw in call.keywords if kw.arg == "mode"
                           and isinstance(kw.value, ast.Constant))
            mode += "".join(str(a.value) for a in call.args[1:] if isinstance(a, ast.Constant))
            writes = any(ch in mode for ch in "wa+x")
            target = call.args[0] if call.args else call
        elif attr in WRITE_ATTRS and isinstance(func, ast.Attribute):
            writes = True
            target = func.value
        else:
            return
        if writes and self._into_fixed(target) and not self.gated(call):
            self.flag(call, "R7 write-in-tree", "%s(<fixed path>)" % (attr or "open"), "evidence-ok")


def _marks_from_ast(path: pathlib.Path) -> set[str]:
    """Extract pytest.mark.<name> names from a module-level pytestmark assignment."""
    try:
        tree = ast.parse(path.read_text(encoding="utf-8"), str(path))
    except (SyntaxError, ValueError, OSError):
        return set()
    names: set[str] = set()
    for node in tree.body:
        if not isinstance(node, ast.Assign):
            continue
        if not any(isinstance(t, ast.Name) and t.id == "pytestmark" for t in node.targets):
            continue
        items = node.value.elts if isinstance(node.value, (ast.List, ast.Tuple)) else [node.value]
        for item in items:
            if isinstance(item, ast.Call):
                item = item.func
            if (isinstance(item, ast.Attribute)
                    and isinstance(item.value, ast.Attribute)
                    and isinstance(item.value.value, ast.Name)
                    and item.value.value.id == "pytest"
                    and item.value.attr == "mark"):
                names.add(item.attr)
    return names


def ledger(root: pathlib.Path) -> dict[str, tuple[str, str]]:
    """module -> (tier, scope), derived from declarative pytestmark markers."""
    rows: dict[str, tuple[str, str]] = {}
    unit_dir = root / "tests" / "unit"
    if not unit_dir.is_dir():
        return rows
    for path in sorted(unit_dir.glob("test_*.py")):
        marks = _marks_from_ast(path)
        tier = "nightly" if "nightly" in marks else ("gate" if "gate" in marks else "loop")
        scope = "docs" if "docs" in marks else "-"
        rows[path.stem] = (tier, scope)
    return rows


def audit(root: pathlib.Path, ledger_rows: dict[str, tuple[str, str]] | None = None
          ) -> tuple[list[Finding], list[tuple], dict[str, int]]:
    ledger_rows = ledger(root) if ledger_rows is None else ledger_rows
    findings: list[Finding] = []
    table: list[tuple] = []
    total: dict[str, int] = {rule: 0 for rule in RULES}
    for path in sorted((root / "tests" / "unit").glob("*.py")):
        if path.name == "__init__.py":
            continue
        tier, scope = ledger_rows.get(path.stem, ("loop", "-"))  # a helper is judged strictly
        try:
            module = Module(path)
        except (SyntaxError, ValueError, OSError) as exc:
            findings.append(Finding(path.stem, 0, "???", "cannot be read: %s" % exc, ""))
            continue
        module.judge(tier)
        if module.reads_ledger and "docs" not in scope.split(","):
            module.findings.append(Finding(
                module.name, 0, "R5 ledger-read",
                "reads a document or a ledger; add pytestmark = pytest.mark.docs", ""))
        for finding in module.findings:
            total[finding.rule.split()[0]] += 1
        findings.extend(module.findings)
        table.append((module.name, tier, module.tests,
                      [sum(1 for f in module.findings if f.rule.startswith(r))
                       for r in ("R1", "R2", "R3", "R7")]))
    return findings, table, total


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--report", action="store_true",
                    help="say what there is, but do not fail")
    ap.add_argument("--audit", action="store_true",
                    help="print the findings and the per-module audit table")
    ap.add_argument("--root", default=str(ROOT))
    args = ap.parse_args(argv)
    root = pathlib.Path(args.root).resolve()
    findings, table, total = audit(root)

    # A finding is printed when it fails the gate, or when a person asks.
    if findings and (not args.report or args.audit):
        for finding in findings:
            print("testlint: %s" % finding)
        print("")
    if args.audit:
        print("testlint: audit - module, tier, tests, findings R1 R2 R3 R7")
        for name, tier, tests, counts in table:
            print("  %-30s %-8s %4d  %2d %2d %2d %2d" % (name, tier, tests, *counts))
        print("  modules %d, tests %d" % (len(table), sum(t[2] for t in table)))
    kinds = ", ".join("%s %d" % (rule, count) for rule, count in total.items() if count) or "no findings"
    if findings and not args.report:
        print("testlint: FAIL (%d findings: %s)" % (len(findings), kinds))
        return 1
    if findings:
        print("testlint: REPORT (%d findings: %s) - --audit for the table" % (len(findings), kinds))
        return 0
    print("testlint: OK (no findings)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
