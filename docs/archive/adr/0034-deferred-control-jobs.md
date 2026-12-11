# ADR-0034: control applies are forked jobs; the serve loop is the liveness
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0034-deferred-control-jobs.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-21** (Lead; remediates audit A22, which this
round's plan superseded in one point - see Alternatives).

## Context

ADR-0030's control engine runs inside v5webd's single-threaded request
handler: a `POST /api/v1/control/<domain>` stages, checks, installs, applies
and verifies **synchronously**, and the appliers are slow by nature (wan
45 s, modem 40 s, wifi 35 s; `v5wan-apply.sh` even sleeps through a 12 s
convergence wait). Audit A22 measured the consequences: one control POST
pinned all 8 connection slots for up to 45 s - no login (PBKDF2 ~0.29 s per
attempt), no page, no socket call - and ADR-0027's PBKDF2 iteration count is
capped by exactly that blocking. The plane's own liveness fact
(`web.serving`) is latched to "1" while listening, so a loop stuck inside an
applier looked healthy.

The obvious fix - worker threads - is barred by A28: v5webd's static-buffer
culture (`g_ctl`, three `static char doc[CTL_DOC_MAX]`, the rotation buffer)
is a minefield under reentrancy, and clearing it is a far larger change than
the defect.

## Decision

1. **A control apply is a forked job, not a subroutine call.** When the
   engine would run `dom->apply`, v5webd instead forks; the child closes
   every socket, runs the *unmodified* engine (stage/check/install/apply/
   verify/revert/audit), writes `status + body` to a pipe, and `_exit`s.
   Fork's copy-on-write makes every A28 static private to the child: no
   thread culture is adopted and no buffer is cleared.
2. **The connection parks, it does not poll.** The asking connection is
   marked parked: it stops reading, is exempt from the idle sweep, and is
   governed by the job's own deadline (twice the domain's, plus 15 s - the
   backstop for a check+apply+revert chain). When the pipe closes, the loop
   builds the HTTP answer from the child's status and body and delivers it
   on the parked connection. **The contract does not change**: one POST, one
   answer, `v5.control.result.v1` exactly as before (that single-answer
   property is ADR-0030's design value, and why this was chosen over a
   202-and-poll API). The loop serves everything else while the job runs -
   logins, views, the redirect, other domains.
3. **One job per domain.** A second write to a domain with a live job is
   refused with 409 `busy` - the appliers are not concurrency-safe (they
   rewrite the same documents), and the refusal is a named status, not a
   guess. Up to 8 jobs: the 7 domains plus slack.
4. **A client that leaves is not a reason to abort a mutation.** If the
   parked connection dies, the job is orphaned and runs to completion - the
   audit row lands, the document is either in force or reverted; only the
   HTTP answer is dropped.
5. **The serve loop is the liveness.** v5webd touches
   `/run/v5/web.serve` at start and at most every 5 s from the poll loop;
   the registry gains `web.serve` (`age:/run/v5/web.serve lt:15000`), the
   same shape as `bus.snapshot`. A loop that stops turning - in an applier,
   a stuck TLS write, anything - reads unknown within 15 s instead of
   latching "1" for ever. The `web_core` callback contract gains the one
   sentinel this needs: `control_post`/`control_reset` may return
   `*status = 0` with an empty body to say "deferred; the loop owns the
   answer".
6. **The SPA's fetch grows a timeout** (120 s, above the worst backstop):
   a parked answer arriving late must surface as an error, not hang the
   page for ever.

## Consequences

- The GUI stays fully usable during any apply; the audit's A22 scenario
  (login during a wan apply) becomes a host-test contract.
- The PBKDF2 iteration count loses its "it blocks the loop" argument; the
  re-estimate (audit A24) is unblocked and becomes a numbers-first Lead
  decision instead of a structural compromise.
- Process accounting: one fork per control write (also for unchanged
  documents - the cheap paths run in the child so there is exactly one code
  path); the box reaps the child at pipe EOF, deadline or shutdown.
- A daemon restart during a job loses the answer but not the mutation: the
  child is in the daemon's process group, v5super's stop reaps it, and the
  engine's own revert logic keeps the document consistent.
- A28 stays open as culture debt: the fork makes it harmless *for this
  path*; a future threading decision still has to clear the statics.

> **Amendment (2026-11-23, the 10:36 wedge).** Rule 5's row saw the loop
> stop and had no verb, so it stayed stopped for two and a half hours:
> `web.serve` now carries `restart:v5webd`. And "reaps the child at pipe EOF,
> deadline or shutdown" hid a blocking `waitpid()`. A child the kernel holds
> in an uninterruptible wait cannot take the SIGKILL, and the wait then *was*
> the stopped loop - in `run_tool`, in the backstop itself, at pipe EOF. The
> loop now asks without waiting and parks a child that outlives its grace
> ([reap.h](../../../src/v5webd/reap.h)); the backstop bounds the job and itself.
> Which helper it was is not on record: a hung apply writes no audit row
> ([wedge-2026-11-23](../../investigations/wedge-2026-11-23.md)).

## Alternatives

- **202 + job-id polling**: frees the client connection entirely, but turns
  one answer into two, adds an endpoint, rewrites the SPA flow, and breaks
  ADR-0030's "saved and in force are one answer" value. Chosen away - the
  parked connection keeps that value and still frees the *loop*.
- **Worker threads**: barred by A28's reentrancy mines; also the only
  multithreaded loop in a tree of single-threaded event loops.
- **Shrink the deadlines into the freshness window**: the wan applier
  genuinely needs its convergence wait, and even a 12 s block pinned every
  slot; the defect is structural, not a constant.
