/* snapshot - the evidence a serious incident leaves behind.
 *
 * Original code, MIT.
 *
 * On 2026-11-23 the box wedged: the GUI's loop stopped at 10:36:56, the
 * health plane said so at 10:37:13, and two and a half hours later the only
 * way back was a reboot. What was left afterwards was the timeline and
 * nothing underneath it - which kernel wait held which task, and in what
 * order they stopped - because a reboot takes the kernel ring with it and no
 * daemon had looked at a stack while the box was still wedged
 * (docs/investigations/wedge-2026-11-23.md).
 *
 * So when a row whose severity is SEV1 or SEV2 enters down, the judge writes
 * one file: every task in an uninterruptible wait with its kernel stack and
 * wchan, and the tail of the kernel ring. It is written beside the incident
 * ledger, inside the ledger's storage class, at most once per gap and only
 * the newest few exist.
 *
 * What this unit reads is what it is given: a /proc root and the kernel
 * ring's path. The ring is /dev/kmsg on the box, handed over by the manifest
 * (ADR-0018 rule 4: the judge opens no device unless it is given one, and
 * that one has no single opener and belongs to no component). A host test
 * supplies a venue for both.
 */
#ifndef V5_SNAPSHOT_H
#define V5_SNAPSHOT_H

#include <stddef.h>

/* The whole snapshot stays under this, whatever the box is doing. */
#define V5_SNAPSHOT_MAX_BYTES (32 * 1024)
/* Only the newest this many exist; the gap keeps a cascade - every row that
 * follows the first one down - from writing more than two in four minutes. */
#define V5_SNAPSHOT_KEEP 6
#define V5_SNAPSHOT_GAP_MS 120000ULL
/* Bounds inside the file: tasks in D state, stack lines per task, and the
 * bytes of kernel ring kept (the ring's tail, whatever its size). */
#define V5_SNAPSHOT_TASKS 24
#define V5_SNAPSHOT_STACK_LINES 24
#define V5_SNAPSHOT_RING_BYTES (8 * 1024)

/* May a snapshot be taken for a row entering down at severity sev (1, 2 or
 * 3), now? have_last/last_ms are the last snapshot this boot. Pure. */
int v5_snapshot_due(int sev, unsigned long long now_ms, int have_last,
                    unsigned long long last_ms);

/* Take it. ledger is the incident ledger's path; the file lands beside it as
 * <ledger>.snapshot-<now_ms, 13 digits> so the names sort by time, written
 * through a temporary and renamed. header opens the file (the row and what it
 * saw). Returns the bytes written, 0 when there is nothing to write to (no
 * ledger path), -1 when the file could not be written. Old snapshots beyond
 * V5_SNAPSHOT_KEEP are unlinked; a failure there does not fail the write. */
long long v5_snapshot_write(const char *ledger, const char *proc_root, const char *ring_path,
                            const char *header, unsigned long long now_ms);

#endif /* V5_SNAPSHOT_H */
