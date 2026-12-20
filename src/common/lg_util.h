/* Small POSIX helpers. Original code, MIT. */
#ifndef LG_UTIL_H
#define LG_UTIL_H

#include <stddef.h>
#include <sys/types.h>

int lg_mkdir_p(const char *path, mode_t mode);
int lg_write_all(int fd, const void *buf, size_t len);
int lg_atomic_write(const char *dir, const char *name, const char *data, size_t len);
int lg_json_escape(const char *in, char *out, size_t outsz);
void lg_iso8601(char *out, size_t outsz);
int lg_parse_size(const char *text, unsigned long long *out);
/* Base-checked integer parse (accepts strtol leading whitespace, rejects
 * trailing characters, invalid base, and values outside INT_MIN..INT_MAX). */
int lg_parse_int(const char *text, int base, int *out);
/* Leading decimal integer parse for AT/sysfs fields (stops at non-digit,
 * rejects missing digits and overflow outside INT_MIN..INT_MAX). */
int lg_parse_int_prefix(const char *text, int *out);

/* P2 additions. All are additive; existing callers keep their semantics. */
unsigned long long lg_now_ms(void);
unsigned long long lg_mono_ms(void);
int lg_path_join(char *out, size_t outsz, const char *dir, const char *name);
int lg_read_file(const char *path, char *buf, size_t cap, size_t *out_len);
int lg_atomic_write_path(const char *path, const char *data, size_t len);
/* Same rename-with-fsync, with the mode the caller owns (0600 for a credential,
 * 0644 for a document). */
int lg_atomic_write_path_mode(const char *path, const char *data, size_t len, mode_t mode);
int lg_dir_free_bytes(const char *path, unsigned long long *out);
/* Largest UTF-8 prefix of `text` that fits in `max` bytes without splitting a
 * sequence; 0 for invalid leading bytes. Shared by the log producer and sink. */
size_t lg_utf8_prefix(const char *text, size_t max);
/* Whole-file overwrite with no rename: the interface sysfs attributes offer
 * (an LED brightness cannot be rename()d over). */
int lg_write_file(const char *path, const char *buf, size_t len);
/* Capture a child's stdout. The _rc form separates "the child ran" (returns 0,
 * *exit_code carries its exit status) from "the spawn itself failed" (-1):
 * a tool that reports a verdict through its exit code - a status probe exits 1
 * to SAY "not converged" - must not be read as "failed to run" by a caller
 * that also receives the body (measured on the box 2026-11-19: the firewall treated
 * the exit-1 drift answer as a spawn failure and went blind exactly when the
 * drift it exists to repair was present). */
int lg_spawn_capture_rc(const char *const *argv, char *out, size_t outsz,
                        int *exit_code);
/* The same, with the child's stderr on the pipe too: for a helper that
 * explains itself there (the reset daemon's refusals do), so the caller's record
 * carries the reason instead of an empty string. */
int lg_spawn_capture_err(const char *const *argv, char *out, size_t outsz,
                         int *exit_code);
/* Compatibility form: any non-zero child exit reads as -1. */
int lg_spawn_capture(const char *const *argv, char *out, size_t outsz);
char *lg_trim(char *text);
int lg_parse_u64(const char *text, unsigned long long *out);
int lg_is_digits(const char *text);
/* strstr() over n bytes that need not end in a NUL: a modem answer may
 * carry one, and the string functions stop there. NULL when absent. */
const char *lg_mem_find(const char *s, size_t n, const char *needle);
/* Whether the n bytes collected so far end an AT answer with its final result
 * code, and *ok says which: "OK" as the last line or "ERROR" anywhere. The
 * answer comes NUL-terminated and the CRs may follow the code ("OK\r\n\0"),
 * so the code is looked for with the line ends and the NULs trimmed. */
int lg_at_final(const char *s, size_t n, int *ok);

/* The wall clock every retention band is judged against (one fact, shared with
 * the health plane, ADR-0018 rule 7): a board that boots at the epoch has no
 * comparable wall time, and nothing is deleted by age until this says so. */
int lg_clock_sane(long long epoch_s);
/* lg_iso8601's form ("YYYY-MM-DDTHH:MM:SS", a trailing Z allowed) as epoch
 * seconds; -1 when the text is not such a date. */
long long lg_iso8601_epoch(const char *ts);
/* This boot's kernel id (36 characters, "8-4-4-4-12"), or -1 when it cannot be
 * read: what tells a file written in a previous boot from this one's. */
int lg_boot_id(char *out, size_t outsz);

/* The level a producer's unstructured text is recorded at: a line that says it
 * failed is a warn even when the daemon that wrote it has no levels (a
 * supervised child's stderr). Returns "warn" or "info". A counter at zero
 * ("failed=0", "fail 0") is not a failure,
 * and a line that only reports a session ending is not one either. */
const char *lg_log_text_level(const char *line);

/* One row for the incident ledger's intake. The health monitor is the ledger's only
 * writer (it coalesces, rate-limits and expires rows in place), so a component
 * that saw a crash hands it a line on a file the health monitor drains: six tab-separated
 * fields, severity first, the ledger's own row behind the ts/boot/uptime it
 * adds. One line is one append, so writers never interleave; tabs and newlines
 * in a field become spaces and a field is cut rather than refused. */
int lg_incident_intake(const char *path, const char *severity, const char *category,
                       const char *component, unsigned long long duration_ms,
                       const char *evidence_ref, const char *detail);

/* The SSH port that `path` names, or `fallback` when absent or invalid. */
int lg_ssh_port(const char *path, int fallback);

#endif
