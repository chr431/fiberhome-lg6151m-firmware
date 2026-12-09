/* journal - a bounded record of what the storage pass decided to delete.
 *
 * Why this exists: lk_flash and the boot-time pass are the two things that
 * write to or delete from /data, and on 2026-11-16 the pass removed a staged
 * image while its own output went to a supervisor that keeps only the exit
 * status. A destructive pass with no record is not reviewable after the fact,
 * and the operator learns about it by finding a file missing.
 *
 * The record must never become the growth problem it exists to report, so it is
 * capped: one rotated predecessor at "<path>.1", so the pair never exceeds
 * 2 * cap bytes, and rotation happens before an append that would cross the cap.
 *
 * Original code, MIT.
 */
#ifndef V5_JOURNAL_H
#define V5_JOURNAL_H

#include <stddef.h>

/* Append one line to |path|. A line longer than the cap is written once and
 * rotated away by the next append rather than refused: losing the record of a
 * single event is worse than one oversized line.
 *
 * Returns 0 when the line is on disk, -1 otherwise (with |err| set when it is
 * not NULL). A journal failure is never a reason to change a deletion decision,
 * so every caller ignores the result and carries on with the deletion it
 * already announced on stdout. */
int v5_journal_append(const char *path, unsigned long long cap_bytes,
                      const char *line, char *err, size_t errsz);

#endif
