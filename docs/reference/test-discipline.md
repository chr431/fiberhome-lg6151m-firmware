# The test discipline: one venue, four tiers, a budget, and ten rules for what a test may assert

> **Conclusion.** A test counts as proof in exactly one venue, runs in one
> of four tiers against a time budget, and asserts behaviour and permanent
> invariants - never a source file's spelling, never what is not implemented
> today, never a wall-clock number in the loop. The door is
> [`lgt`](../../tools/test/lgt.py); the ledger is
> [`tests/TESTS.tsv`](../../tests/TESTS.tsv); the decision is
> [ADR-0045](../adr/0045-test-discipline.md).
>
> **Applies to** every module under `tests/unit/`, to the Makefile's test
> targets and to CI. **Does not replace** the ladder in
> [dev-loop.md](../runbooks/dev-loop.md): the host is rung 1, and no host
> test stands in for the box.

## Why this exists

Measured on 2026-11-28, on the tree as it stood after `alpha.39`:

- **The suite grew in one direction.** In 20 days `tests/` went from 423
  lines to 39,239; 1,257 test functions were added and 15 removed; no test
  module was ever deleted.
- **Time followed, and nothing counted it.** `make check-fast` cost 50 s on
  2026-11-21 and 118 s a week later under Windows-native Python, 78 s on Linux;
  CI's median run was 127 s over the
  last 300 runs, 148 of them on one day. One module (`test_p2_services`)
  was 94 % of the loop's wall clock, and it was not in the slow list, which
  had been measured on one host and applied on all of them.
- **The venue decided the answer.** The same tree was red on two modules
  under Windows-native Python (CRLF in a fixture, a backslash in a path) and
  green on Linux. Of 19 CI failures read one by one, 9 were timing
  assertions in one module on a shared runner, about 6 were venue faults,
  2 were tests reading a workstation's artifacts, and 3 were the product.
- **What was asserted was often not behaviour.** A SHA-256 over a Markdown
  table; `"c.power_hold_ms = 4000;"` looked up in a C file's text; a test
  that nothing reads the WPS key. Each pinned how things were spelled or
  what was missing, which is the checklist's fact and not a test's.

The first audit (`python3 tools/test/lgt.py lint --report`, same day) found
452: 310 source-text pins, 82 absence pins, 21 clock assertions, 6 writes
into the tree, 20 Windows-only branches, and 11 linters with more than five
tests each. Evidence: (local workstation capture).

## The venue

**Linux, on a Linux filesystem, with the Python `toolchain.lock` pins
(`python-host-tests`, 3.12) - the same as CI's runner.** Nothing else is a
proving venue: a result from Windows-native Python, or from a tree read over
9p, is not chased.

`lgt` finds the venue by itself, so the command is the same from every shell:

| started in | what `lgt` does |
|---|---|
| Windows, any shell | hands the run to WSL (`LG_WSL_DISTRO`, default `Ubuntu-24.04`) |
| WSL, a tree under `/mnt/<drive>` | mirrors the tree onto the Linux filesystem, then runs there |
| Linux, a tree on a Linux filesystem | runs in place - this is CI |

**The mirror** (`~/.cache/v5/mirror-<hash>/`) holds the working tree's
files, a full git clone of its own, the modes git says the files have, and a
symlink to the source's `_local/`. What changed is worked out on the Windows
side, where a stat is cheap; WSL then reads only those files. Measured: 0.3 s
for an unchanged tree, 12 s for a first mirror, against 3.0 s to stat the
same 825 files over 9p and five unfinished minutes for one compile gate
there. The mirror never writes to the source repository; it reads from it.

`python3 tools/test/lgt.py doctor` says what the venue is and what it can
prove. Run it first on a new machine; `tools/test/venue.sh` installs what is
missing (`wsl -d Ubuntu-24.04 -- bash tools/test/venue.sh`).

## The tiers, and the budget

| tier | what runs | command | when |
|---|---|---|---|
| `loop` | the loop gates, then every module of tier `loop` | `lgt` (`make test`) | on every change |
| `gate` | `make check`: both gate lists and every module of tier `loop` and `gate`; then the contracts | `lgt gate` | once before a merge, and in CI |
| `contracts` | the real-time contract scenarios | `lgt contracts` | when their daemon changes, and in CI's own job |
| `nightly` | the gate, then the contracts and the tier `nightly` | `lgt nightly` | on-demand on a local workstation, and before a release |

A module belongs to exactly one tier. **`loop` is deterministic**: no
assertion on elapsed time, no sleep longer than a second. **`gate`** holds
what is right to judge but wrong to wait for - the recorded-boot replay, and
the modules that join a document or a ledger to the tree. **`contracts`**
waits for real seconds because the product promises them: a key held four
seconds, a respawn within five. **`nightly`** needs what only a workstation
has (`_local/` evidence, an opt-in build) or takes minutes.

**Time is a budget - on the workstation.** Each tier has a wall-clock
budget, and each module may have one; both live in the header and rows of
[`tests/TESTS.tsv`](../../tests/TESTS.tsv), which is their one owner. `lgt`
is red over the tier's budget, `unit_run.py` over a module's; `lgt report`
prints every module's last wall time against its budget, and `lgt report
--write-budgets` sets the module budgets from what was measured (twice the
measurement, at least 2 s: that catches the tenfold regression the budgets
exist for). A change that would push a tier over its budget displaces an
equal amount of time or names, in its pull request, why it may not.
**CI judges no wall time** (the Lead's decision, 2026-12-01,
[ADR-0045](../adr/0045-test-discipline.md), rule 3 amended): every CI job
runs with `LG_BUDGET=report`, so each wall time is still printed and kept
- in `out/test-times.json`, which the nightly run keeps as an artifact - a
module over its budget is a `WARN` line, its budget is not its deadline,
and only a failed test is red. Why: a budget protects the developer's own
iteration time, and a hosted runner spends none of it - its speed is not
ours, it may be very slow, its times do not measure the work (the same
tests take different times on runners of different configurations), and
it runs beside the developer, in parallel. `--budget` still decides for a
run by hand, and the workstation's default is `enforce`.
A timing contract is not a budget - it is a claim about the product: it
prints what it measured on a `MEASURE` line, and the runner repeats those
lines in its summary.

**No selection by change.** The loop runs its whole tier. Selecting modules
from a diff saves seconds at this size and costs a class of silent green;
the nightly run of everything on `main` is the net under path filtering in
CI, not a reason to trust a subset locally.

## The ledger: `tests/TESTS.tsv`

One row per module under `tests/unit/`; a module without a row is refused,
and so is a row without a module.

| column | meaning |
|---|---|
| `module` | the file's stem, `test_<name>` |
| `tier` | `loop`, `gate`, `contracts` or `nightly` |
| `needs` | what the venue must provide, from the vocabulary in `tools/check/_common.py` (`NEEDS`); `-` for none. A module may skip **only** on a need it names here, and only while the venue does not meet it; any other skip fails the run |
| `budget_s` | the module's wall-time budget, `-` for none |
| `scope` | `docs` when the module joins a document or a ledger to the tree: CI's docs job runs it on a docs-only change; `-` otherwise |
| `note` | one line: what the module proves |

A comment line `# <tier>_budget_s: N` in the same file is that tier's
budget. A new test module gets its row in the same change.

## The ten rules

Each rule names the question to ask before writing the test, and what
enforces it. `lgt lint` ([`tools/check/testlint.py`](../../tools/check/testlint.py))
is the tripwire for R1, R2, R3 and R7 and for the two structural ones; a
finding it reports is fixed, deleted, or carries a marker with its reason on
its own line - `# lgt: text-ok`, `# lgt: invariant`, `# lgt: clock-ok`,
`# lgt: evidence-ok`, followed by the reason. A marker without a reason is
a finding.

| # | rule | the question | enforced by |
|---|---|---|---|
| R1 | **Behaviour, not text.** A test judges what a function returns, what a program prints, exits with, or leaves behind. It does not read a file under `src/`, `rootfs/`, `board/`, `configs/` or `docs/` and assert a substring of it. | *If the code were re-spelled with the same behaviour, would this fail?* Then it is not a test of the behaviour. | `lgt lint` (R1); `text-ok` only where the file is itself the interface |
| R2 | **An invariant may be pinned; the present state may not.** A test may hold a safety property that must be true forever. It may not hold that a feature is absent, that nothing reads a key, that a table has so many rows. | *The day this feature ships, does this test get deleted?* Then it is status, and [checklist-state.tsv](checklist-state.tsv) owns status. | `lgt lint` (R2); `invariant` with the reason it holds forever |
| R3 | **The wall clock is not an assertion in the loop.** Loop and gate modules do not assert an elapsed time and do not sleep past a second. A timing contract runs in `contracts`, measured against a guard band. | *Would a loaded runner fail this without the product being wrong?* | `lgt lint` (R3) on `loop` and `gate`; the tier |
| R4 | **A tool's test proves that it refuses.** One host test per tool, proving the fail-closed path and one normal path; a `tools/check` linter carries at most five. | *Which refusal would this catch?* A tool's real proof is the join it protects, run by `make check` on the real tree. | `lgt lint` (R4) on every `tools/check/*.py` |
| R5 | **A document join is a gate, not a unit test.** A test that holds a document to the tree is tier `gate` with `scope=docs`. | *Could a docs-only pull request break this?* Then it belongs to the docs job. | the ledger's `scope` column; CI's docs job |
| R6 | **One test, one failure.** No fixture that runs a whole suite and fails every test with the same sentence; a venue that cannot be built is one finding, named. | *Does the report say which behaviour broke?* | review; the runner names each failed module and test |
| R7 | **A test builds its venue and leaves nothing.** Paths come from `mkdtemp`. A test writes nothing to a fixed path in the tree - not to `_local/`, not to `out/` - unless `LG_TEST_EVIDENCE=<dir>` asks for it. | *Does `git status` look the same after the suite as before, evidence included?* | `lgt lint` (R7); `evidence-ok` or a `LG_TEST_EVIDENCE` gate |
| R8 | **Red first, and say what it catches.** A new test has been seen failing without the change it guards. The pull request's Test section names, per test, the failure it exists for. | *Without my change, how exactly does this fail?* | the pull request template |
| R9 | **Time is a budget - on the workstation.** A tier or a module over its budget is red; CI reports it and never reds on it (2026-12-01). | *What does this test cost per run, and what was displaced for it?* | `lgt`, `unit_run.py`, `lgt report` |
| R10 | **Deleting is part of the discipline.** A change that implements what a test pinned as absent deletes that test in the same change. Every release reviews `lgt lint --report` and `lgt report`. | *Which tests did this release retire?* | the release review, below |

Two structural rules ride with them: **no Windows-only branch** in a test
(`os.name == "nt"`, `sys.platform == "win32"`) - the ledger's `needs` says
what a venue must provide; and **a host test builds its own venue**, which
[dev-loop.md](../runbooks/dev-loop.md) section 1 has owned since the suite
created `/mnt/vendor` and CI judged whatever the host held.

## Commands

| command | what it does |
|---|---|
| `python3 tools/test/lgt.py` | the loop (`make test` is the same) |
| `python3 tools/test/lgt.py gate` | `make check`, then the contracts |
| `python3 tools/test/lgt.py unit test_a test_b` | these modules, whatever their tier |
| `python3 tools/test/lgt.py contracts` | the real-time contracts alone |
| `python3 tools/test/lgt.py nightly` | the gate, the contracts, the nightly tier |
| `python3 tools/test/lgt.py doctor` | the venue, and what it proves |
| `python3 tools/test/lgt.py report` | per-module wall time against budget, the longest module, the tier budgets |
| `python3 tools/test/lgt.py lint` | the rules' tripwire (`--report` for the audit table) |
| `make unit` | every module of tier `loop` and `gate`, one process each, in flight |
| `make check` | the gate CI runs |

## CI

Three jobs in `.github/workflows/ci.yml`, plus an on-demand `v6-build.yml`
structure check; a new push to a pull request retires its old run:

- **`docs`** - always: the document gates and every module with
  `scope=docs`. A pull request that changed only documents and ledgers stops
  here (changes under `openwrt/` are never `docs_only`).
- **`check`** - `make check`, on every pull request that changed anything
  else, and on every push to `main`. Required.
- **`contracts`** - `lgt contracts` (including `test_uplink_contract_v3`),
  when code, tests or configuration changed. Required, and its own job: a flake
  there must not read as a broken unit suite. A module that fails there is
  rerun once, and the rerun is reported as such - never a silent pass.
- **`nightly`** (workstation on-demand, no GitHub cron) - `lgt nightly` runs
  `make check`, `contracts`, and the `nightly` tier (including
  `test_v6_kernel_profile` for ADR-0065 and `test_fsd_bootdiff`), which require
  `_local/` or cross-build inputs absent on hosted runners.

`push: main` runs the full set whatever changed. The path filters shorten a
pull request's wait; they never decide what `main` is judged by.

## Flakes

A flake is a failure that a rerun of the same tree does not reproduce.

- A contract scenario that flakes twice in seven days leaves the required
  job for `nightly`, with a line in the incident ledger naming it. It comes
  back with a fix to the harness, not a wider threshold.
- A timing assertion holds the contract against a guard band - CI's runner
  is shared, so the band there is the contract times three - and the
  contract's own number is measured by `nightly` and by the boot audit on the
  box. A miss of 15 ms on a one-second contract is not a red `main`.
- CI judges no wall time (2026-12-01). Until then the `check` job widened
  the module budgets by `V5_BUDGET_BAND=2` and the nightly run judged them
  at 1x: the nightly was red four nights running - on 28 and 30 November
  because its second command's `make check` met a leak gate with no terms
  file, on 29 November and 1 December for module budgets alone, with 1067
  and 1131 tests passing and three and six modules a tenth to five seconds
  over theirs. A budget measured on the workstation says what the
  workstation may spend; on a hosted runner the same number measures the
  runner. Every job now runs with `LG_BUDGET=report`, and the measurement
  is still printed and kept.
- A loop or gate module may not flake: it has no clock to flake on. One that
  does is a bug in the test, fixed like any other.

## The audit at every release

Fifteen minutes, before the release's `make check`:

1. `python3 tools/test/lgt.py lint --report` - the audit table. Every
   finding is fixed, deleted, or carries its marker and reason. The count
   goes down or the reason is written down.
2. `python3 tools/test/lgt.py report` - the longest module against the
   budget; a module over budget is sped up, moved to `gate`, or its budget
   is re-measured with a reason.
3. The modules this release touched most, against what they ever caught: a
   module with a long changelog and nothing to its name gives up tests.
4. The record: how many tests this release added, retired, and what the tiers
   cost before and after - in the release notes' evidence line.

## Evidence

(local workstation capture): the three venue measurements
(Windows-native, WSL on `/mnt/d`, WSL on ext4), the CI run statistics and the
19 failures read one by one, and the first `lint --report` audit table.

## See also

[gate-semantics.md](gate-semantics.md) for what no gate can prove,
[dev-loop.md](../runbooks/dev-loop.md) for the ladder and the measured cost
of each rung, [ADR-0045](../adr/0045-test-discipline.md) for the decision
and the alternatives that were not taken.
