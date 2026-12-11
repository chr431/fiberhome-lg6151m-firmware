# ADR-0017: a budget with one owner, enforced at boot and at write time

Status: **accepted 2026-11-16**

> V6 applicability: V5 userspace only - historical for V6; `v5disk`, `configs/storage/classes.tsv` and `storagecheck` are V5 userspace.

## Context

On 2026-11-16 the `/data` partition reported **0 bytes available** to a normal
writer (13,952 of 623,984 blocks free). The device was not broken; it had simply
never had a ceiling. Measured that day, in bytes:

| what | size | how it got there |
|---|---|---|
| `/data/v5/rollback` | 435 MB, 5 entries | one per restore; the oldest was 127 MB of vendor partitions |
| `/data/v5/update` | 188 MB, 32 entries | every upload lane ever used, including `.part` files and probes of 512 KB |
| `/data/v5` boot images | 302 MB, 9 files | every kernel build since alpha.10, 32 MB each |
| `/data/v5/logs` | 59 MB, 119 files | `v5logd` rotates the files it owns; the rest were written by scripts |
| `/data/v5/probe59` | 65 MB | a directory from one investigation |

Three properties made that possible, and each is structural rather than an
accident:

1. **Nothing owned the total.** `v5logd` bounds the files it writes
   (`--max-bytes 1M --keep 3`) and refuses below a watermark
   (`--min-free 64M`), and `v5health` *reports* `disk: low`. Both are per-file
   or observational: neither can reclaim a 32 MB artifact, and neither looks at
   a tree it does not write.
2. **The growth is a side effect of correct work.** Flashing a kernel is
   supposed to leave the previous one; keeping two is a rollback floor, keeping
   nine is an accident of never deleting.
3. **A recorded exception outlived its exception.** The same shape as the
   vendor `iw` in the image: a decision that was right once, with nobody
   holding the other end of it.

## Decision

One budget, one owner, two enforcement points, one gate.

- **The budget** is [`configs/storage/classes.tsv`](../../configs/storage/classes.tsv):
  a reserve, a ceiling for `/data/v5`, the partition size, and one row per
  writer class with a cap, a keep count and an eviction order. The numbers are
  owned by [storage-budget.md](../reference/storage-budget.md); this ADR owns
  only the mechanism.
- **The owner** is `v5disk` (`src/v5disk/`), the only code that deletes:
  `status` (report against the caps), `enforce` (delete what the policy says),
  `claim <class> <size> [--path P]` (make room for a write and refuse it when
  the class or the reserve says no).
- **Enforcement point 1: every boot.** `v5disk.svc` is a oneshot
  (`respawn = never`), so the supervisor runs it once after `rcS` and never
  again. A boot therefore starts from a bounded tree.
- **Enforcement point 2: before a large write.** A tool that is about to put 32
  MB on the device calls `v5disk claim bootimg 32M --path /data/v5/boot-g15.img`.
  The claim evicts inside the class first and refuses when it cannot; the
  `--path` also pins the new file so the next pass cannot delete what was just
  written.
- **The gate** is [`storagecheck.py`](../../tools/check/storagecheck.py), part of
  `make check`: the caps must sum inside the ceiling, the ceiling plus the
  reserve must fit the partition, every class must yield or be counted, and
  **every `/data/v5/<path>` that tracked code names must be a class or an
  explicitly-small writer**. A new unbounded writer fails the build instead of
  filling the disk a release later.

Two safety rules are part of the decision, not implementation detail:

- **A pin is absolute, and a missing list is a fault.** `/data/v5/storage.pin`
  lists paths that are never deleted, whoever wrote them; when the file cannot be
  read, `enforce` and `claim` refuse to delete and exit non-zero rather than
  plan against "nothing is pinned" (added 2026-11-16, when the first image that
  runs `enforce` at boot turned out to be built with nothing creating the file). The rollback floor goes there, because deleting
  the thing that makes a bad release recoverable to save space is not a
  trade-off. A pin that exists only in the page cache is not a pin (added
  2026-11-16, after a pin appended seconds before a power cycle came back as NUL
  bytes and the path was silently unpinned while the tool had said "pinned"):
  the writer fsyncs and parses the list back before reporting success, and the
  parser is one function in `storage_core.c` shared by the loader, the enforcer
  and the writer.
- **`v5disk` only deletes under `/data/`.** A typo in the table cannot reach
  the root filesystem, and a class with `evict_order 0` never yields at all.
- **A file a process still has open is never deleted** (added 2026-11-16, after
  the first real run unlinked three live logs): `v5disk` reads `/proc/*/fd`
  before it plans. The entry still counts against its class, but deleting it
  would free nothing until the holder exits and would hide the content from the
  tree, so no phase may select it.
- **A count limit counts only what the pass may drop** (added 2026-11-16, after
  the second real run deleted a staged image): `keep_newest` is a limit on
  *droppable* entries, not on all entries. A pinned file is retained by someone
  else's decision and an open one by a running process; letting either spend the
  count means that as soon as pinned pictures fill the count, every new arrival
  in that class is deleted at the next boot - measured: `rootfsimg` held 27 MB
  of its 256 MiB cap, two pinned images filled `keep_newest 2`, and the pass
  removed the image that had just been uploaded for flashing.
- **Every deletion is recorded** (added 2026-11-16): the boot pass runs with
  nobody watching and its output went to a supervisor that keeps only the exit
  status, so a deletion could only be discovered by finding a file gone. The
  pass now appends each decision to `/data/v5/logs/v5disk.log`
  ([journal.h](../../src/v5disk/journal.h)), bounded at 256 KiB with one rotated
  predecessor so the record cannot become the growth problem it reports.

## Consequences

- Storage growth now has a schedule as well as a threshold, which is what
  [AGENTS.md](../../AGENTS.md) section 7 asks for: `v5disk enforce` at boot,
  `claim` at every large write, `v5health` still reporting the free-space fact
  every cycle.
- Deletion is automatic, so the table is reviewed like code: changing a cap is
  a reviewed change, and the gate makes the arithmetic explicit.
- The first `enforce` on this device deleted 108 entries and released
  **825 MB** (`/data` from 0 to 680 MB available,
  (local workstation capture)). The largest single deletion
  was a 134 MB p26 dump whose documented twin was pinned; seven paths were
  pinned before the run because they are the only copy of the recovery floor.
  That is why a dry run is a documented first step rather than an optional one,
  and why the pins are part of the decision rather than a file the operator may
  edit ad hoc.
- **Directories are entries.** `probe59` (65 MB) is invisible to any file-only
  rule, so a directory that matches a class glob is counted as a tree and
  deleted as one.

## Alternatives rejected

- **Rely on `v5logd`'s watermark.** It cannot reclaim an artifact it did not
  write, which is 98% of the 1.08 GB measured.
- **A timer.** The image has no cron, and a periodic evictor is a daemon to
  supervise for a job that a boot pass plus a write-time claim already covers.
- **Filesystem quotas.** They need `tune2fs`/project-quota setup on a live
  partition shared with vendor paths, and they fail a write with `EDQUOT`
  rather than making room.
- **"We will clean it up."** Measured: eight days, no cleanup, 0 bytes
  available.
