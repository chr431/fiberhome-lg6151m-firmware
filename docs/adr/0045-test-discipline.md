# ADR-0045: the test discipline - one venue, four tiers, a budget, and ten rules

> Status: **accepted 2026-11-28** by the Lead, on four decisions put to them after
> the day's measurements: the tree stays where it is and `v5t` mirrors it
> into WSL; the loop's budget is 20 s and the gate's 120 s; the real-time
> contracts stay in the required gate behind a guard band; and a tool's host
> test is capped at its refusal path.

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 4 carries the repository governance, the test discipline included, over.

## Context

The suite was 20 days old and had grown in one direction: 39,239 lines,
1,257 test functions added and 15 removed, no module ever deleted. Nothing
counted its time. The loop (`make check-fast`) had cost about 50 s on
2026-11-21 and cost 78 s on a Linux filesystem and 118 s under Windows-native
Python on 2026-11-28, depending only on where it was started; CI's median run over the last 300 was 127 s, and 148 of them fell on
one day. One module, `test_p2_services`, was 94 % of the loop's wall clock
and was not in the slow list - which had been measured on the Windows
workstation and was applied on every host.

The venue decided more than speed. The same tree was red on two modules
under Windows-native Python and green on Linux: a fixture written without
`newline="\n"` carried CRLF, and a test compared `str(path)` with a list of
forward-slash paths. Nineteen of 25 CI failures were read one by one: nine
were timing assertions in that one module on a shared runner (one of them
reddened `main`), about six were venue faults (an exec bit, an import path,
a file descriptor, an undeclared skip), two were tests that read a
workstation's artifacts, and three were the product. The skip ledger had
fourteen entries, all of them venue patches; 22 modules branched on the
platform.

What the tests asserted was often not behaviour. A SHA-256 pinned a Markdown
table. `"c.power_hold_ms = 4000;"` was looked up in a C file's text. A test
held that nothing reads the WPS key, and another that a lamp is driven by
nobody - each a fact about what was not implemented that day, which the
checklist already owns and which the feature's own pull request would have
to delete. The first run of the new lint found 452 such findings.

Three facts about where the suite runs, measured on the same day:

| where | the 15 gates | `make unit` | the loop |
|---|---|---|---|
| WSL, a Linux filesystem | 4.7 s | 83 s | 78 s |
| Windows-native Python | stopped at `toollint` (no `shellcheck`) | 118 s, two false reds | - |
| WSL, in place on `/mnt/d` (9p) | `compile` alone unfinished after 5 min | - | - |

## Decision

1. **One venue is a proof: Linux on a Linux filesystem, with the Python
   `toolchain.lock` pins.** The pin is the row `python-host-tests` (3.12),
   which is CI's runner. `v5t` finds the venue from any shell: started on
   Windows it hands the run to WSL; started on a 9p tree it mirrors the tree
   onto the Linux filesystem first. The mirror carries its own git clone and
   takes its file modes from git; it never writes to the source repository.
   A red anywhere else is not chased.

2. **Four tiers, and each module is in exactly one.** `loop` is
   deterministic and runs on every change; `gate` is what `make check`
   judges; `contracts` are the real-time scenarios; `nightly` needs what only
   a workstation has. The ledger is `tests/TESTS.tsv` - tier, needs, budget,
   scope, one row per module - and it replaces the hand-kept slow, solo and
   skip tables.

3. **Time is a budget.** Each tier has a wall-clock budget (20 s for the
   loop, 120 s for the gate) and each module may have one. Over budget is
   red. The numbers are set from `v5t report`, never from memory, and the
   ledger is their one owner.

   > **Amendment (2026-12-01, the Lead's decision): CI judges no wall
   > time.** A budget protects the developer's own iteration time, so it
   > stays the workstation's tripwire - `v5t`, and `make check` before a
   > merge. A hosted runner spends none of that time: its speed is not
   > ours, it may be very slow, and its wall times do not measure the
   > work - the same tests take different times on runners of different
   > configurations; and the remote runner works beside the developer, in
   > parallel, so its slowness costs no development time. Every CI job
   > therefore runs with `V5_BUDGET=report`: wall times are printed and
   > kept, a module over its budget is a warning, its budget is not its
   > deadline, and only a failed test is red. Until then the `check` job
   > widened the budgets by a band and the nightly run judged them at
   > 1x, and was red on budgets alone. A real-time contract is not a
   > budget and is unchanged: it is a claim about the product, judged
   > behind its guard band in the contracts job and at its own number by
   > the nightly run and the boot audit
   > ([test-discipline](../reference/test-discipline.md), the budget
   > section).

4. **Ten rules for what a test may assert**, owned by
   [test-discipline.md](../reference/test-discipline.md): behaviour and not
   text (R1); invariants and not the present state (R2); no wall clock in
   the loop (R3); a tool's test proves its refusal, a linter's at most five
   (R4); a document join is a gate (R5); one test, one failure (R6); a test
   leaves nothing behind (R7); red first, and the failure named (R8); the
   budget (R9); deleting is part of the discipline (R10). A tool's host test
   is one test - the rule in AGENTS.md section 5 that asked every tool for
   "a host-only test" is narrowed to that.

5. **CI judges by path, `main` is judged whole.** A docs job always runs; a
   pull request that changed only documents stops there; the full `check`
   and the separate `contracts` job run on everything else and on every push
   to `main`; a nightly run takes the gate, the contracts and the nightly
   tier. A new push retires the old run.

## Consequences

- The loop's cost is a number with an owner. At adoption the loop tier still
  held the P2 suite's real-time scenarios, so its budget was 110 s until
  they moved to `contracts`. They moved in the next change, with the GUI
  daemon's socket section and the waitpid() policy's real grace periods, and
  the loop measured 15 s against its budget of 20 s. The gate - `make check`
  and then the contracts - measured 123 s against 150 s: the ledger says so,
  and it is the ledger that comes down, not the habit.
- A real-time contract is judged against a guard band in CI (the contract
  times three on a shared runner) and at its own number by the nightly run
  and by the boot audit. A miss of 15 ms is no longer a red `main`.
- Windows-native Python stops being supported for tests. The platform
  branches, the Windows skip reasons and the WSL plumbing inside the test
  modules are removed; `needs` in the ledger says what a module wants.
- Tests that read `_local/` evidence or a staged build run in `nightly`, on
  the workstation that has them; CI cannot run them, and the ledger says so
  instead of a skip at run time.
- The tool tests shrink. Eleven linters carried 6 to 30 tests each; each
  keeps at most five, chosen for the refusals that were ever worth having.
- The 452 findings are fixed in the order they cost: the clock assertions
  and the split of the P2 suite first, then the absence pins, then the
  source-text pins. Each carries a marker with its reason if it stays.
- The cost figures in [dev-loop.md](../runbooks/dev-loop.md) are re-read
  from `v5t report`; the two documents that described "two gate levels"
  describe four tiers.

## Alternatives

- **Move the repository into the WSL filesystem** and edit it over the
  9p share the other way round. It makes every Windows tool that addresses
  the tree by path - the devkit's serial tools, Git Bash's working directory
  - a special case, to save the mirror's 0.3 s. Not taken.
- **Select tests from the diff.** At this size the whole deterministic tier
  is seconds; selection would buy less than it costs in silent green. Not
  taken; the nightly run of everything is the net under CI's path filters.
- **Run the real-time contracts in `nightly` only.** A clean required job,
  and no protection between a commit and the next night. Not taken: they
  stay required, behind the guard band.
- **Keep Windows-native as a second venue.** Every skip reason, platform
  branch and CRLF fixture is the price of it, and the price was two false
  reds on one day. Not taken.
- **A line or test-count budget.** Both punish the wrong thing: a good
  test and a bad one cost the same to count. Time is what the loop pays;
  time is what is budgeted.
