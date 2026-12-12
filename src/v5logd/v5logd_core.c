/* v5logd - structured JSON log sink core. */
#define _GNU_SOURCE
#include "v5logd.h"
#include "lg_util.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

int v5_log_normalize(const char *line, struct lg_buf *out)
{
    char err[96];
    struct lg_json *parsed;

    if (line == NULL || out == NULL) {
        return -1;
    }
    if (line[0] == '{') {
        parsed = lg_json_parse(line, err, sizeof(err));
        if (parsed != NULL && parsed->type == LG_JSON_OBJ) {
            lg_json_free(parsed);
            return lg_buf_puts(out, line);
        }
        lg_json_free(parsed);
        /* Malformed JSON is kept as text rather than dropped. */
    }
    {
        char stamp[32];
        lg_iso8601(stamp, sizeof(stamp));
        if (lg_buf_putf(out, "{\"ts\":\"%s\",\"ts_ms\":%llu,\"level\":\"info\","
                            "\"src\":\"socket\",\"msg\":",
                        stamp, lg_now_ms()) != 0 ||
            lg_buf_put_json_string(out, line) != 0 ||
            lg_buf_putc(out, '}') != 0) {
            return -1;
        }
    }
    return 0;
}

int v5_log_alert_json(struct lg_buf *out, const char *event, unsigned long long free_bytes,
                      unsigned long long min_free, unsigned long long latency_ms)
{
    char stamp[32];

    if (out == NULL || event == NULL) {
        return -1;
    }
    lg_iso8601(stamp, sizeof(stamp));
    return lg_buf_putf(out,
                       "{\"schema\":\"v5.log.v1\",\"ts\":\"%s\",\"ts_ms\":%llu,"
                       "\"level\":\"alert\",\"src\":\"v5logd\",\"pid\":%ld,\"event\":",
                       stamp, lg_now_ms(), (long)getpid()) != 0 ||
           lg_buf_put_json_string(out, event) != 0 ||
           lg_buf_putf(out, ",\"free_bytes\":%llu,\"min_free\":%llu,\"latency_ms\":%llu}",
                       free_bytes, min_free, latency_ms) != 0
               ? -1
               : 0;
}

const char *v5_log_level(const char *json)
{
    struct lg_json *parsed;
    char err[64];
    const char *level;
    const char *canonical = "other";

    if (json == NULL) {
        return "info";
    }
    parsed = lg_json_parse(json, err, sizeof(err));
    if (parsed == NULL || parsed->type != LG_JSON_OBJ) {
        lg_json_free(parsed);
        return "info";
    }
    level = lg_json_get_str(parsed, "level", "info");
    if (strcasecmp(level, "debug") == 0) {
        canonical = "debug";
    } else if (strcasecmp(level, "info") == 0) {
        canonical = "info";
    } else if (strcasecmp(level, "warn") == 0 || strcasecmp(level, "warning") == 0) {
        canonical = "warn";
    } else if (strcasecmp(level, "error") == 0 || strcasecmp(level, "err") == 0) {
        canonical = "error";
    } else if (strcasecmp(level, "alert") == 0) {
        canonical = "alert";
    } else if (strcasecmp(level, "crit") == 0 || strcasecmp(level, "critical") == 0) {
        canonical = "crit";
    } else if (strcasecmp(level, "fatal") == 0) {
        canonical = "fatal";
    }
    lg_json_free(parsed);
    return canonical;
}

int v5_log_is_important(const char *json)
{
    const char *level = v5_log_level(json);

    return strcmp(level, "warn") == 0 || strcmp(level, "error") == 0;
}

int v5_log_is_critical(const char *json)
{
    const char *level = v5_log_level(json);

    return strcmp(level, "alert") == 0 || strcmp(level, "crit") == 0 ||
           strcmp(level, "fatal") == 0;
}

/* --- the kernel ring ------------------------------------------------------ */

int v5_logd_kmsg_parse(char *line, struct v5_kmsg_record *out)
{
    char *p = line;
    char *semi;
    char *end;
    unsigned long long v;

    if (line == NULL || out == NULL) {
        return -1;
    }
    /* The byte that marks a record from userspace. */
    if (*p == '\001') {
        p++;
    }
    semi = strchr(p, ';');
    if (semi == NULL || !isdigit((unsigned char)*p)) {
        return -1;
    }
    errno = 0;
    v = strtoull(p, &end, 10);
    /* 0..7 is the kernel's own scale; 8..15 is the same level with the
     * LOG_USER bit - a record written to /dev/kmsg by a process reads back
     * that way (measured on the box 2026-12-06: `<3>text` reads as 11). */
    if (end == p || *end != ',' || v > 15 || end > semi) {
        return -1;
    }
    out->level = (int)(v & 7U);
    p = end + 1;
    v = strtoull(p, &end, 10);
    if (end == p || *end != ',' || end > semi) {
        return -1;
    }
    out->seq = v;
    p = end + 1;
    v = strtoull(p, &end, 10);
    out->ts_us = end == p ? 0 : v; /* "-" or empty: a record that carries no time */
    if (end == p && *p == '-') {
        end = p + 1;
    }
    if (end != semi) {
        /* a flags field, letters and dashes, up to the text */
        if (*end != ',' || strspn(end + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-") !=
                              (size_t)(semi - end - 1)) {
            return -1;
        }
    }
    out->text = semi + 1;
    out->text_len = strlen(out->text);
    return 0;
}

void v5_logd_kmsg_scan_init(struct v5_kmsg_scan *sc, char *buf, size_t len)
{
    memset(sc, 0, sizeof(*sc));
    sc->buf = buf;
    sc->len = len;
}

int v5_logd_kmsg_next(struct v5_kmsg_scan *sc, struct v5_kmsg_record *out)
{
    char *line;
    char *nl;
    struct v5_kmsg_record rec;

    if (sc == NULL || out == NULL || sc->buf == NULL) {
        return 0;
    }
    if (sc->pos >= sc->len) {
        return 0;
    }
    nl = memchr(sc->buf + sc->pos, '\n', sc->len - sc->pos);
    if (nl == NULL) {
        return -1; /* the last line is not whole yet */
    }
    *nl = '\0';
    line = sc->buf + sc->pos;
    sc->pos = (size_t)(nl - sc->buf) + 1;
    memset(&rec, 0, sizeof(rec));
    if (v5_logd_kmsg_parse(line, &rec) == 0) {
        sc->open = 1;
        sc->head.level = rec.level;
        sc->head.seq = rec.seq;
        sc->head.ts_us = rec.ts_us;
        *out = rec;
        return 1;
    }
    if (sc->open) {
        /* a later line of the record above it: the kernel writes one record
         * with newlines in it as several lines, one head */
        rec = sc->head;
        rec.cont = 1;
    } else {
        rec.level = -1;
    }
    rec.text = line;
    rec.text_len = strlen(line);
    *out = rec;
    return 1;
}

const char *v5_logd_kmsg_level(int klevel)
{
    switch (klevel) {
    case 0:
    case 1:
    case 2:
        return "crit";
    case 3:
        return "error";
    case 4:
        return "warn";
    default:
        return NULL;
    }
}

/* What the kernel prints when it has hit a bug: the lines an oops, a BUG, a
 * WARN, a panic, an OOM kill or a hung task opens with. Matched as fixed
 * text, not by level: this kernel records an unprefixed message at debug. */
static const char *const kmsg_triggers[] = {
    "Oops", "Kernel panic", "kernel BUG", "BUG:", "WARNING:", "Internal error",
    "Unable to handle kernel", "Attempted to kill init", "usercopy:",
    "list_del corruption", "list_add corruption", "Bad page state",
    "stack-protector", "soft lockup", "hard LOCKUP", "detected stall",
    "INFO: task", "Out of memory", "oom-kill", "Killed process", "Call trace:",
    "unhandled signal", "Unhandled fault", "SError", "Hardware Error",
    "refcount_t", NULL
};

int v5_logd_kmsg_is_trigger(const char *text)
{
    if (text == NULL) {
        return 0;
    }
    for (int i = 0; kmsg_triggers[i] != NULL; i++) {
        if (strstr(text, kmsg_triggers[i]) != NULL) {
            return 1;
        }
    }
    return 0;
}

int v5_logd_kmsg_is_end(const char *text)
{
    return text != NULL && strstr(text, "---[ end ") != NULL;
}

int v5_logd_kmsg_decide(struct v5_logd_kmsg *st, const struct v5_kmsg_record *rec,
                        unsigned long long now_ms, const char **level, int *ctx)
{
    const char *lv;

    if (st == NULL || rec == NULL || level == NULL || ctx == NULL) {
        return 0;
    }
    *level = NULL;
    *ctx = 0;
    /* A head at or before the cursor was handled; so was every line of its
     * record, which carries the same seq - so a continuation below the cursor
     * is a replay too (keeping those re-wrote every SUBSYSTEM=/DEVICE= pair
     * of the boot on each sink restart, measured on the box 2026-12-06). A
     * continuation AT the cursor stays: the head may have been the last thing
     * this pass handled, and its tail is still owed. */
    if (st->have_cursor && (rec->seq < st->cursor || (!rec->cont && rec->seq == st->cursor))) {
        return 0; /* an earlier sink in this boot already handled it */
    }
    if (v5_logd_kmsg_is_trigger(rec->text)) {
        /* A signature takes its context with it: the trace, the registers. */
        st->ctx_left = V5_LOGD_KMSG_CTX_MAX;
        lv = "crit";
    } else if (st->ctx_left > 0) {
        st->ctx_left--;
        lv = "crit";
        *ctx = 1;
        if (v5_logd_kmsg_is_end(rec->text)) {
            st->ctx_left = V5_LOGD_KMSG_CTX_TAIL;
        }
    } else {
        lv = v5_logd_kmsg_level(rec->level);
    }
    if (lv == NULL) {
        return 0;
    }
    if (st->window_ms == 0 || now_ms - st->window_ms >= 1000ULL) {
        st->window_ms = now_ms;
        st->window_lines = 0;
    }
    if (st->window_lines >= V5_LOGD_KMSG_RATE) {
        st->suppressed++;
        return -1;
    }
    st->window_lines++;
    *level = lv;
    return 1;
}

unsigned v5_logd_kmsg_suppressed(struct v5_logd_kmsg *st, unsigned long long now_ms)
{
    unsigned n;

    if (st == NULL || st->suppressed == 0 || st->window_ms == 0 ||
        now_ms - st->window_ms < 1000ULL) {
        return 0;
    }
    n = st->suppressed;
    st->suppressed = 0;
    return n;
}

void v5_logd_kmsg_advance(struct v5_logd_kmsg *st, unsigned long long seq)
{
    if (st == NULL) {
        return;
    }
    if (!st->have_cursor || seq > st->cursor) {
        st->cursor = seq;
        st->have_cursor = 1;
    }
}

int v5_logd_cursor_parse(const char *text, const char *boot_id, unsigned long long *seq)
{
    char word[64];
    unsigned long long v;

    if (text == NULL || boot_id == NULL || boot_id[0] == '\0' || seq == NULL) {
        return 0;
    }
    if (sscanf(text, "%63s %llu", word, &v) != 2 || strcmp(word, boot_id) != 0) {
        return 0;
    }
    *seq = v;
    return 1;
}

int v5_logd_cursor_format(char *out, size_t outsz, const char *boot_id, unsigned long long seq)
{
    int n = out == NULL ? -1 : snprintf(out, outsz, "%s %llu\n", boot_id != NULL ? boot_id : "", seq);

    return n < 0 || (size_t)n >= outsz ? -1 : 0;
}

/* --- retention by severity ------------------------------------------------ */

int v5_logd_retention_days(const char *level)
{
    if (level == NULL) {
        return 0;
    }
    if (strcmp(level, "warn") == 0) {
        return 7;
    }
    if (strcmp(level, "error") == 0) {
        return 14;
    }
    if (strcmp(level, "alert") == 0 || strcmp(level, "crit") == 0 ||
        strcmp(level, "fatal") == 0) {
        return 30;
    }
    return 0;
}

long long v5_logd_line_ts(const char *line, size_t len)
{
    static const char key[] = "\"ts\"";
    const char *p;
    const char *end;
    char ts[32];
    size_t n = 0;
    long long epoch;

    if (line == NULL) {
        return -1;
    }
    p = lg_mem_find(line, len, key);
    if (p == NULL) {
        return -1;
    }
    end = line + len;
    p += sizeof(key) - 1;
    /* A producer's own JSON is stored as it sent it: the separator may be
     * followed by a space, as most languages' encoders write it. */
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    if (p >= end || *p != ':') {
        return -1;
    }
    p++;
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    if (p >= end || *p != '"') {
        return -1;
    }
    p++;
    while (p < end && n + 1 < sizeof(ts) && *p != '"') {
        ts[n++] = *p++;
    }
    ts[n] = '\0';
    if (n == 0 || p >= end) {
        return -1; /* no closing quote in this line: not a value to judge by */
    }
    epoch = lg_iso8601_epoch(ts);
    return lg_clock_sane(epoch) ? epoch : -1;
}

int v5_logd_line_expired(const char *line, size_t len, long long now_s, long long follows_s)
{
    long long date;
    long long band;
    char *copy;

    /* The clock the board boots with is not one anything may be judged by. */
    if (line == NULL || len == 0 || !lg_clock_sane(now_s)) {
        return 0;
    }
    date = v5_logd_line_ts(line, len);
    if (date < 0) {
        date = follows_s;
    }
    if (date < 0) {
        return 0;
    }
    /* The level through the reading the routing uses, aliases included. */
    copy = malloc(len + 1);
    if (copy == NULL) {
        return 0;
    }
    memcpy(copy, line, len);
    copy[len] = '\0';
    band = v5_logd_retention_days(v5_log_level(copy));
    free(copy);
    return band > 0 && now_s - date > band * 86400LL;
}

int v5_logd_should_rotate(unsigned long long current_bytes, size_t add_bytes,
                          unsigned long long max_bytes)
{
    if (max_bytes == 0) {
        return 0;
    }
    return current_bytes + (unsigned long long)add_bytes > max_bytes;
}

int v5_logd_disk_low(unsigned long long free_bytes, unsigned long long min_free)
{
    return free_bytes < min_free;
}

const char *v5_logd_disk_state(int free_valid, unsigned long long free_bytes,
                               unsigned long long min_free)
{
    if (!free_valid) {
        return "unknown";
    }
    return v5_logd_disk_low(free_bytes, min_free) ? "critical" : "ok";
}

void v5_logd_stats_json(const struct v5_logd_stats *stats, unsigned long long free_bytes,
                        unsigned long long min_free, char *out, size_t outsz)
{
    snprintf(out, outsz,
             "{\"lines\":%llu,\"bytes\":%llu,\"rotations\":%llu,\"dropped\":%llu,"
             "\"alerts\":%llu,\"bad_writes\":%llu,\"alert_latency_ms\":%llu,"
             "\"truncated\":%llu,\"ingested\":%llu,\"important\":%llu,"
             "\"kmsg\":%llu,\"kmsg_ctx\":%llu,\"kmsg_skipped\":%llu,"
             "\"kmsg_suppressed\":%llu,\"kmsg_overrun\":%llu,"
             "\"critical\":%llu,\"expired\":%llu,"
             "\"free_bytes\":%llu,\"min_free\":%llu}",
             stats->lines, stats->bytes, stats->rotations, stats->dropped,
             stats->alerts, stats->bad_writes, stats->alert_latency_ms,
             stats->truncated, stats->ingested, stats->important,
             stats->kmsg, stats->kmsg_ctx, stats->kmsg_skipped,
             stats->kmsg_suppressed, stats->kmsg_overrun,
             stats->critical, stats->expired,
             free_bytes, min_free);
}
