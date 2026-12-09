#!/usr/bin/env python3
"""Unit tests for tools/check/webcheck.py (the GUI bundle gate).

Five methods, one per shape of the gate's judgement, each carrying every
refusal that shape has as a subTest case so a failure names what broke:

  * a good bundle passes - alone, and with a complete locale layer;
  * the view contract - a page mounts once and updates in place, starts no
    timer and touches no browser storage, and the shell owns exactly one
    poll and never reloads;
  * the asset rules - what the bundle may serve, reference and build DOM
    from, the per-file budget, and the modules the shell imports;
  * the locale layer - one file per language registered once, the catalogs
    in step, every key defined and used, text only in the catalog that owns
    it, and a plural variant one language need not declare;
  * the committed bundle passes its own gate - the join this file exists
    for, judged on the finding list the gate returned (a value), not on the
    bundle's text.

Every venue is built under mkdtemp from the fixtures below; the last method
is the one read of the real tree.
"""
from __future__ import annotations

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))


def load_module():
    spec = importlib.util.spec_from_file_location("v5_webcheck", ROOT / "tools" / "check" / "webcheck.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


GOOD_APP = 'import p from "./pages/overview.js";\nsetInterval(() => {}, 1000);\n'
GOOD_PAGE = "export default { mount: () => null, update: () => null };\n"
GOOD_INDEX = '<!doctype html><script type="module" src="/app.js"></script>\n'
GOOD_BUNDLE = {"index.html": GOOD_INDEX, "app.js": GOOD_APP, "pages/overview.js": GOOD_PAGE}

INDEX_JS = """export const LANGS = [
  { code: "en", name: "English", load: () => import("./en.js") },
  { code: "zh-Hans", name: "\\u7b80\\u4f53\\u4e2d\\u6587", load: () => import("./zh-Hans.js") },
];
"""

GOOD_EN = 'export const strings = {\n  "a.b": "the label",\n  "a.n": "{n} rows",\n};\n'
GOOD_ZH = 'export const strings = {\n  "a.b": "\u6807\u7b7e",\n  "a.n": "{n} \u884c",\n};\n'
GOOD_LOCALE_PAGE = GOOD_PAGE + 'const t = (k) => k;\nt("a.b");\nt("a.n", { n: 1 });\n'
GOOD_LOCALE_BUNDLE = dict(GOOD_BUNDLE, **{
    "pages/overview.js": GOOD_LOCALE_PAGE,
    "i18n/index.js": INDEX_JS,
    "i18n/en.js": GOOD_EN,
    "i18n/zh-Hans.js": GOOD_ZH,
})

COMMITTED_BUNDLE = ROOT / "rootfs" / "usr" / "share" / "v5web"


def write_files(root: Path, files: dict) -> None:
    """Write each relative path under root; bytes go in as bytes, and None
    removes a file the fixture holds."""
    for rel, body in files.items():
        path = root / rel
        if body is None:
            path.unlink()
            continue
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(body, bytes):
            path.write_bytes(body)
        else:
            path.write_text(body, encoding="utf-8")


class BundleVenue:
    """A fresh copy of the subclass's fixture under mkdtemp, one per case."""

    FIXTURE: dict = {}

    def setUp(self) -> None:
        self.mod = load_module()

    def venue(self, changes: dict | None = None) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        write_files(root, self.FIXTURE)
        write_files(root, changes or {})
        return root


class BundleTests(BundleVenue, unittest.TestCase):
    """The bundle gate: what the shell and its pages may contain."""
    FIXTURE = GOOD_BUNDLE

    def test_a_good_bundle_passes(self) -> None:
        with self.subTest(case="a bundle with no locale layer"):
            self.assertEqual(self.mod.check(self.venue()), [])
        with self.subTest(case="a bundle with a complete locale layer"):
            self.assertEqual(self.mod.check(self.venue(GOOD_LOCALE_BUNDLE)), [])

    def test_the_view_contract_is_judged(self) -> None:
        cases = (
            ("a page without mount()",
             {"pages/overview.js": "export default { update() {} };\n"}, "no mount()"),
            ("a page without update()",
             {"pages/overview.js": "export default { mount() { return {}; } };\n"}, "no update()"),
            ("a page that starts its own timer",
             {"pages/overview.js": GOOD_PAGE + "setInterval(() => {}, 500);\n"}, "owns the clock"),
            ("a page that touches browser storage",
             {"pages/overview.js": GOOD_PAGE + 'sessionStorage.setItem("x", "1");\n'}, "state.js is"),
            ("a shell with a second poll",
             {"app.js": GOOD_APP + "setInterval(() => {}, 1000);\n"}, "exactly one poll"),
            ("a shell that reloads the page",
             {"app.js": GOOD_APP + "location.reload();\n"}, "location.reload"),
        )
        for case, changes, expected in cases:
            with self.subTest(case=case):
                errors = self.mod.check(self.venue(changes))
                self.assertTrue(any(expected in e for e in errors), errors)

    def test_the_asset_rules_are_judged(self) -> None:
        cases = (
            ("an asset the box does not serve",
             {"icon.png": b"\x89PNG"}, "not served"),
            ("a reference to the network",
             {"app.js": GOOD_APP + 'const x = "https://cdn.example/x.js";\n'}, "https://"),
            ("DOM built from a string",
             {"pages/overview.js": GOOD_PAGE + "el.innerHTML = data;\n"}, "innerHTML"),
            ("code run from a string",
             {"pages/overview.js": GOOD_PAGE + "eval(code);\n"}, "eval("),
            ("an inline script",
             {"index.html": "<!doctype html><script>alert(1)</script>\n"}, "inline <script>"),
            ("an import of a module that is not there",
             {"app.js": GOOD_APP + 'import x from "./pages/gone.js";\n'}, "missing module"),
            ("a page nothing imports",
             {"pages/orphan.js": GOOD_PAGE}, "dead asset"),
            ("a page past the per-file budget",
             {"pages/big.js": "a" * (self.mod.FILE_MAX + 1)}, "budget"),
        )
        for case, changes, expected in cases:
            with self.subTest(case=case):
                errors = self.mod.check(self.venue(changes))
                self.assertTrue(any(expected in e for e in errors), errors)

    def test_the_committed_bundle_passes_its_own_gate(self) -> None:
        findings = self.mod.check(COMMITTED_BUNDLE)
        self.assertEqual(findings, [], "the committed bundle fails its own gate: %s" % (findings,))


class LocaleTests(BundleVenue, unittest.TestCase):
    """The locale layer: one file per language, registered once, in step."""
    FIXTURE = GOOD_LOCALE_BUNDLE

    def test_the_locale_layer_is_judged(self) -> None:
        cases = (
            ("a key one catalog lacks",
             {"i18n/zh-Hans.js": 'export const strings = {\n  "a.b": "x",\n};\n'},
             "1 key(s) missing"),
            ("a key en.js does not have",
             {"i18n/zh-Hans.js": GOOD_ZH.replace('};', '  "a.extra": "y",\n};')},
             "does not have"),
            ("a placeholder renamed",
             {"i18n/zh-Hans.js": GOOD_ZH.replace("{n} ", "{m} ")}, "spells"),
            ("a duplicate key",
             {"i18n/en.js": GOOD_EN.replace('};', '  "a.b": "again",\n};')}, "duplicate key"),
            ("a catalog that is missing",
             {"i18n/zh-Hans.js": None}, "does not exist"),
            ("a catalog nothing registers",
             {"i18n/fr.js": 'export const strings = {\n  "a.b": "x",\n};\n'},
             "not registered in LANGS"),
            ("a registry entry loading another file",
             {"i18n/index.js": INDEX_JS.replace('import("./zh-Hans.js")', 'import("./en.js")')},
             "must load zh-Hans.js"),
            ("a key nothing uses",
             {"i18n/en.js": GOOD_EN.replace('};', '  "a.unused": "x",\n};'),
              "i18n/zh-Hans.js": GOOD_ZH.replace('};', '  "a.unused": "x",\n};')},
             "referenced nowhere"),
            ("a key the bundle asks for that no catalog has",
             {"pages/overview.js": GOOD_LOCALE_PAGE + 't("a.gone");\n'}, "a.gone"),
            ("CJK outside the Chinese catalog",
             {"pages/overview.js": GOOD_LOCALE_PAGE + 'const x = "\u6807\u7b7e";\n'}, "CJK"),
            ("other non-ASCII outside the catalogs",
             {"pages/overview.js": GOOD_LOCALE_PAGE + 'const x = "caf\u00e9";\n'}, "non-ASCII"),
        )
        for case, changes, expected in cases:
            with self.subTest(case=case):
                errors = self.mod.check(self.venue(changes))
                self.assertTrue(any(expected in e for e in errors), errors)
        with self.subTest(case="a plural variant only one language declares"):
            errors = self.mod.check(self.venue(
                {"i18n/en.js": GOOD_EN.replace('};', '  "a.n_one": "{n} row",\n};')}))
            self.assertEqual(errors, [], errors)


if __name__ == "__main__":
    unittest.main()
