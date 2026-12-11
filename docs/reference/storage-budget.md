# The /data storage budget: what is capped, who enforces it, and how often

> **One sentence:** every writer under `/data/v5` has a class with a cap in
> [configs/storage/classes.tsv](../../configs/storage/classes.tsv);
> [v5disk](../../src/v5disk/v5disk.c) enforces it at boot and refuses a write
> that would break it; [storagecheck.py](../../tools/check/storagecheck.py)
> fails the build when a writer, or the arithmetic, escapes the table. The
> decision is [ADR-0017](../adr/0017-storage-budget.md).

## What this file owns, and what it does not

| Fact | Owner |
|---|---|
| The cap, keep count and eviction order of each class | [configs/storage/classes.tsv](../../configs/storage/classes.tsv) (this page explains them) |
| The reserve, the ceiling and the partition size | same file, first three lines |
| What deletes, and in which order | [src/v5disk/storage_core.c](../../src/v5disk/storage_core.c) |
| The decision and its rejected alternatives | [ADR-0017](../adr/0017-storage-budget.md) |
| The free-space fact a client sees | `v5health` (`health.disk`, `health.free_bytes`) |

## The classes, and why each one exists

| class | what it holds | why it is capped the way it is |
|---|---|---|
| `rollback` | restored partition images, vendor dumps, and since [ADR-0025](../adr/0025-update-chain.md) the pre-update p25+p26 pair | the thing that makes a bad release recoverable, so the newest two stay; everything older is history |
| `update` | upload staging: images, `.part` files, tarballs, and since ADR-0025 the signed update bundle, its extraction, the pending job and the floor state | pure staging; one entry is enough to resume a session. The 192 MiB cap covers the bundle tar (~80 MiB: both padded boot images plus the rootfs) sitting beside its extraction for the moments between verify and apply ([update runbook](../runbooks/update.md)) |
| `bootimg` | `/data/v5/boot-*.img`, 32 MB each | the kernel a flash left behind; three covers current plus two rollbacks |
| `p38boot` | the vendor boot image kept for the floor | one, never rotated by this table |
| `probe` | investigation output (files **and** directories) | regenerable, so the cap is small on purpose |
| `crash` | `/data/v5/crash`: the kernel's records `S05v5logd` archives - panic dumps and console tails | the forensic set (the fourth defect, below): a class of its own, 8 MiB, so the logs pass cannot trim it for the modem logs' sake; a dump is 135 KB |
| `dmesg` | `/data/v5/logs/dmesg*`: the early ring (S05) and the late one (S98) | same set; rotated by count, five boots each, far under 8 MiB |
| `bootlog` | `/data/v5/logs/boot.log*`: `rcS`'s own log | same set; rotated at 256 KiB, 4 MiB is a ceiling |
| `streak` | `/data/v5/logs/panic-streak`: the panic budget's counter ([ADR-0050](../adr/0050-dual-v5-ab-slots.md)) | same set; one line, and it never yields (`evict_order 0`): deleted, the budget cannot reach three |
| `messages` | `/data/v5/logs/messages.log*`: the log sink's window, every level | a class of its own since 2026-12-05 (the sixth defect, below): 2 MiB x 6 in a 14 MiB cap. Kept by size alone, and the first to go when the reserve is short (`evict_order 5`) |
| `important` | `/data/v5/logs/important.log*`: `warn` and `error`, kept 7 and 14 days by the writer ([logging](logging.md)) | same day: 2 MiB x 32 in a 64 MiB cap. The cap is the storm bound, not the expectation (59 lines in days on a healthy box); it yields to the reserve only after the modem logs |
| `critical` | `/data/v5/logs/critical.log*`: `alert`/`crit`/`fatal` - every crash, of a daemon or of the kernel, and an unclean boot - kept 30 days | same day: 2 MiB x 8 in a 16 MiB cap, and it never yields (`evict_order 0`, R1.6: a SEV1 record is not deleted by the plane itself); the cap alone bounds it |
| `logs` | `/data/v5/logs`, what is left: the modem logs, `uplink.log`, the early-boot logs and the disk journal | 64 MiB for three modem logs at 8 MiB with a 1 MiB tail (27 MiB by design), uplink 2 MiB and the journal 0.25 MiB. On the box on 2026-12-05 the class stood at 64,548 KiB of 65,536 with the sink files still in it; they are the three classes above now. `dnsmasq` writes to stderr through `v5super` now, not to a file it holds open (2026-11-22). The directory holds logs and the device-owned `lag_audit.tsv` (`v5webd --lag-file`) only: an operator's capture goes to `/data/archive/`, not beside the logs - 14 such files were moved there on 2026-11-21 (audit A17, hashes in (local workstation capture)). The format and rotation are owned by [logging](logging.md) |
| `incidents` | `/data/v5/incidents.tsv*` | retention is the writer's job (ADR-0018 rule 7: SEV1 90 d, SEV2 30 d, SEV3 7 d), so the class never yields to the reserve (`evict_order 0`) and the 16 MiB cap is the ceiling `v5health`'s own retention and rotation stay under; see [health-plane.md](../archive/reference/health-plane.md). |
| `snapshots` | `/data/v5/incidents.tsv.snapshot-*`: the evidence a SEV1/SEV2 row leaves behind (`incidents.tsv.snap*`) | a class of its own since 2026-12-02 (the fifth defect, below): six files at most, 32 KiB each, the writer keeps only the newest, and neither the ledger nor the snapshots yield to the reserve |

`evict_order` decides who gives up space when the **reserve** is short: the
highest number goes first, and `0` means "never yields". A class with
`evict_order 0` must therefore also carry a `keep_newest` count, or it could
grow to its cap and stay there - the gate refuses that combination as unbounded.

The pin list is `/data/v5/storage.pin`, one absolute path per line, and
`v5disk pin <path>` is what appends to it. **A missing list is not an empty
list:** with no file, `enforce` and `claim` refuse to delete anything and exit
2, and `status` prints the reason, because "nothing is pinned" and "nobody said
what is pinned" are different statements and only one of them is safe. An empty
file means "the list was read and it is empty" and lets the pass run. The list is
device state, not image content: a boot that has never pinned anything has no
floor to protect yet, and the first thing an operator pins is the rollback.

Two kinds of entry are never selected, in either phase: a **pinned** path (the
rollback floor) and a path a process still has **open** - `v5disk` reads
`/proc/*/fd` before it plans, and an open file is counted against its class but
kept. Deleting one frees nothing: the inode lives until the holder exits, the
bytes stay charged to the partition, and the content is gone from the tree.

## The schedule

A threshold without a schedule is a wish, so there are three moments:

1. **Every boot.** `v5disk.svc` is a oneshot service (`respawn = never`): the
   supervisor runs `v5disk enforce` once after `rcS` and never again. A boot
   starts from a tree that fits the budget.
2. **Before every large write.** The tool doing the write calls
   `v5disk claim <class> <size> --path <new-file>`. It makes room *inside the
   class* first, then admits or refuses; the refusal names the rule that said no.
3. **Every health cycle.** `v5health` keeps publishing `health.disk` and
   `health.free_bytes`, so an operator or the GUI sees the reserve going before
   anything refuses a write.

## Using it

    # what is over budget, and by how much
    /usr/sbin/v5disk status

    # what enforce would delete (always look before you delete)
    /usr/sbin/v5disk enforce --dry-run

    # make room for a 32 MB kernel image and pin it
    /usr/sbin/v5disk claim bootimg 32M --path /data/v5/boot-g15.img

    # the rollback floor is never touched, whoever wrote it
    /usr/sbin/v5disk pin /data/v5/rollback/rootfs-alpha.22.sq

    # what the pass did while nobody was watching
    tail -n 20 /data/v5/logs/v5disk.log

The tool refuses to delete anything outside `/data/`, never touches a pinned
path, and counts a directory that matches a class glob as one tree (so
`probe59`, 65 MB, is visible to it).

## The first real run, 2026-11-16

`/data` reported **0 bytes available**. `status` before the run:

| class | before | cap | after |
|---|---|---|---|
| rollback | 435 MB (5 files) | 384 MiB | 301 MB (4 files, 3 pinned) |
| update | 188 MB (32 files) | 128 MiB | 786 KB (1 file) |
| bootimg | 302 MB (9 files) | 128 MiB | 101 MB (3 files, 2 pinned) |
| rootfsimg | 238 MB (20 files) | 256 MiB | 27 MB (2 files, both pinned) |
| probe | 66 MB (3 entries) | 32 MiB | 262 KB (1 file) |
| logs | 59 MB (119 files) | 32 MiB | 33 MB (69 files) |

`enforce` deleted **108 entries and released 825 MB**: `/data` went from
**0 to 680 MB available**, and every class is inside its cap.

What was pinned first, and why it is not negotiable:

| pinned | why |
|---|---|
| `boot-g14.img`, `rootfs-alpha.23.sq` | the artifacts `_local/flash-state.tsv` says slot A holds |
| `boot-g11.img`, `rootfs-alpha.22.sq` | the documented rollback pair |
| `rollback/rootfs_a.pre-p0.2.20261108.bin` | the p26 backup [the bad-rootfs runbook](../runbooks/e2-badrootfs.md) tells you to restore from - **the only copy** |
| `rollback/p25-stock-20261108.img` | the stock p25, only copy |
| `rollback/vendor-partitions-20261109` | the vendor partition snapshot, only copy (it should be pulled to `_local` so the device copy stops being the only one) |

The device was healthy after the run: AP up on the same netdev, bridge and
bearer addresses unchanged, the four supervised processes alive.

Evidence: (local workstation capture).

## Two defects the first run exposed, and what changed, 2026-11-16

Neither came from the test suite; both were visible on the device an hour after
the merge. Both are fixed now, and the fix is part of the mechanism rather than
a one-off cleanup.

**`enforce` deleted files that were open.** Three daemon logs (`v5rpcd.log`,
`v5mdfs.log`, `v5mdboot.log`) were unlinked while their daemons kept writing to
them, and `modem-up.log` was lost outright. The unlinked content disappeared
from the tree and from `du`, and the space could not come back until the daemon
exited - the opposite of the bounded tree this mechanism exists to guarantee.
The budgets also collided: the log guard caps each daemon log at 16 MiB with a
1 MiB tail, so two busy daemons settle near 34 MiB, while the `logs` class
capped the directory at 32 MiB, so `enforce` had to delete something every
boot and mtime ordering could hand it a file that was being written.

What changed: `v5disk` reads `/proc/*/fd` before it plans and marks every
entry a process still holds (`src/v5disk/open_files.c`); the policy counts
those bytes against the class and never selects them, in the cap phase or the
reserve phase. The `logs` cap is 64 MiB, which fits what the guard allows the
writers to hold. A claim that would need an open file's space is refused with
"nothing deletable to drop (N open, M B)" instead of silently doing nothing.

**`v5logd` latched `critical`.** `state.json` carried
`health.logd_disk=critical` and `health.logd_free_bytes=0` while `/data` had
712 MB free, because the alert path was the only writer of those three keys:
the value from the full-disk moment outlived the condition for the life of the
process, and `health.overall` did not fold it in either.

What changed: the disk fact is a value with a transition and a recovery -
`v5_logd_disk_state()` returns `ok`, `critical` or `unknown` (a failed probe
is not a full disk), and one `publish_disk()` writes it whenever it changes,
including the clear. `v5health` reads `health.logd_disk` back from the state it
already parses and folds it: `critical` is `degraded` (a log disk costs log
lines, not service), `unknown` is neither. `health.json` now shows the fact it
folded.

Evidence: (local workstation capture), and the host tests in
`tests/unit/c/test_v5disk.c` and `tests/unit/c/test_open_files.c`.

## The third defect: a pinned pair spent the count, 2026-11-16

The first boot of `alpha.24.dev.1` deleted the image that had just been uploaded
for flashing - `/data/v5/rootfs-alpha.24.dev.1.sq` - while `rootfsimg` held
27 MB of its 256 MiB cap. The cause was a rule, not an accident: `keep_newest 2`
counted **all** entries in the class, the two pinned images
(`rootfs-alpha.22.sq`, `rootfs-alpha.23.sq`) filled the count, and the only
droppable entry was the new one. Every future upload into that class would have
gone the same way, at every boot, with the disk almost empty.

What changed:

- `keep_newest` counts only the entries the pass may drop. A pinned entry is
  retained by someone else's decision and an open one by a running process;
  neither spends the count. The cap still counts their bytes, because the bytes
  really are on the partition.
- Every deletion is recorded in `/data/v5/logs/v5disk.log` (and each decision
  that deletes nothing is recorded too). The file is capped at 256 KiB with one
  rotated predecessor. Before this, the pass ran under a supervisor that keeps
  only the exit status, so a surprise deletion could only be found by noticing a
  file was missing - which is how this one was found.
- **Staging rule until a wall clock exists:** `v5disk pin <path>` the image you
  have just uploaded, before the device next boots. The pass orders entries by
  `mtime`, the device's clock is at the epoch until NTP, and a file written
  in an earlier boot carries a time from that boot's uptime; a pin is the
  only statement that does not depend on the clock.

**And the pin list itself lost a pin.** `v5disk pin` printed "pinned" for a
path appended seconds before a power cycle; after the cut the file came back as
the old lines followed by a block of NUL bytes, and the enforcer saw one pin
fewer - a promise that was only in the page cache, reported as kept. The writer
now repairs a missing trailing newline, `fsync`s before `fclose`, and reads
the list back through the same parser the enforcer uses before it prints
anything (`src/v5disk/pin_file.c`); the parser moved into `storage_core.c` so
there is one definition of a pin line, not three. This is the same lesson
`devput` paid for on 2026-11-14 ("a file written to `/data` must be synced
before the cut"), applied to the one file that decides what is never deleted.

Host tests: `test_keep_newest_ignores_retained` and `test_parse_pin` in
`tests/unit/c/test_v5disk.c`, `tests/unit/c/test_journal.c` and
`tests/unit/c/test_pin_file.c`. Evidence:
(local workstation capture).

## The fourth defect: the oldest-first pass ate the records, 2026-12-02

Found while preparing a drill that reboots the box several times.
`v5disk.log` held the evidence of a pass that ran at boot:

    v5disk: deleted /data/v5/logs/dmesg.log (48385 B, class logs)
    v5disk: deleted /data/v5/logs/dmesg.log.1 (48385 B, class logs)
    v5disk: deleted /data/v5/logs/dmesg.log.2 (48385 B, class logs)
    v5disk: deleted /data/v5/logs/dmesg.log.3 (48385 B, class logs)
    v5disk: deleted /data/v5/logs/pstore (1624014 B, class logs)
    v5disk: freed 1817554 B, reserve 83886080 B, free was 241324032 B

The reserve was not short; this was the cap phase. The `logs` class sits at
its cap (64.4 MB of 67.1 MB over 80 files on the box that day: one modem log
at 21 MB, six sink logs at 2 MB, and the investigation logs of a month), so
the pass trimmed it - oldest first - and the oldest entries are always the
same ones: **a file written before the clock is stepped carries a boot-relative
mtime** (seconds into 1970-01-01), so it is older than every real-time file
in the class, however recent the boot. The early dmesg rings, `boot.log`, and
the archive of the kernel's panic records - the box's only copies of a real
panic, three dump parts and a console tail, 1.6 MB in total - were deleted
while 48 MB of modem logs stayed.
`panic-streak`, the panic budget's counter, was in the same class and was
gone too.

The archive being gone had a second cost: the records stayed in ramoops, so
`S05v5logd` copied them again at every boot and counted them as new panics;
the budget climbed at each boot, and the counter it climbed was deleted before
it could reach three. A slot switch on three stale records was one quiet
reboot away.

What changed:

- Four rows ahead of the `logs` row, one per kind of record: `crash` (the
  archive, moved to `/data/v5/crash`), `dmesg`, `bootlog` and `streak`. Each
  is bounded on its own; they yield to the reserve after the staging classes
  and before the rollback floor, and the counter never yields.
- The rule that reads the table - *the first row in table order whose path is
  the directory and whose glob names the entry wins* - is one function now,
  `v5_store_class_of()` in `storage_core.c`, and a host test holds it against
  the real table: the files a boot writes before the clock is stepped belong
  to their own classes, and no plan ever selects the counter
  (`test_forensic_rows`, `tests/unit/c/test_v5disk.c`).
- `S05v5logd` saves a record once, by content, and releases it from the zone
  ([logging](logging.md)); the script runs whole in a venue
  (`tests/unit/test_pstore_archive.py`).

What did not change: inside the `logs` class the pass is still oldest-first,
so an early-boot log of that class (`usb.log`, `modem-up.log`) goes before
any real-time one when the class is over its cap. A pin remains the one
statement that does not depend on the clock.

The records the pass deleted were pulled read-only before the drill and are
in (local workstation capture) with their
hashes.

## The fifth defect: the live ledger was the oldest entry in its own class, 2026-12-02

Seen in `v5disk.log` at the boot after the drill's trial return, on the image
that still had the old table:

    v5disk: deleted /data/v5/logs/pstore (517 B, class logs)
    v5disk: deleted /data/v5/logs/usb.log (60333 B, class logs)
    v5disk: deleted /data/v5/incidents.tsv (165748 B, class incidents)

The incident ledger - the record of every SEV1/SEV2/SEV3 row - was deleted by
the boot pass, and `v5disk.log` counts 36 lines about that class. The glob
`incidents.tsv*` named the ledger and its six evidence snapshots alike, so
`keep_newest 2` counted seven entries and trimmed to two at every boot; and
the ledger, rewritten by `v5health` at boot before the clock is stepped, had
a boot-relative mtime, so it was the oldest of the seven and the first to go.

What changed: the snapshots are a class of their own (`snapshots`, six at
most, as the writer keeps them), read before the ledger's glob, so the
`incidents` class holds the ledger and its rotation alone and never exceeds
its count. Neither yields to the reserve. `test_ledger_keeps_its_snapshots_out`
holds the real table under the real plan: a ledger written at boot and six
snapshots from real time delete nothing. The same test loads the table through
the device's own parser, which is how a 24-character glob - one past the
struct's limit, and a table the device would have refused to load - was
caught before it reached one.

## The sixth defect: the sink files were next in line, 2026-12-05

Read-only on the box, before the logging round that followed:

    -rw-r-----  1 root root     659661 Dec  5 15:36 messages.log
    -rw-r-----  1 root root    10438 Jan  1  1970 important.log
    -rw-r--r--  1 root root 17102088 Jan  1  1970 v5mdfs.log
    -rw-r--r--  1 root root 16777216 Jan  1  1970 v5mdfs.log.1
    -rw-r--r--  1 root root  8992554 Jan  1  1970 v5mdfs.prevboot.log

The `logs` class stood at 64,548 KiB of its 65,536, with 41 MiB of modem logs
in it and the sink's own twelve MiB; `important.log` - every `warn` and
`error` the box had kept - was 10 KiB with a 1970 mtime, the oldest entry of
the class. One more modem log and the boot pass would have trimmed it, the
same race the fourth defect was, one file further down. Nothing was deleted
that day; this one was caught by reading, not by a loss
((local workstation capture)).

What changed: the sink's three files are classes of their own, read before
the `logs` glob, and the sink keeps them by time as well as by size
([logging](logging.md): 7, 14 and 30 days). The caps add 94 MiB to the sum
(1,350,631,424 B of the 1,610,612,736 ceiling; `storagecheck.py` holds it).
`test_sink_rows` loads the real table through the device's own parser and
runs the real plan: with the `logs` class past its cap and every sink file
stamped 1970, the pass trims the logs class and no sink file; with the
reserve short, the window and the modem logs go first, `warn` and `error`
after them, and a crash record never.

The first build of the round then met the limit that matters and is not a
number in the table: the parser's array held **16** rows and the table has
18. The box's `v5disk` refused the table (`v5disk: more than 16 classes`,
exit 2, found on 2026-12-06 during the round's own on-box verification), so
no class was ever trimmed - and the host loader had cut the extra rows in
silence, which is why the suite was green. The array is 24 now, and the
host loader refuses a table it cannot hold in full.

## What is not covered

- **`/data` outside `/data/v5`.** `a8.sq` (6 MB at the root) and the vendor
  trees are outside the table. If they grow, they need their own class.
- **Nested paths inside a class.** A class owns its directory; a second class
  may not claim a subdirectory of another.
- **The p25/p26/p39 partitions.** They are fixed-size and flashed, not grown.
- **A writer that names no `/data/v5` path in tracked code** (an operator's
  shell one-liner) is only caught at the next boot's `enforce`.
