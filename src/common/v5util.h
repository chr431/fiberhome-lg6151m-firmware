/* V5 small POSIX helpers. Original code, MIT. */
#ifndef V5UTIL_H
#define V5UTIL_H

#include <stddef.h>
#include <sys/types.h>

int v5_mkdir_p(const char *path, mode_t mode);
int v5_write_all(int fd, const void *buf, size_t len);
int v5_atomic_write(const char *dir, const char *name, const char *data, size_t len);
int v5_json_escape(const char *in, char *out, size_t outsz);
void v5_iso8601(char *out, size_t outsz);
int v5_parse_size(const char *text, unsigned long long *out);

/* P2 additions. All are additive; existing callers keep their semantics. */
unsigned long long v5_now_ms(void);
unsigned long long v5_mono_ms(void);
int v5_path_join(char *out, size_t outsz, const char *dir, const char *name);
int v5_read_file(const char *path, char *buf, size_t cap, size_t *out_len);
int v5_atomic_write_path(const char *path, const char *data, size_t len);
/* Same rename-with-fsync, with the mode the caller owns (0600 for a credential,
 * 0644 for a document). */
int v5_atomic_write_path_mode(const char *path, const char *data, size_t len, mode_t mode);
int v5_dir_free_bytes(const char *path, unsigned long long *out);
/* Largest UTF-8 prefix of `text` that fits in `max` bytes without splitting a
 * sequence; 0 for invalid leading bytes. Shared by the log producer and sink. */
size_t v5_utf8_prefix(const char *text, size_t max);
/* Whole-file overwrite with no rename: the interface sysfs attributes offer
 * (an LED brightness cannot be rename()d over). */
int v5_write_file(const char *path, const char *buf, size_t len);
/* Capture a child's stdout. The _rc form separates "the child ran" (returns 0,
 * *exit_code carries its exit status) from "the spawn itself failed" (-1):
 * a tool that reports a verdict through its exit code - v5nft status exits 1
 * to SAY "not converged" - must not be read as "failed to run" by a caller
 * that also receives the body (measured on the box 2026-11-19: v5fw treated
 * the exit-1 drift answer as a spawn failure and went blind exactly when the
 * drift it exists to repair was present). */
int v5_spawn_capture_rc(const char *const *argv, char *out, size_t outsz,
                        int *exit_code);
/* The same, with the child's stderr on the pipe too: for a helper that
 * explains itself there (v5reset's refusals do), so the caller's record
 * carries the reason instead of an empty string. */
int v5_spawn_capture_err(const char *const *argv, char *out, size_t outsz,
                         int *exit_code);
/* Compatibility form: any non-zero child exit reads as -1. */
int v5_spawn_capture(const char *const *argv, char *out, size_t outsz);
char *v5_trim(char *text);
int v5_parse_u64(const char *text, unsigned long long *out);
int v5_is_digits(const char *text);
/* strstr() over n bytes that need not end in a NUL: a modem answer may
 * carry one, and the string functions stop there. NULL when absent. */
const char *v5_mem_find(const char *s, size_t n, const char *needle);
/* Whether the n bytes collected so far end an AT answer with its final result
 * code, and *ok says which: "OK" as the last line or "ERROR" anywhere. The
 * answer comes NUL-terminated and the CRs may follow the code ("OK\r\n\0"),
 * so the code is looked for with the line ends and the NULs trimmed. */
int v5_at_final(const char *s, size_t n, int *ok);

/* The wall clock every retention band is judged against (one fact, shared with
 * the health plane, ADR-0018 rule 7): a board that boots at the epoch has no
 * comparable wall time, and nothing is deleted by age until this says so. */
int v5_clock_sane(long long epoch_s);
/* v5_iso8601's form ("YYYY-MM-DDTHH:MM:SS", a trailing Z allowed) as epoch
 * seconds; -1 when the text is not such a date. */
long long v5_iso8601_epoch(const char *ts);
/* This boot's kernel id (36 characters, "8-4-4-4-12"), or -1 when it cannot be
 * read: what tells a file written in a previous boot from this one's. */
int v5_boot_id(char *out, size_t outsz);

/* The level a producer's unstructured text is recorded at: a line that says it
 * failed is a warn even when the daemon that wrote it has no levels (a
 * supervised child's stderr). Returns "warn" or "info", the closed vocabulary
 * v5_log_line uses. A counter at zero ("failed=0", "fail 0") is not a failure,
 * and a line that only reports a session ending is not one either. */
const char *v5_log_text_level(const char *line);

/* One row for the incident ledger's intake. v5health is the ledger's only
 * writer (it coalesces, rate-limits and expires rows in place), so a component
 * that saw a crash hands it a line on a file v5health drains: six tab-separated
 * fields, severity first, the ledger's own row behind the ts/boot/uptime it
 * adds. One line is one append, so writers never interleave; tabs and newlines
 * in a field become spaces and a field is cut rather than refused. */
int v5_incident_intake(const char *path, const char *severity, const char *category,
                       const char *component, unsigned long long duration_ms,
                       const char *evidence_ref, const char *detail);

/* The SSH port this box serves. S40ssh publishes it for the probes that must
 * look where dropbear listens - v5wdog's liveness probe and v5probe's banner
 * probe - because the operator can move it (ADR-0050; audit 2026-12-02, finding 5). */
#define V5_SSH_PORT_FILE "/run/v5/ssh.port"
/* The port that file names, or `fallback` when it is absent or names none. */
int v5_ssh_port(const char *path, int fallback);

#endif
