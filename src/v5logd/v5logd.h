/* v5logd - structured JSON log sink core.
 *
 * On-disk format: one JSON object per line ("JSON lines"). A plain text
 * payload is wrapped in an envelope; an already-valid JSON object is passed
 * through unchanged so producers keep control of their own fields.
 */
#ifndef V5LOGD_H
#define V5LOGD_H

#include <stddef.h>

#include "lg_json.h"

#define V5_LOG_MAX_PAYLOAD 1536

/* The kernel ring's storm bound: the lines a second the sink keeps before it
 * starts counting, and the context lines one crash signature takes with it.
 * A kernel that prints faster than this is in trouble the summary line names;
 * the alternative is an unbounded write for as long as it lasts. */
#define V5_LOGD_KMSG_RATE 300U
#define V5_LOGD_KMSG_CTX_MAX 200U
/* What a dump leaves open after its end line. The kernel prints one end line
 * per task of a hung-task dump, and between it and the next signature comes
 * the next task's header - its name and pid. */
#define V5_LOGD_KMSG_CTX_TAIL 4U

struct v5_logd_stats {
    unsigned long long lines;
    unsigned long long bytes;
    unsigned long long rotations;
    unsigned long long dropped;
    unsigned long long alerts;
    unsigned long long bad_writes;
    unsigned long long last_alert_ms;
    unsigned long long alert_latency_ms;
    /* Additive since v5.log.v1: a line the sink had to refuse, a spool line
     * recovered after a sink restart, and the warn/error copies that went to
     * the important sink as well as the main one. */
    unsigned long long truncated;
    unsigned long long ingested;
    unsigned long long important;
    /* The kernel ring (src "kernel"): the lines kept, of which the context
     * that followed a crash signature; the lines the rate limit held back;
     * the records a wrapping ring took while the sink was not reading. Then
     * the crash sink's copies, and the lines the retention bands expired. */
    unsigned long long kmsg;
    unsigned long long kmsg_ctx;
    unsigned long long kmsg_skipped;
    unsigned long long kmsg_suppressed;
    unsigned long long kmsg_overrun;
    unsigned long long critical;
    unsigned long long expired;
};

/* One record of /dev/kmsg: "LEVEL,SEQ,TIMESTAMP[,FLAGS];TEXT". A record with
 * newlines in its text is one record still: only its first line carries the
 * head, and the scan below gives the other lines the same level, seq and time. */
struct v5_kmsg_record {
    int level;                        /* 0..7: the kernel's own scale; -1: a
                                         * line that is no record at all */
    unsigned long long seq;
    unsigned long long ts_us;         /* microseconds since boot */
    const char *text;                 /* into the scanned buffer, NUL-terminated */
    size_t text_len;
    int cont;                         /* a later line of the record before it */
};

/* What the follower remembers between records. */
struct v5_logd_kmsg {
    unsigned long long cursor;        /* everything up to here is recorded or
                                       * deliberately dropped (this boot) */
    int have_cursor;
    unsigned ctx_left;                /* context still owed to the last signature */
    unsigned long long window_ms;     /* the rate limit's one-second window */
    unsigned window_lines;
    unsigned suppressed;              /* held back inside the window */
};

/* A scan over what one read returned. The device gives a record to a read; a
 * pipe gives what it holds - several records, half of one - so the scan walks
 * lines, and an unfinished tail stays for the next read. */
struct v5_kmsg_scan {
    char *buf;
    size_t len;
    size_t pos;                       /* the next line starts here */
    int open;                         /* a record's later lines may follow */
    struct v5_kmsg_record head;       /* that record's level, seq and time */
};

/* Parse one record's head: line is one line of the ring without its newline,
 * NUL-terminated. text points into line; nothing is written. */
int v5_logd_kmsg_parse(char *line, struct v5_kmsg_record *out);
void v5_logd_kmsg_scan_init(struct v5_kmsg_scan *sc, char *buf, size_t len);
/* The next line as a record: 1 = one (a continuation carries its record's
 * head, a line that is neither has level -1); 0 = the buffer is consumed;
 * -1 = the last line is not whole yet, and sc->pos is where it starts. The
 * newline of every line returned is cut. */
int v5_logd_kmsg_next(struct v5_kmsg_scan *sc, struct v5_kmsg_record *out);
/* The v5 level a kernel level is kept at; NULL for the ones not kept. The
 * kernel's default for an unprefixed message is debug (7) on this box, so a
 * register dump or a call trace is not kept by its level - the signature and
 * its capture window below are what keep it. */
const char *v5_logd_kmsg_level(int klevel);
/* A crash signature: what the kernel prints when it has hit a bug. */
int v5_logd_kmsg_is_trigger(const char *text);
/* The line the kernel ends a dump with. */
int v5_logd_kmsg_is_end(const char *text);
/* What the sink does with one record. 1 = keep, at *level (and *ctx = 1 for the
 * context of a signature); 0 = drop (before the cursor, or a level not kept);
 * -1 = held back by the rate limit. A record's later line (cont) is never
 * "before the cursor": its head has already moved the cursor to their seq. */
int v5_logd_kmsg_decide(struct v5_logd_kmsg *st, const struct v5_kmsg_record *rec,
                        unsigned long long now_ms, const char **level, int *ctx);
/* The lines held back by a window that has closed: the count to report once,
 * 0 while there is nothing to report. */
unsigned v5_logd_kmsg_suppressed(struct v5_logd_kmsg *st, unsigned long long now_ms);
/* Move the cursor past a record the pass handled. Forward only: a record the
 * load already covered (the ring replays from its head for every reader) must
 * not pull it back to the head, or a restart re-reads the whole ring. */
void v5_logd_kmsg_advance(struct v5_logd_kmsg *st, unsigned long long seq);
/* The cursor file: "<boot id> <seq>". 1 when text is this boot's cursor. */
int v5_logd_cursor_parse(const char *text, const char *boot_id, unsigned long long *seq);
int v5_logd_cursor_format(char *out, size_t outsz, const char *boot_id,
                          unsigned long long seq);

/* Normalize one payload line into a single JSON line (no trailing newline). */
int v5_log_normalize(const char *line, struct lg_buf *out);
/* Alert record used for the bounded alert path. */
int v5_log_alert_json(struct lg_buf *out, const char *event, unsigned long long free_bytes,
                      unsigned long long min_free, unsigned long long latency_ms);
/* Rotation and watermark decisions are pure so they can be unit tested. */
int v5_logd_should_rotate(unsigned long long current_bytes, size_t add_bytes,
                          unsigned long long max_bytes);
int v5_logd_disk_low(unsigned long long free_bytes, unsigned long long min_free);
/* The level a normalized JSON line carries, or "info" when absent/unknown.
 * The important sink uses it to keep warn/error lines longer. */
const char *v5_log_level(const char *json);
/* The two sinks a line is copied to by level: important.log takes warn and
 * error, critical.log takes alert, crit and fatal - a crash record must not
 * share a window with anything a healthy box prints in a storm. */
int v5_log_is_important(const char *json);
int v5_log_is_critical(const char *json);
/* Retention by severity, in days; 0 for a level with no band (the main
 * sink's window is bounded by size alone). */
int v5_logd_retention_days(const char *level);
/* The date a JSON line's own "ts" names, when it is a real one; -1 when the
 * line was written before the clock was stepped (1970) or carries no date. */
long long v5_logd_line_ts(const char *line, size_t len);
/* Whether one line of a sink generation is past its level's band. A line
 * with no real date is as old as the first real date after it in the file
 * (follows_s, or -1) - lines are appended in order, so it was written no
 * later - and is kept when there is none. Nothing expires while the clock is
 * not sane: that is the state every 1970 line was written in. */
int v5_logd_line_expired(const char *line, size_t len, long long now_s, long long follows_s);
/* The disk fact this daemon owns, as the state bus carries it: "ok",
 * "critical" below the watermark, or "unknown" when the probe itself failed.
 * It is a value, not an edge: the publisher records a transition and a
 * recovery, so a latched "critical" cannot outlive the condition. */
const char *v5_logd_disk_state(int free_valid, unsigned long long free_bytes,
                               unsigned long long min_free);
void v5_logd_stats_json(const struct v5_logd_stats *stats, unsigned long long free_bytes,
                        unsigned long long min_free, char *out, size_t outsz);

#endif
