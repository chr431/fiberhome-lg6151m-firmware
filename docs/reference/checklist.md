# Capability checklist: sources, states and views

> A live status view over the frozen capability inventory (rows 1..72 since
> the alpha.7 freeze, plus the extension rows 73/74 of 2026-11-18 and 75 of
> 2026-12-03). The inventory answers "what must this firmware do"; this
> checklist answers "where is it today". They are separate files on purpose:
> the matrix is Lead-signed and frozen for a release, the state moves every
> session.

## 1. Two sources, one join

| Half | File | Changes when |
|---|---|---|
| Capability set | [V5_PARITY_MATRIX.md](V5_PARITY_MATRIX.md) rows 1..75 | only through a Lead-signed release review |
| Live state | [checklist-state.tsv](checklist-state.tsv) | any time evidence changes; one row per capability |

`tools/checklist/checklist.py` parses both and refuses to run unless the pair is
exactly the 1..75 inventory: a missing capability, a duplicated id or an
orphan state row is an error, not a warning. This is the judgment rule applied
to the checklist itself - the set being judged must equal the set that exists.

The inventory grew twice: rows 73/74 (the OpenWrt source-plane extension
capabilities, with no vendor counterpart) were added on 2026-11-18 by Lead
direction under [ADR-0024](../archive/adr/0024-openwrt-package-source.md) and were
signed at the v5.0.0-alpha.29 release review (2026-11-18); row 75 (the
stock ↔ V5 round-trip tools, again with no vendor counterpart) was added on
2026-12-03 by Lead direction under
[ADR-0051](../adr/0051-stock-v5-round-trip.md). Rows 1..72 are the
untouched alpha.7 freeze.

If a new capability is needed, it is added to the matrix first (with its class,
test case and evidence), then a state row is added. Do not grow the state file
alone.

## 2. States

| State | Means | Required |
|---|---|---|
| `done` | implemented and verified by the evidence named in the row | evidence pointer |
| `partial` | code or acceptance exists, but at least one condition is unproven | evidence pointer |
| `todo` | not started, or started with nothing verifiable yet | - |
| `blocked` | cannot progress without something outside this repository (hardware, vendor component, upstream kernel) | evidence pointer and the blocking fact in the note |
| `na` | deliberately out of scope, with the decision recorded | note saying which decision |

Rules that keep the picture honest:

- `done` needs a pointer to the evidence, not a feeling. "The binary runs" is
  not the same as "the capability is met".
- `partial` is the normal state for code that is accepted but not wired into
  the image, or wired but not exercised on the device.
- `blocked` names the blocker in the note so the next reader can attack it.
- A row that becomes `na` keeps its note forever; that is how an exception
  stays visible instead of turning into silence.

## 3. Views

`python3 tools/checklist/checklist.py all` writes two derived artefacts into
`out/checklist/` (gitignored, never committed):

- `checklist.html` - self-contained interactive page. Filter by area, class,
  state or free text; click a state to cycle it; edits stay in the browser's
  localStorage and are marked "local edits not in the repo"; **Export TSV**
  produces the exact file to save back as `checklist-state.tsv`.
- `checklist.png` - one page dashboard: done / weighted / must-closed, a bar per
  area, the state matrix (one cell per row), and the must rows still open.

`python3 tools/checklist/checklist.py check` is the gate (`make checklist`, and
part of `make check`): it validates the join, the state vocabulary and the
evidence rule, then prints the current summary.

### Reading the numbers

- **done** is a plain count, 0-100%.
- **weighted** gives must 1.0, should 0.5, nice 0.2, and counts `partial` as
  half. This is a planning number for "how far from M6", not a claim.
- **must closed** is the share of must rows at `done` - or at `na`, a row the
  Lead decided not to build (the reason is in the row's note; cutover, row 72,
  since 2026-12-03: V4 is retired). `na` is closed, not achieved: the done and
  weighted figures do not count it. M6 needs every must row closed.
- **beta gate** is the charter's criterion for leaving alpha
  ([charter](../charter.md) section 5.1): the must rows still open, split into
  the functional ones - every one of them blocks beta - and the measurement
  and long-run ones, which are finished during beta. Which rows are
  measurement rows is the matrix's table
  ([V5_PARITY_MATRIX.md](V5_PARITY_MATRIX.md), "Measurement and long-run must
  rows"); a must row it does not name is functional.

## 4. State of the world (2026-11-10 snapshot)

Read this as of the commit that carries this file, not as a permanent fact:

- 21/72 done (29.2%), weighted 50.2%, must closed 21/56 (37.5%).
- Closed areas: Rootfs (3/3). Nearly closed: Kernel (3/4), Boot (2/5),
  Service plane (5/8), WiFi (4/11), Modem (4/11).
- Fully open: Network (0/13), USB, Hardware, Time, Update, Security, GUI,
  Reliability and cutover.
- Must rows blocked rather than merely unstarted: guest isolation (needs DSA
  ports), modem data call and registration (the RF rails need an MT6361
  regulator driver this kernel does not have), 160 MHz (driver clamps to 80).

Two judgments worth calling out because they contradict a reading of the
release notes alone:

1. **Network is 0/13 even though the device has an address on eth1.** The
   alpha.8 rootfs still configures `eth1` statically inside `rcS` and never
   starts `v5netd`; the P3 code is accepted but not wired into the image.
2. **Modem `md1:4` is reached, but the modem row is not `done`.** That boot runs
   the vendor CCCI chain under ADR-0010, which is a temporary exception, so the
   row stays `partial` until V5 owns the boot path.

## 5. Regenerating after a device session

1. Change only what the session proved; keep the evidence pointer to the
   document that holds the proof.
2. `python3 tools/checklist/checklist.py check` - fixes schema errors before
   they reach a review.
3. `python3 tools/checklist/checklist.py all` for the HTML and PNG.
4. Commit the state file with the session's docs; the views are rebuildable and
   stay in `out/`.
