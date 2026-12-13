# What the gates can prove, and what they cannot

This page owns one boundary statement, so it stops being rediscovered per
round: **the gates are joins over self-declared artefacts. They detect drift
between two statements that must agree. They do not establish that either
statement is true.** Audit W4 named the boundary; this page is the single
place a reviewer can point at.

## What each gate actually joins

| gate | joins | can catch |
|---|---|---|
| `doccheck` | a document's "the device runs X" sentence vs `flash-state.tsv` | a stale device claim in prose |
| `checklist` | the numbers quoted in `project-state.md` vs `checklist-state.tsv` | a figure that moved in one file and not the other |
| `v6_pin_check` | `sources.lock`, `openwrt/feeds.lock`, and `toolchain.lock` | unpinned feeds, mismatched base-tree pin, or missing V6 toolchain row |
| `v6_single_source_check` | `openwrt/target/overlay.tsv`, `openwrt/kernel/series.map`, and `VERSION` | duplicate target files, untracked kernel patches, or multiple `VERSION` files |
| `no_v5_identifiers` | managed paths vs `openwrt/platform-paths.txt` & `EXEMPT`/`ALLOWED_TOKENS` | V5-named files or `v5_*`/`V5_*` symbols leaking into V6 code or tooling |
| `v6_boundary_check` | `openwrt/`, `src/` platform layer, `openwrt/interop-surface.tsv`, `openwrt/platform-paths.txt` | runtime generation probing, hardcoded workstation paths, or feed `sed` coupling |
| `v6_security_check` | `openwrt/feed/` UCI defaults, LuCI ACLs, and `rpcd` handlers | hardcoded public DNS, HTTP/HSTS/cookie regressions, or unlinked ACL/RPCD methods |
| `archive_freeze` | `docs/archive/` content vs `tools/check/archive_freeze.tsv` | unrecorded edits, additions, or deletions in the frozen archive |
| `refcheck` | `docs/...` path literals outside `docs/` | stale doc path references in code comments, docstrings, or `Makefile` |
| `cvecheck` | advisory rows vs `sources.lock` | a CVE row about a package that is no longer pinned |
| `linkcheck` / `docindex` | relative links and the README catalogue | a broken path, an unindexed document |
| `compile` | every `src/**/*.c` vs the host compiler | a file no other gate ever compiled |
| `unit` / venue scenarios | behaviour vs its test | a regression the venue can observe |
| `testlint` | each test's syntax tree vs the ten rules | a source-text pin, an absence pin, a clock assertion in the loop, a write into the tree, a Windows-only branch, a linter with more than five tests - never whether a test that follows the rules is *worth* running |

## The worked example of the boundary

Set one `checklist-state.tsv` row to `done` and cite any live document in its
`evidence` column.
Every gate above stays green: the join is satisfied because the inputs
were changed together. Nothing in the repository can distinguish that from a
capability that was actually built and measured.

This is not a defect to fix with a stronger regex. It is the category the gate
system occupies: it is a **drift detector**, not an oracle. The project's own
documents already say "what a workstation cannot judge" in several places;
this page is where that phrase's consequence is stated once.

## Known blind spots, by gate

- **`leak_check`** matches exact, case-folded terms plus three generic shapes
  (PEM headers, generic `password`/`secret`/`token` assignments, MAC
  addresses). It has no entropy scan and no
  known-credential-shape set (`AKIA…`, `ghp_…`, JWT), and a term one character
  off does not match. `make leak` now passes `--history`, which judges every
  commit's added lines on the private terms and PEM headers only - the generic
  shapes are common in accepted fixtures and the published GUI default, so
  they remain a worktree rule. The history half fails closed on a shallow
  clone; CI therefore checks out the full history. A hit that cannot be
  removed without rewriting every hash (and invalidating signed tags) is
  recorded in `tools/check/leak_history_baseline.tsv` as commit plus
  `sha256(term)[:8]`, never the term; the gate prints how many it accepted and
  warns about a row that matches nothing. That file is the exposure record,
  not a place to add a new one: a hit appearing in a *new* commit fails. The
  file is currently empty of rows: the one exposure it recorded was purged on
  2026-11-22 by a Lead-ordered `git filter-repo` rewrite (every commit hash
  and tag signature changed; the signed release tags were re-signed), so the
  baseline exists as a mechanism, not as a record.
- **`doccheck`'s device-claim rule** is a narrow verb regex and exempts
  `docs/releases`, `docs/investigations` and `docs/adr` (dated history). A
  claim phrased outside the verb set is invisible - that is how the kernel
  generation in `project-state.md` drifted for a week.
- **`linkcheck` does not judge a dead target inside `docs/archive/`.** A
  retired record links the tree it was written against - branch `release/5.0`
  for a V5 document - so on `main` those links are dead by construction and
  [charter](../charter.md) 3.5 freezes the file; the run counts what it left
  unjudged. An absolute path, a line-number reference and a link into `_local/`
  are still refused there.
- **`checklist` evidence** checks that the cited path exists and is not
  superseded. It does not open the document to see whether it supports the row.
- **`V6_PARITY_MATRIX.md`** columns 2-10 are parsed for `id`, `klass`, and `owner` only;
  the status/reason/evidence text is not cross-validated against `checklist-state.tsv`.
- **Venue gates** are only as good as their declared needs: a module that
  skipped is visible (the runner counts it and refuses a skip without an
  unmet need in [tests/TESTS.tsv](../../tests/TESTS.tsv)), but it is not proof.
- **A tier sees what it runs.** `lgt`, the loop, does not run the gate's
  two whole-tree scans, the recorded-boot replay, the document joins or one
  real-time scenario; a green loop says the change is probably right, never
  that it may merge. What each tier holds is
  [test-discipline.md](test-discipline.md).
- **CI's path filters shorten a pull request's wait and nothing else.** A
  docs-only pull request is judged by the document gates and the modules
  with `scope=docs`; whether a test *should* have carried that scope is a
  join nobody checks. `main` is always judged whole, every night again.
- **A timing contract is judged against a guard band.** In CI a one-second
  contract passes at three: the job catches an order of magnitude, not a
  15 ms regression, and says so. The contract's own number is the nightly
  run's and the boot audit's.

## What a human still judges

Device behaviour in its own venue (the drill, the update-chain audit, the
boot after a change), the fit between an evidence file and the claim it
supports, and whether a prevention item actually landed rather than being
written down. The two mechanical substitutes this project uses for the second
pair of eyes - reproducible builds and signed tags - are in
[ADR-0037](../adr/0037-key-custody.md) and the release ceremony; they do not
replace this list.

## The rule that follows

A document may say **"the gate proves X"** only when it names the gate and the
join, as in "`doccheck` joins the device claim to `flash-state.tsv`". For a
self-declared input the accurate word is **consistent**, not **true**. When a
new gate is added, its row in the table above says what it joins and what it
cannot see; a gate without that sentence is a hope with a green checkmark.
