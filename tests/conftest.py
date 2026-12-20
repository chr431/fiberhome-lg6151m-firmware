"""Shared pytest configuration and anti-silent-skip enforcement.

Replaces the central tests/TESTS.tsv ledger and tools/check/unit_run.py engine
with declarative per-module pytest markers:

  pytest.mark.docs          - couples a document or ledger to the tree
  pytest.mark.gate          - slower gate-tier check (long replay / release e2e)
  pytest.mark.nightly       - requires local _local/ artifacts absent on CI
  pytest.mark.needs(*names) - venue capabilities from tools/check/_common.py NEEDS

Any test that skips while the current venue satisfies all of its declared needs
(or when no needs marker is declared) is turned into a failure report right in
pytest_runtest_makereport so both serial (`-n 0`) and pytest-xdist (`-n auto`)
runs fail loudly with the exact offending nodeid.
"""

from __future__ import annotations

import pathlib
import sys

import pytest

ROOT = pathlib.Path(__file__).resolve().parent.parent
CHECK_DIR = str(ROOT / "tools" / "check")
if CHECK_DIR not in sys.path:
    sys.path.insert(0, CHECK_DIR)

from _common import NEEDS, venue_needs  # noqa: E402

_ITEM_NEEDS_KEY = pytest.StashKey[dict[str, tuple[str, ...]]]()
_VENUE_NEEDS_KEY = pytest.StashKey[dict[str, bool] | None]()


def _declared_needs(item: pytest.Item) -> tuple[str, ...]:
    names: list[str] = []
    for marker in item.iter_markers(name="needs"):
        for arg in marker.args:
            if arg not in NEEDS:
                raise pytest.UsageError(
                    f"{item.nodeid}: unknown need {arg!r} "
                    f"(vocabulary: {', '.join(NEEDS)})"
                )
            if arg not in names:
                names.append(arg)
    return tuple(names)


def pytest_configure(config: pytest.Config) -> None:
    config.stash[_ITEM_NEEDS_KEY] = {}
    config.stash[_VENUE_NEEDS_KEY] = None


def pytest_collection_modifyitems(config: pytest.Config, items: list[pytest.Item]) -> None:
    item_needs = config.stash[_ITEM_NEEDS_KEY]
    for item in items:
        item_needs[item.nodeid] = _declared_needs(item)


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item: pytest.Item, call: pytest.CallInfo[None]):
    outcome = yield
    report = outcome.get_result()
    if report.when not in ("setup", "call") or not report.skipped:
        return
    if hasattr(report, "wasxfail"):
        return
    have = item.config.stash[_VENUE_NEEDS_KEY]
    if have is None:
        have = venue_needs(pathlib.Path(str(item.config.rootpath)))
        item.config.stash[_VENUE_NEEDS_KEY] = have
    declared = item.config.stash[_ITEM_NEEDS_KEY].get(item.nodeid, ())
    if all(have.get(n) for n in declared):
        loc_file, loc_line, _ = item.location
        report.outcome = "failed"
        report.longrepr = (
            str(loc_file),
            (loc_line + 1) if loc_line is not None else 0,
            f"Undeclared skip: {item.nodeid} skipped while the venue meets every "
            "need it names; declare pytest.mark.needs(...) or make it run",
        )
