#!/usr/bin/env python3
"""Gate the gateway GUI's static bundle.

The bundle runs in an operator's browser on the LAN, against a box that is a
router: it may not reach the network for anything, it may not build DOM from a
string (every value it renders - a log line, an SSID, a hostname - is untrusted
input from a device or from a client), and it must fit the image budget. Those
three rules are mechanical, so they are a gate and not a review habit.

The locale layer adds four more, for the same reason: one file per language,
registered once; the catalogs carry the same keys and the same placeholders;
every key the bundle asks for exists; and no language's text hides outside the
catalog that owns it. Adding a language is then two edits, and forgetting one
of them is a red gate rather than a raw identifier on an operator's screen.

Where the numbers come from: docs/reference/gui-plane.md (the locale
contract), docs/archive/adr/0026-gui-plane.md (no external assets, textContent-only
rendering), and docs/archive/adr/0057-gui-primer-design-system.md (384 KiB bundle
ceiling for the Primer shell, dual-theme tokens, and primitives).
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

# These checkers run as scripts, are imported by host tests, and are loaded
# by path from rootfs_release.py; the shim keeps from _common working in
# all three.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT
DEFAULT_WEB = ROOT / "rootfs" / "usr" / "share" / "v5web"

ALLOWED_EXT = {".html", ".js", ".css", ".svg", ".json", ".txt"}
TOTAL_MAX = 384 * 1024
FILE_MAX = 128 * 1024

# (needle, why)
BANNED = (
    ("innerHTML", "HTML from a string turns device data into markup"),
    ("insertAdjacentHTML", "HTML from a string turns device data into markup"),
    ("outerHTML", "HTML from a string turns device data into markup"),
    ("document.write", "document.write cannot be reviewed or reversed"),
    ("eval(", "eval has no place in a bundle that renders device facts"),
    ("new Function", "code from a string is unreviewable"),
    ("javascript:", "a javascript: URL is inline script by another name"),
    ("http://", "the bundle must not reference the network"),
    ("https://", "the bundle must not reference the network"),
    ("//cdn", "no CDN: the box serves its own assets or nothing"),
    ("@import", "CSS imports hide a second request"),
    ("url(http", "CSS url() must not reach the network"),
)

SCRIPT_TAG = re.compile(r"<script\b([^>]*)>", re.IGNORECASE)
MODULE_SRC = re.compile(r'src="([^"]+)"')
IMPORT_JS = re.compile(r'from\s+"(\./[^"]+)"')

# The view contract (2026-11-19). A page is mounted once and then updated in
# place; the shell owns the clock. The three rules below are the mechanical part
# of that contract - the part a review should not have to remember.
PAGE_LIFECYCLE = (("mount", re.compile(r"\bmount\s*[(:]")),
                  ("update", re.compile(r"\bupdate\s*[(:]")))
PAGE_TIMER = re.compile(r"\bset(Interval|Timeout)\s*\(")
STORAGE = re.compile(r"\b(sessionStorage|localStorage)\b")

# The locale contract (2026-11-20). One registry in i18n/index.js, one flat
# catalog per language, no visible text anywhere else.
I18N = "i18n"
REGISTRY = re.compile(
    r'\{\s*code:\s*"([A-Za-z0-9-]+)"\s*,\s*name:\s*"((?:[^"\\]|\\.)*)"\s*,'
    r'\s*load:\s*\(\)\s*=>\s*import\("\./([^"]+)"\)\s*\}')
CATALOG_ENTRY = re.compile(r'^\s*"([^"]+)":\s*"((?:[^"\\]|\\.)*)",?\s*$', re.MULTILINE)
DYNAMIC_IMPORT = re.compile(r'import\("(\./[^"]+)"\)')
KEY_CALL = re.compile(r'\bt\(\s*"([A-Za-z0-9_.]+)"')
WORD_CALL = re.compile(r'\bword\(\s*"([A-Za-z0-9_]+)"')
PAGE_TITLE = re.compile(r'title:\s*"([A-Za-z0-9_.]+)"')
MARKUP_KEY = re.compile(r'data-i18n(?:-title|-label)?="([A-Za-z0-9_.]+)"')
STRING_LITERAL = re.compile(r'"([A-Za-z0-9_][A-Za-z0-9_.]*)"')
PLACEHOLDER = re.compile(r"\{(\w+)\}")
CJK = re.compile(r"[\u3000-\u303f\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff\uff00-\uffef]")


def files(root: Path) -> list[Path]:
    return sorted(p for p in root.rglob("*") if p.is_file())


def _catalog(path: Path) -> tuple[dict[str, str], list[str]]:
    """Read one catalog as data. It is a flat map of string -> string; nothing
    in the gate executes a bundle file."""
    order = [m.group(1) for m in CATALOG_ENTRY.finditer(path.read_text(encoding="utf-8"))]
    pairs = [(m.group(1), m.group(2)) for m in CATALOG_ENTRY.finditer(path.read_text(encoding="utf-8"))]
    return dict(pairs), order


def _dupes(order: list[str]) -> list[str]:
    seen, out = set(), set()
    for key in order:
        if key in seen:
            out.add(key)
        seen.add(key)
    return sorted(out)


def _placeholders(text: str) -> set[str]:
    return set(PLACEHOLDER.findall(text))


def i18n_rules(root: Path, listing: list[Path]) -> tuple[list[str], str]:
    """The locale layer. Returns (errors, one-line summary)."""
    errors: list[str] = []
    idir = root / I18N
    index = idir / "index.js"
    ref = idir / "en.js"
    summary = "no locale layer"
    if not ref.is_file():
        return errors, summary

    base, order = _catalog(ref)
    summary = f"{len(base)} keys"
    for key in _dupes(order):
        errors.append(f"i18n/en.js: duplicate key {key!r}")

    registered: list[tuple[str, str]] = []
    if not index.is_file():
        errors.append("i18n/index.js is missing - the locale layer has no registry")
    else:
        for match in REGISTRY.finditer(index.read_text(encoding="utf-8")):
            registered.append((match.group(1), match.group(3)))
        if not registered:
            errors.append("i18n/index.js: LANGS lists no language")
        if "en" not in [code for code, _ in registered]:
            errors.append("i18n/index.js: LANGS has no 'en' - it is the fallback catalog")
        wanted = [Path(target).name for _, target in registered]
        for code, target in registered:
            if Path(target).name != code + ".js":
                errors.append(f"i18n/index.js: LANGS entry {code!r} must load {code}.js, not {target!r}")
            if not (idir / target).is_file():
                errors.append(f"i18n/index.js: LANGS entry {code!r} imports {target!r}, which does not exist")
        for path in sorted(idir.glob("*.js")):
            if path.name != "index.js" and path.name not in wanted:
                errors.append(f"i18n/{path.name}: not registered in LANGS - a language nobody can pick")
            if path.name in wanted and path.name != "en.js":
                other, order_other = _catalog(path)
                code = path.stem
                for key in _dupes(order_other):
                    errors.append(f"i18n/{path.name}: duplicate key {key!r}")
                # A language that does not inflect simply does not declare the
                # "<key>_one" variant; that is not a missing key.
                missing = sorted(k for k in set(base) - set(other) if not k.endswith("_one"))
                extra = sorted(k for k in set(other) - set(base) if not k.endswith("_one"))
                if missing:
                    errors.append(
                        f"i18n/{path.name}: {len(missing)} key(s) missing, e.g. {', '.join(missing[:6])}")
                if extra:
                    errors.append(
                        f"i18n/{path.name}: {len(extra)} key(s) en.js does not have, e.g. {', '.join(extra[:6])}")
                for key in sorted(set(base) & set(other)):
                    if _placeholders(base[key]) != _placeholders(other[key]):
                        errors.append(
                            f"i18n/{path.name}: {key} spells {sorted(_placeholders(other[key]))}, "
                            f"en.js spells {sorted(_placeholders(base[key]))}")
                summary += f", {code} {len(other)}"

    for key in sorted(base):
        if key.endswith("_one") and key[:-4] not in base:
            errors.append(f"i18n/en.js: {key!r} is a plural variant of a key that does not exist")

    # What the bundle actually asks for. A key reached through a variable (a
    # page's title, a table's header list) still appears as a literal in the
    # file that uses it, so "referenced nowhere" means exactly that.
    used: set[str] = set()
    for path in listing:
        if path.suffix not in ALLOWED_EXT:
            continue
        # The layer itself uses keys (age.*, app.title); a catalog never does.
        if idir in path.parents and path.name != "index.js":
            continue
        rel = path.relative_to(root)
        text = path.read_text(encoding="utf-8")
        for literal in STRING_LITERAL.findall(text):
            if literal in base:
                used.add(literal)
            # err.<code> is reached by the code the server sent, so the code
            # string itself is the reference.
            if "err." + literal in base:
                used.add("err." + literal)
        for prefix in WORD_CALL.findall(text):
            hits = [k for k in base if k.startswith(prefix + ".")]
            if not hits:
                errors.append(f"{rel}: word({prefix!r}) has no {prefix}.* key in i18n/en.js")
            used.update(hits)
        for key in KEY_CALL.findall(text) + MARKUP_KEY.findall(text) + PAGE_TITLE.findall(text):
            if key not in base:
                errors.append(f"{rel}: asks for {key!r}, which i18n/en.js does not define")
    for key in sorted(used):
        if key + "_one" in base:
            used.add(key + "_one")
    for key in sorted(set(base) - used):
        errors.append(f"i18n/en.js: {key!r} is referenced nowhere in the bundle")

    # Text lives in a catalog: not a stray character in a page, not a Chinese
    # sentence in the English file.
    for path in listing:
        if path.suffix not in ALLOWED_EXT:
            continue
        rel = path.relative_to(root)
        inside = idir in path.parents
        text = path.read_text(encoding="utf-8")
        if not inside and any(ord(ch) > 127 for ch in text):
            errors.append(f"{rel}: non-ASCII text outside i18n/ - visible text belongs in a catalog")
        if CJK.search(text) and not (inside and path.name.startswith("zh")):
            errors.append(f"{rel}: CJK text outside i18n/zh-*.js")

    if index.is_file():
        for target in DYNAMIC_IMPORT.findall(index.read_text(encoding="utf-8")):
            if not (idir / target).is_file():
                errors.append(f"i18n/index.js: import({target!r}) does not exist")
    return errors, summary


def check(root: Path) -> list[str]:
    errors: list[str] = []
    if not root.is_dir():
        return [f"{root}: no document root"]
    total = 0
    listing = files(root)
    if not listing:
        return [f"{root}: empty bundle"]
    for path in listing:
        rel = path.relative_to(root)
        size = path.stat().st_size
        total += size
        if path.suffix.lower() not in ALLOWED_EXT:
            errors.append(f"{rel}: extension {path.suffix!r} is not served")
            continue
        if size > FILE_MAX:
            errors.append(f"{rel}: {size} B exceeds the {FILE_MAX} B per-file budget")
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            errors.append(f"{rel}: not UTF-8 text (the bundle ships text only)")
            continue
        for needle, why in BANNED:
            if needle in text:
                errors.append(f"{rel}: contains {needle!r} - {why}")
        if path.suffix == ".html":
            for match in SCRIPT_TAG.finditer(text):
                attrs = match.group(1)
                if "src=" not in attrs:
                    errors.append(f"{rel}: inline <script> (the CSP forbids it)")
                if "type=\"module\"" not in attrs:
                    errors.append(f"{rel}: script without type=module")
            if "style=" in text:
                errors.append(f"{rel}: inline style attribute (the CSP forbids it)")
    if total > TOTAL_MAX:
        errors.append(f"bundle is {total} B, over the {TOTAL_MAX} B budget")

    index = root / "index.html"
    app = root / "app.js"
    if not index.is_file():
        errors.append("index.html is missing")
    if not app.is_file():
        errors.append("app.js is missing")
    if app.is_file():
        for rel in IMPORT_JS.findall(app.read_text(encoding="utf-8")):
            target = (root / rel).resolve()
            if root.resolve() not in target.parents and target != root.resolve():
                errors.append(f"app.js imports outside the bundle: {rel}")
            elif not target.is_file():
                errors.append(f"app.js imports a missing module: {rel}")
    pages = root / "pages"
    if pages.is_dir():
        referenced = set()
        if app.is_file():
            for rel in IMPORT_JS.findall(app.read_text(encoding="utf-8")):
                referenced.add(Path(rel).name)
        for page in sorted(pages.glob("*.js")):
            if page.name not in referenced:
                errors.append(f"pages/{page.name}: not imported by app.js (dead asset)")
            text = page.read_text(encoding="utf-8")
            for name, pattern in PAGE_LIFECYCLE:
                if not pattern.search(text):
                    errors.append(
                        f"pages/{page.name}: no {name}() - a page mounts once and updates in "
                        f"place (docs/reference/gui-plane.md)")
            if PAGE_TIMER.search(text):
                errors.append(
                    f"pages/{page.name}: a page starts its own timer; the shell owns the "
                    f"clock, so a page only reacts to update()")
    # State lives in one module: a page that writes the browser's storage would
    # be a second, invisible place for a setting to hide.
    for path in listing:
        if path.suffix != ".js" or path.name == "state.js":
            continue
        if STORAGE.search(path.read_text(encoding="utf-8")):
            errors.append(
                f"{path.relative_to(root)}: touches sessionStorage/localStorage; state.js is "
                f"the one owner of the page's memory")
    if app.is_file():
        text = app.read_text(encoding="utf-8")
        timers = len(re.findall(r"\bsetInterval\s*\(", text))
        if timers != 1:
            errors.append(
                f"app.js: {timers} setInterval() calls; the shell owns exactly one poll")
        if "location.reload" in text:
            errors.append("app.js: location.reload() throws the page's state away")
    extra, _summary = i18n_rules(root, listing)
    errors.extend(extra)
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=Path, default=DEFAULT_WEB,
                    help="bundle directory (default rootfs/usr/share/v5web)")
    args = ap.parse_args()
    root = args.root.resolve()
    errors = check(root)
    if errors:
        for err in errors:
            print("webcheck: " + err, file=sys.stderr)
        return 1
    listing = files(root)
    total = sum(p.stat().st_size for p in listing)
    _extra, summary = i18n_rules(root, listing)
    print(f"webcheck: {len(listing)} files, {total} B (budget {TOTAL_MAX} B); locales: {summary}")
    return 0


if __name__ == "__main__":
    sys.exit(main())