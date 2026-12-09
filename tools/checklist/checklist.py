#!/usr/bin/env python3
"""Build the V5 capability checklist: interactive HTML, dashboard PNG, gate check.

The checklist has two halves and keeps each fact in one place:

* the capability set is the frozen inventory in
  docs/reference/V5_PARITY_MATRIX.md (1..72 since the alpha.7 freeze, plus
  the ADR-0024 extension rows 73/74 added 2026-11-18 and the ADR-0051
  extension row 75 added 2026-12-03) - this tool parses it and refuses to
  run if the row set is not exactly 1..75, so an item cannot silently
  disappear;
* the live state is docs/reference/checklist-state.tsv - one row per capability
  with a state, the evidence that justifies it, and a note;
* the counts two prose files quote (AGENTS section 3 and the snapshot's
  Capability status bullet) are checked against the computed ones, because a
  quoted figure is a second copy of a fact and nothing else in this repository
  would notice it aging (2026-11-18: the snapshot said 37 of 72, the checklist
  said 39);
* the beta gate is the charter's (section 5.1, 2026-12-03): beta opens when
  every must row outside the matrix's measurement table is done, and the rows
  in that table are finished during beta - `check` and `summary` print both
  groups.

Outputs are derived views and go to out/checklist/ (gitignored).

usage:
  python3 tools/checklist/checklist.py check
  python3 tools/checklist/checklist.py build
  python3 tools/checklist/checklist.py png
  python3 tools/checklist/checklist.py summary
  python3 tools/checklist/checklist.py all
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import re
import sys
from pathlib import Path

# The checklist joins the same repository, the same table reader and the same
# ROOT as the other gates: a second parser for checklist-state.tsv is the drift
# the 2026-11-21 audit named (W7).
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "check"))
from _common import ROOT, read_tsv_rows  # noqa: E402

MATRIX = ROOT / "docs" / "reference" / "V5_PARITY_MATRIX.md"
STATE = ROOT / "docs" / "reference" / "checklist-state.tsv"
OUT = ROOT / "out" / "checklist"

# The state file is prose about the device, so it needs the freshness clock the
# documents already have: one date for the whole file, re-confirmed by hand.
REVIEW_RE = re.compile(r"^#\s*reviewed:\s*(\d{4}-\d{2}-\d{2})")
REVIEW_DAYS = 45

STATES = ("done", "partial", "todo", "blocked", "na")
STATE_COLORS = {
    "done": "#2f9e44",
    "partial": "#f08c00",
    "todo": "#868e96",
    "blocked": "#c92a2a",
    "na": "#ced4da",
}
CLASS_WEIGHTS = {"must": 1.0, "should": 0.5, "nice": 0.2}
AREAS = [
    (1, 5, "Boot"),
    (6, 9, "Kernel"),
    (10, 12, "Rootfs"),
    (13, 20, "Service plane"),
    (21, 33, "Network"),
    (34, 44, "WiFi"),
    (45, 55, "Modem"),
    (56, 57, "USB"),
    (58, 59, "Hardware"),
    (60, 60, "Time"),
    (61, 62, "Update"),
    (63, 65, "Security"),
    (66, 68, "GUI"),
    (69, 72, "Reliability and cutover"),
    (73, 74, "OpenWrt plane"),
    (75, 75, "Stock round trip"),
]


def area_of(row_id: int) -> str:
    for start, end, name in AREAS:
        if start <= row_id <= end:
            return name
    return "Other"


def parse_matrix(path: Path = MATRIX) -> list[dict]:
    rows: list[dict] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.startswith("|"):
            continue
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cells) != 9 or not cells[0].isdigit():
            continue
        rows.append(
            {
                "id": int(cells[0]),
                "feature": cells[1],
                "v4": cells[2],
                "target": cells[3],
                "klass": cells[4],
                "weight": cells[5],
                "test": cells[6],
                "evidence": cells[7],
                "exception": cells[8],
            }
        )
    ids = [r["id"] for r in rows]
    if ids != list(range(1, 76)):
        missing = sorted(set(range(1, 76)) - set(ids))
        dupes = sorted({i for i in ids if ids.count(i) > 1})
        raise SystemExit(
            "checklist: parity matrix is not the frozen 1..75 inventory (missing=%s, duplicates=%s)"
            % (missing, dupes)
        )
    for row in rows:
        row["area"] = area_of(row["id"])
    return rows


def load_state(path: Path = STATE) -> dict[int, dict]:
    state: dict[int, dict] = {}
    for cells in read_tsv_rows(path, header=("id", "state", "evidence", "note")):
        if len(cells) != 4:
            raise SystemExit("checklist: bad state row %r" % "\t".join(cells))
        state[int(cells[0])] = {
            "state": cells[1],
            "evidence": cells[2],
            "note": cells[3],
        }
    return state


def merged(matrix: list[dict], state: dict[int, dict]) -> list[dict]:
    out = []
    for row in matrix:
        item = dict(row)
        item.update(state.get(row["id"], {"state": "todo", "evidence": "", "note": "no state row"}))
        out.append(item)
    return out


def _is_retired_doc(path: Path) -> bool:
    """True when the document lives under docs/archive/."""
    try:
        parts = path.resolve().relative_to((ROOT / "docs").resolve()).parts
    except ValueError:
        return False
    return "archive" in parts


def review_date(path: Path = STATE) -> dt.date | None:
    for line in path.read_text(encoding="utf-8").splitlines():
        found = REVIEW_RE.match(line)
        if found:
            try:
                return dt.date.fromisoformat(found.group(1))
            except ValueError:
                return None
    return None


def review_note(path: Path = STATE, today: dt.date | None = None) -> str | None:
    """None when the notes are current, else one sentence saying how old they are."""
    date = review_date(path)
    if date is None:
        return "state file has no '# reviewed: YYYY-MM-DD' line, so its notes have no freshness clock"
    today = today or dt.date.today()
    age = (today - date).days
    if age > REVIEW_DAYS:
        return ("notes last confirmed %s (%d days ago, limit %d); "
                "re-confirm them against the device and bump the line" % (date, age, REVIEW_DAYS))
    return None


def validate(matrix: list[dict], state: dict[int, dict]) -> list[str]:
    errors = []
    ids = {r["id"] for r in matrix}
    for missing in sorted(ids - set(state)):
        errors.append("row %d: no state row" % missing)
    for extra in sorted(set(state) - ids):
        errors.append("row %d: state row has no capability" % extra)
    for row_id, row in sorted(state.items()):
        if row["state"] not in STATES:
            errors.append("row %d: invalid state %r" % (row_id, row["state"]))
        if row["state"] in ("done", "partial", "blocked") and not row["evidence"]:
            errors.append("row %d: state %s needs evidence" % (row_id, row["state"]))
        if row["state"] == "na" and not row["note"]:
            errors.append("row %d: na needs a note saying why" % row_id)
        if row["evidence"]:
            path = ROOT / row["evidence"]
            if not path.exists():
                errors.append("row %d: evidence %s does not exist" % (row_id, row["evidence"]))
            elif _is_retired_doc(path):
                errors.append(
                    "row %d: evidence %s is archived - a row may not point at a retired document"
                    % (row_id, row["evidence"])
                )
    return errors


def counts(items: list[dict]) -> dict:
    out = {s: 0 for s in STATES}
    for item in items:
        out[item["state"]] = out.get(item["state"], 0) + 1
    return out


def progress(items: list[dict]) -> dict:
    total = len(items)
    done = sum(1 for i in items if i["state"] == "done")
    weight_sum = sum(CLASS_WEIGHTS.get(i["klass"], 0) for i in items)
    credit = sum(
        CLASS_WEIGHTS.get(i["klass"], 0)
        * (1.0 if i["state"] == "done" else 0.5 if i["state"] == "partial" else 0.0)
        for i in items
    )
    return {
        "total": total,
        "done": done,
        "partial": sum(1 for i in items if i["state"] == "partial"),
        "done_ratio": done / total if total else 0.0,
        "weighted": credit / weight_sum if weight_sum else 0.0,
    }


# A must row is open until it is done - or until the Lead decides it will never
# be built and the checklist says so: `na` carries its reason there. The first
# is row 72, the V4 cutover (2026-12-03: V4 is retired). Without this a
# decision not to build something would hold every gate closed forever, which
# is the opposite of a decision. `done` alone is still what the done and
# weighted figures count: na is closed, not achieved.
CLOSED_STATES = ("done", "na")


def must_gaps(items: list[dict]) -> list[dict]:
    order = {"blocked": 0, "todo": 1, "partial": 2}
    gaps = [i for i in items if i["klass"] == "must" and i["state"] not in CLOSED_STATES]
    return sorted(gaps, key=lambda i: (order.get(i["state"], 3), i["id"]))


# The charter's beta criterion (section 5.1, 2026-12-03): beta opens when every
# FUNCTIONAL must row is done, and the measurement and long-run rows are
# finished during beta. Which rows those are is the matrix's fact - its table
# "Measurement and long-run must rows" - so the set judged here is the set that
# exists. A must row the table does not name is functional: the default fails
# closed, and moving a row between the groups is a one-line edit in one place.
MEASURE_HEADING = "## Measurement and long-run must rows"


def parse_measured(path: Path = MATRIX) -> set[int]:
    """The must rows the matrix's measurement table names."""
    ids: set[int] = set()
    inside = False
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("## "):
            inside = line.strip() == MEASURE_HEADING
            continue
        if not inside or not line.startswith("|"):
            continue
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cells) == 3 and cells[0].isdigit():
            ids.add(int(cells[0]))
    return ids


def measure_problems(matrix: list[dict], measured: set[int]) -> list[str]:
    """Why the measurement table does not join the matrix: every id a must row."""
    rows = {r["id"]: r for r in matrix}
    return ["measurement row %d: not a matrix row" % i for i in sorted(measured - set(rows))] + [
        "measurement row %d: %s is a %s row, and only a must row can be measured"
        % (i, rows[i]["feature"], rows[i]["klass"])
        for i in sorted(measured & set(rows)) if rows[i]["klass"] != "must"]


def beta_gaps(items: list[dict], measured: set[int]) -> list[dict]:
    """The open must rows that keep the box out of beta: the functional ones."""
    return [i for i in must_gaps(items) if i["id"] not in measured]


def measure_gaps(items: list[dict], measured: set[int]) -> list[dict]:
    """The open must rows that are finished during beta."""
    return [i for i in must_gaps(items) if i["id"] in measured]


def build_html(items: list[dict], stamp: str, measured: set[int] | None = None) -> str:
    if measured is not None:
        # The page judges the beta gate live, under its own local edits: each
        # item carries whether the matrix's measurement table names it.
        items = [dict(i, measured=i["id"] in measured) for i in items]
    data = {
        "generated": stamp,
        "items": items,
        "areas": [name for _s, _e, name in AREAS if any(i["area"] == name for i in items)],
        "states": list(STATES),
        "colors": STATE_COLORS,
        "classes": list(CLASS_WEIGHTS),
    }
    return HTML_TEMPLATE.replace("__DATA__", json.dumps(data, ensure_ascii=False))


# Raw string: the embedded JavaScript uses \n and \t escapes that must reach
# the browser as two characters, not as literal newlines inside a JS string.
HTML_TEMPLATE = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>V5 capability checklist</title>
<style>
  :root { --bg:#f8f9fa; --fg:#212529; --line:#dee2e6; --card:#ffffff; }
  * { box-sizing: border-box; }
  body { margin:0; font:14px/1.45 -apple-system,"Segoe UI",Roboto,"Helvetica Neue",Arial,sans-serif;
         background:var(--bg); color:var(--fg); }
  header { position:sticky; top:0; z-index:5; background:var(--card); border-bottom:1px solid var(--line);
           padding:14px 20px 10px; }
  h1 { margin:0 0 2px; font-size:19px; }
  .sub { color:#6c757d; font-size:12px; }
  .bars { display:flex; gap:22px; flex-wrap:wrap; margin-top:10px; }
  .bar { min-width:210px; flex:1; }
  .bar .label { display:flex; justify-content:space-between; font-size:12px; color:#495057; }
  .track { height:9px; border-radius:5px; background:#e9ecef; overflow:hidden; margin-top:3px; }
  .fill { height:100%; background:#2f9e44; width:0; transition:width .15s ease; }
  .fill.alt { background:#1c7ed6; }
  .controls { display:flex; gap:8px; flex-wrap:wrap; align-items:center; margin-top:12px; }
  .controls input[type=search] { flex:1; min-width:200px; padding:7px 10px; border:1px solid var(--line);
                                 border-radius:7px; font-size:13px; }
  .controls select, .controls button { padding:6px 10px; border:1px solid var(--line); border-radius:7px;
                                       background:#fff; font-size:13px; cursor:pointer; }
  .controls button.primary { background:#1c7ed6; border-color:#1c7ed6; color:#fff; }
  .controls button.on { background:#212529; color:#fff; border-color:#212529; }
  .chips { display:flex; gap:6px; flex-wrap:wrap; }
  .chip { border:1px solid var(--line); border-radius:20px; padding:3px 10px; font-size:12px; cursor:pointer;
          background:#fff; user-select:none; }
  .chip.on { background:#212529; color:#fff; border-color:#212529; }
  main { padding:6px 20px 60px; }
  /* No overflow here: an overflow container makes the sticky thead stick to the
     table instead of the viewport, which silently disables it. */
  table { width:100%; border-collapse:collapse; background:var(--card); }
  thead th { position:sticky; top:var(--hdr, 150px); background:#f1f3f5; text-align:left; font-size:12px;
             text-transform:uppercase; letter-spacing:.04em; color:#495057; padding:9px 10px;
             border-bottom:1px solid var(--line); }
  tbody td { padding:9px 10px; border-bottom:1px solid #f1f3f5; vertical-align:top; }
  tbody tr:hover { background:#fbfcfe; }
  td.id { color:#868e96; font-variant-numeric:tabular-nums; width:44px; }
  td.feature { font-weight:600; }
  .muted { color:#6c757d; font-size:12px; font-weight:400; }
  .badge { display:inline-block; padding:1px 7px; border-radius:20px; font-size:11px; font-weight:600; }
  .b-must { background:#c92a2a; color:#fff; } .b-should { background:#f08c00; color:#fff; }
  .b-nice { background:#495057; color:#fff; }
  .state { border:none; border-radius:7px; padding:4px 8px; font-size:12px; font-weight:600; color:#fff;
           cursor:pointer; min-width:78px; }
  .ev { font-size:12px; color:#343a40; }
  .note { font-size:12px; color:#6c757d; }
  .dirty { display:none; background:#fff3bf; border:1px solid #ffe066; color:#7a5c00; padding:3px 9px;
           border-radius:7px; font-size:12px; }
  .dirty.on { display:inline-block; }
  footer { padding:16px 20px 40px; color:#6c757d; font-size:12px; }
  textarea { width:100%; height:150px; font:12px/1.4 ui-monospace,Consolas,monospace; margin-top:8px;
             border:1px solid var(--line); border-radius:8px; padding:8px; display:none; }
  textarea.on { display:block; }
  @media print { header{position:static} thead th{position:static} .controls,footer{display:none} }
</style>
</head>
<body>
<header>
  <h1>V5 capability checklist</h1>
  <div class="sub" id="stamp"></div>
  <div class="bars">
    <div class="bar"><div class="label"><span>Done (count)</span><span id="lblDone"></span></div>
      <div class="track"><div class="fill" id="barDone"></div></div></div>
    <div class="bar"><div class="label"><span>Done (weighted)</span><span id="lblWeighted"></span></div>
      <div class="track"><div class="fill alt" id="barWeighted"></div></div></div>
    <div class="bar"><div class="label"><span>Must rows closed</span><span id="lblMust"></span></div>
      <div class="track"><div class="fill" id="barMust"></div></div></div>
  </div>
  <div class="controls">
    <input type="search" id="q" placeholder="Filter by feature, evidence, note, id...">
    <select id="area"></select>
    <select id="klass"></select>
    <div class="chips" id="stateChips"></div>
    <button id="onlyOpen">Only open</button>
    <button id="reset">Reset</button>
    <button id="export" class="primary">Export TSV</button>
    <span class="dirty" id="dirty">local edits not in the repo</span>
  </div>
  <textarea id="tsv" spellcheck="false"></textarea>
</header>
<main>
  <table>
    <thead><tr><th>#</th><th>Feature</th><th>Class</th><th>State</th><th>Evidence / note</th></tr></thead>
    <tbody id="rows"></tbody>
  </table>
</main>
<footer id="foot"></footer>
<script>
const DATA = __DATA__;
const STORE = "v5-checklist:" + DATA.generated.slice(0, 10);
let items = DATA.items.map(function (i) { return Object.assign({}, i); });
let saved = JSON.parse(localStorage.getItem(STORE) || "{}");
items.forEach(function (i) { if (saved[i.id]) i.state = saved[i.id]; });
let filter = { q: "", area: "", klass: "", states: new Set(), onlyOpen: false };
function $(s) { return document.querySelector(s); }
function syncHeaderOffset() {
  const h = document.querySelector("header").offsetHeight;
  document.documentElement.style.setProperty("--hdr", h + "px");
}
window.addEventListener("resize", syncHeaderOffset);
function esc(s) {
  return String(s).replace(/[&<>"']/g, function (c) {
    return ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c];
  });
}
function pct(x) { return (x * 100).toFixed(1) + "%"; }
$("#stamp").textContent = "generated " + DATA.generated + " - " + items.length +
  " capabilities from docs/reference/V5_PARITY_MATRIX.md, state from docs/reference/checklist-state.tsv";
$("#area").innerHTML = '<option value="">All areas</option>' +
  DATA.areas.map(function (a) { return '<option value="' + a + '">' + a + "</option>"; }).join("");
$("#klass").innerHTML = '<option value="">All classes</option>' +
  DATA.classes.map(function (c) { return '<option value="' + c + '">' + c + "</option>"; }).join("");
$("#stateChips").innerHTML = DATA.states.map(function (s) {
  return '<span class="chip" data-state="' + s + '">' + s + "</span>";
}).join("");
$("#stateChips").querySelectorAll(".chip").forEach(function (chip) {
  chip.onclick = function () {
    const s = chip.dataset.state;
    if (filter.states.has(s)) { filter.states.delete(s); } else { filter.states.add(s); }
    chip.classList.toggle("on");
    render();
  };
});
function visible(i) {
  if (filter.area && i.area !== filter.area) { return false; }
  if (filter.klass && i.klass !== filter.klass) { return false; }
  if (filter.states.size && !filter.states.has(i.state)) { return false; }
  if (filter.onlyOpen && (i.state === "done" || i.state === "na")) { return false; }
  if (filter.q) {
    const hay = [i.id, i.feature, i.target, i.evidence, i.note, i.test].join(" ").toLowerCase();
    if (hay.indexOf(filter.q.toLowerCase()) === -1) { return false; }
  }
  return true;
}
function closed(i) { return i.state === "done" || i.state === "na"; }
function measure(list) {
  const total = list.length || 1;
  const done = list.filter(function (i) { return i.state === "done"; }).length;
  const wsum = list.reduce(function (a, i) {
    return a + (i.klass === "must" ? 1 : i.klass === "should" ? 0.5 : 0.2);
  }, 0);
  const credit = list.reduce(function (a, i) {
    const w = i.klass === "must" ? 1 : i.klass === "should" ? 0.5 : 0.2;
    const c = i.state === "done" ? 1 : i.state === "partial" ? 0.5 : 0;
    return a + w * c;
  }, 0);
  const must = list.filter(function (i) { return i.klass === "must"; });
  const mustClosed = must.filter(closed).length;
  return { done: done / total, weighted: wsum ? credit / wsum : 0,
           must: must.length ? mustClosed / must.length : 0 };
}
function renderBars(list) {
  const m = measure(list);
  const doneCount = list.filter(function (i) { return i.state === "done"; }).length;
  const must = list.filter(function (i) { return i.klass === "must"; });
  const mustClosed = must.filter(closed).length;
  $("#lblDone").textContent = doneCount + "/" + list.length + "  " + pct(m.done);
  $("#barDone").style.width = pct(m.done);
  $("#lblWeighted").textContent = pct(m.weighted);
  $("#barWeighted").style.width = pct(m.weighted);
  $("#lblMust").textContent = mustClosed + "/" + must.length + "  " + pct(m.must);
  $("#barMust").style.width = pct(m.must);
}
function render() {
  const list = items.filter(visible);
  renderBars(list);
  $("#rows").innerHTML = list.map(function (i) {
    return '<tr data-id="' + i.id + '">' +
      '<td class="id">' + i.id + "</td>" +
      '<td class="feature">' + esc(i.feature) + '<div class="muted">' + esc(i.area) + " - " +
        esc(i.target) + "</div></td>" +
      '<td><span class="badge b-' + i.klass + '">' + i.klass + "</span></td>" +
      '<td><button class="state" data-id="' + i.id + '" style="background:' + DATA.colors[i.state] +
        '">' + i.state + "</button></td>" +
      '<td><div class="ev">' + esc(i.evidence || "-") + '</div><div class="note">' +
        esc(i.note || "") + "</div></td></tr>";
  }).join("");
  $("#rows").querySelectorAll("button.state").forEach(function (btn) {
    btn.onclick = function () {
      const id = Number(btn.dataset.id);
      const item = items.find(function (i) { return i.id === id; });
      const order = ["done", "partial", "todo", "blocked", "na"];
      item.state = order[(order.indexOf(item.state) + 1) % order.length];
      saved[id] = item.state;
      localStorage.setItem(STORE, JSON.stringify(saved));
      $("#dirty").classList.toggle("on", Object.keys(saved).length > 0);
      render();
    };
  });
  var betaOpen = items.filter(function (i) {
    return i.klass === "must" && !closed(i) && !i.measured; }).length;
  $("#foot").textContent = "Showing " + list.length + " of " + items.length +
    " capabilities. Beta gate: " + betaOpen + " functional must row" + (betaOpen === 1 ? "" : "s") +
    " open. Click a state to cycle done/partial/todo/blocked/na; Export writes the TSV to " +
    "save as docs/reference/checklist-state.tsv.";
}
$("#q").oninput = function (e) { filter.q = e.target.value; render(); };
$("#area").onchange = function (e) { filter.area = e.target.value; render(); };
$("#klass").onchange = function (e) { filter.klass = e.target.value; render(); };
$("#onlyOpen").onclick = function () {
  filter.onlyOpen = !filter.onlyOpen;
  $("#onlyOpen").classList.toggle("on", filter.onlyOpen);
  render();
};
$("#reset").onclick = function () {
  filter = { q: "", area: "", klass: "", states: new Set(), onlyOpen: false };
  $("#q").value = ""; $("#area").value = ""; $("#klass").value = "";
  $("#stateChips").querySelectorAll(".chip").forEach(function (c) { c.classList.remove("on"); });
  $("#onlyOpen").classList.remove("on");
  render();
};
$("#export").onclick = function () {
  const rows = ["id\tstate\tevidence\tnote"];
  items.forEach(function (i) { rows.push([i.id, i.state, i.evidence, i.note].join("\t")); });
  const tsv = rows.join("\n") + "\n";
  const box = $("#tsv");
  box.value = tsv;
  box.classList.add("on");
  syncHeaderOffset();
  box.select();
  if (navigator.clipboard) { navigator.clipboard.writeText(tsv).catch(function () {}); }
};
syncHeaderOffset();
render();
$("#dirty").classList.toggle("on", Object.keys(saved).length > 0);
window.addEventListener("load", syncHeaderOffset);
</script>
</body>
</html>
"""


def _font(size: int):
    from PIL import ImageFont

    candidates = [
        "C:/Windows/Fonts/msyh.ttc",
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
    ]
    for path in candidates:
        if Path(path).is_file():
            try:
                return ImageFont.truetype(path, size)
            except OSError:
                continue
    return ImageFont.load_default()


def _fit(draw, text: str, font, max_width: int) -> str:
    """Trim text to fit a pixel width, with an ellipsis, so cells never bleed."""
    if draw.textlength(text, font=font) <= max_width:
        return text
    ell = "..."
    while text and draw.textlength(text + ell, font=font) > max_width:
        text = text[:-1]
    return text + ell


def build_png(items: list[dict], stamp: str, path: Path,
              measured: set[int] | None = None) -> Path:
    from PIL import Image, ImageDraw

    width = 1400
    pad = 36
    title_font, h1, body, small, tiny = _font(30), _font(17), _font(14), _font(12), _font(11)
    grid_rows = (len(items) + 8) // 9
    height = 330 + 34 * len(AREAS) + 26 * grid_rows + 30 * 14 + 140
    img = Image.new("RGB", (width, height), "#f8f9fa")
    draw = ImageDraw.Draw(img)

    draw.rectangle([0, 0, width, 96], fill="#212529")
    draw.text((pad, 24), "V5 capability checklist", font=title_font, fill="#ffffff")
    draw.text((pad, 62), "%s - %d capabilities - parity matrix 1..%d" % (stamp, len(items), len(items)),
              font=small, fill="#adb5bd")

    m = progress(items)
    must = [i for i in items if i["klass"] == "must"]
    must_closed = sum(1 for i in must if i["state"] in CLOSED_STATES)
    stats = [
        ("done", "%d / %d" % (m["done"], m["total"]), m["done_ratio"]),
        ("weighted", "%.1f%%" % (m["weighted"] * 100), m["weighted"]),
        ("must closed", "%d / %d" % (must_closed, len(must)), must_closed / max(1, len(must))),
    ]
    x = pad
    for label, value, ratio in stats:
        draw.rounded_rectangle([x, 118, x + 420, 196], radius=12, fill="#ffffff", outline="#dee2e6")
        draw.text((x + 18, 130), label, font=small, fill="#6c757d")
        draw.text((x + 18, 150), value, font=h1, fill="#212529")
        draw.rounded_rectangle([x + 18, 178, x + 402, 186], radius=4, fill="#e9ecef")
        draw.rounded_rectangle([x + 18, 178, x + 18 + int(384 * ratio), 186], radius=4, fill="#2f9e44")
        x += 444

    y = 216
    draw.text((pad, y), "By area", font=h1, fill="#212529")
    y += 30
    for _start, _end, name in AREAS:
        subset = [i for i in items if i["area"] == name]
        if not subset:
            continue
        done = sum(1 for i in subset if i["state"] == "done")
        ratio = done / len(subset)
        draw.text((pad, y), name, font=body, fill="#343a40")
        bx = pad + 250
        draw.rounded_rectangle([bx, y + 3, bx + 620, y + 15], radius=6, fill="#e9ecef")
        if done:
            draw.rounded_rectangle([bx, y + 3, bx + max(6, int(620 * ratio)), y + 15], radius=6, fill="#2f9e44")
        tally = {s: sum(1 for i in subset if i["state"] == s) for s in STATES}
        draw.text((bx + 636, y), "%d/%d  %s" % (done, len(subset), " ".join(
            "%s:%d" % (s, tally[s]) for s in STATES if tally[s])), font=small, fill="#495057")
        y += 34

    y += 10
    draw.text((pad, y), "Matrix (colour = state, number = parity row)", font=h1, fill="#212529")
    y += 30
    cols = 9
    cell_w, cell_h = (width - 2 * pad) // cols, 26
    for idx, item in enumerate(sorted(items, key=lambda i: i["id"])):
        cx = pad + (idx % cols) * cell_w
        cy = y + (idx // cols) * cell_h
        draw.rounded_rectangle([cx + 2, cy + 2, cx + cell_w - 4, cy + cell_h - 4], radius=5,
                               fill=STATE_COLORS[item["state"]])
        fg = "#495057" if item["state"] == "na" else "#ffffff"
        draw.text((cx + 8, cy + 6), "%d" % item["id"], font=tiny, fill=fg)
        label = item["feature"].split(":")[-1].strip()
        draw.text((cx + 32, cy + 6), _fit(draw, label, tiny, cell_w - 42), font=tiny, fill=fg)
    y += grid_rows * cell_h + 26

    draw.text((pad, y), "Must rows still open (blocked and todo first)", font=h1, fill="#212529")
    y += 30
    for item in must_gaps(items)[:12]:
        draw.rounded_rectangle([pad, y + 2, pad + 10, y + 12], radius=3, fill=STATE_COLORS[item["state"]])
        draw.text((pad + 20, y), "%2d  %-52s %-8s %s" % (
            item["id"], item["feature"][:52], item["state"], (item["evidence"] or item["note"])[:56]),
            font=small, fill="#343a40")
        y += 30

    if measured is not None:
        # The charter's beta gate, in the colour of its answer.
        functional = len(beta_gaps(items, measured))
        plural = "" if functional == 1 else "s"
        during = len(measure_gaps(items, measured))
        draw.text((pad, y),
                  "Beta gate: %d functional must row%s open; %d measurement row%s to finish during beta"
                  % (functional, plural, during, "" if during == 1 else "s"),
                  font=small, fill="#c92a2a" if functional else "#2f9e44")
        y += 30

    y += 10
    draw.line([pad, y, width - pad, y], fill="#dee2e6")
    draw.text((pad, y + 12), "Legend  " + "   ".join("%s = %s" % (s, STATE_COLORS[s]) for s in STATES),
              font=small, fill="#6c757d")
    draw.text((pad, y + 32),
              "Generated by tools/checklist/checklist.py; state from docs/reference/checklist-state.tsv",
              font=small, fill="#6c757d")

    img = img.crop((0, 0, width, min(height, y + 60)))
    path.parent.mkdir(parents=True, exist_ok=True)
    img.save(path)
    return path


def summary(items: list[dict], measured: set[int] | None = None) -> str:
    m = progress(items)
    c = counts(items)
    lines = [
        "V5 checklist: %d capabilities" % m["total"],
        "  done %d (%.1f%%), partial %d, todo %d, blocked %d, na %d"
        % (c["done"], 100 * m["done_ratio"], c["partial"], c["todo"], c["blocked"], c["na"]),
        "  weighted %.1f%% (must 1.0 / should 0.5 / nice 0.2, partial counts half)" % (100 * m["weighted"]),
    ]
    for _s, _e, name in AREAS:
        subset = [i for i in items if i["area"] == name]
        if not subset:
            continue
        done = sum(1 for i in subset if i["state"] == "done")
        lines.append("  %-24s %2d/%2d" % (name, done, len(subset)))
    gaps = must_gaps(items)
    lines.append("  must rows open: %d" % len(gaps))
    for item in gaps[:10]:
        lines.append("    %2d %-50s %s" % (item["id"], item["feature"][:50], item["state"]))
    if measured is not None:
        # The charter's beta gate (section 5.1): the two groups, named.
        for title, group in (("beta gate: functional must rows open", beta_gaps(items, measured)),
                             ("finished during beta: measurement rows open", measure_gaps(items, measured))):
            lines.append("  %s: %d" % (title, len(group)))
            for item in group:
                lines.append("    %2d %-50s %s" % (item["id"], item["feature"][:50], item["state"]))
    return "\n".join(lines)


# One prose file quotes the numbers this tool computes: the snapshot's Capability
# status bullet. It is a second copy of a computed fact, and the defect this
# repository cannot see for itself is a number that aged in prose - the snapshot
# said 37 of 72 while the checklist said 39 (2026-11-18). The patterns below are
# the copies; quoted_figures() holds them to the tool.
#
# AGENTS.md used to be a second copy and is not any more (2026-11-20): its
# section 3 is three pointers and no figures, because a figure in the front door
# goes stale on somebody else's commit. If a figure is ever written back into
# it, add the pattern here rather than trusting it.
FIGURES = [
    (ROOT / "docs" / "reference" / "project-state.md", [
        (r"\*\*Capability status:\*\*\s*(\d+) of (\d+) rows done \(([\d.]+)%\)",
         ("done", "total", "done_ratio")),
        (r"weighted ([\d.]+)%", ("weighted",)),
        (r"(\d+) partial,\s*(\d+) todo,\s*(\d+) must rows open",
         ("partial", "todo", "must_open")),
    ]),
]


def quoted_figures(items: list[dict], figures=None) -> list[str]:
    """Every prose copy of a computed figure must equal the computed figure."""
    m = progress(items)
    c = counts(items)
    actual = {
        "done": str(c["done"]),
        "total": str(m["total"]),
        "done_ratio": "%.1f" % (100 * m["done_ratio"]),
        "weighted": "%.1f" % (100 * m["weighted"]),
        "partial": str(c["partial"]),
        "todo": str(c["todo"]),
        "must_open": str(len(must_gaps(items))),
    }
    errors = []
    for path, patterns in (FIGURES if figures is None else figures):
        name = path.name if path.is_absolute() else str(path)
        try:
            text = path.read_text(encoding="utf-8")
        except OSError as exc:
            errors.append("%s: cannot be read (%s)" % (name, exc))
            continue
        for pattern, fields in patterns:
            matches = list(re.finditer(pattern, text))
            if not matches:
                errors.append("%s: no quoted figure matches %r" % (name, pattern))
                continue
            for match in matches:
                for field, got in zip(fields, match.groups()):
                    if got != actual[field]:
                        errors.append("%s: quotes %s as %s, the checklist computes %s"
                                      % (name, field, got, actual[field]))
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=["check", "build", "png", "summary", "all"])
    ap.add_argument("--out-dir", type=Path, default=OUT)
    ap.add_argument("--strict", action="store_true",
                    help="treat an aged '# reviewed:' date in the state file as an error")
    args = ap.parse_args()

    matrix = parse_matrix()
    state = load_state()
    measured = parse_measured()
    errors = validate(matrix, state) + measure_problems(matrix, measured)
    items = merged(matrix, state)
    stamp = dt.datetime.now().strftime("%Y-%m-%d %H:%M") + " local"

    if args.command == "check":
        errors = errors + quoted_figures(items)
        for error in errors:
            print("ERROR " + error)
        if errors:
            print("checklist: FAIL (%d errors)" % len(errors))
            return 1
        print(summary(items, measured))
        note = review_note()
        if note:
            print(("ERROR " if args.strict else "WARN ") + "checklist: " + note)
            if args.strict:
                return 1
        print("checklist: OK (%d rows, %d states, %d quoted figures)"
              % (len(matrix), len(state), sum(len(f) for _p, f in FIGURES)))
        return 0
    if errors:
        for error in errors:
            print("ERROR " + error)
        print("checklist: refusing to build with inconsistent state")
        return 1
    if args.command == "summary":
        print(summary(items, measured))
        return 0

    args.out_dir.mkdir(parents=True, exist_ok=True)
    if args.command in ("build", "all"):
        html_path = args.out_dir / "checklist.html"
        html_path.write_text(build_html(items, stamp, measured), encoding="utf-8")
        print("wrote %s" % html_path.relative_to(ROOT))
    if args.command in ("png", "all"):
        png_path = build_png(items, stamp, args.out_dir / "checklist.png", measured)
        print("wrote %s" % png_path.relative_to(ROOT))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
