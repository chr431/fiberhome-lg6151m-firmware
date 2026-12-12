/* v5logd - structured JSON log sink.
 *
 * Unix socket line sink, JSON lines on disk, bounded rotation, write-ahead
 * free-space guard, post-write size check, and a bounded alert path: a low
 * disk condition must reach the alert file and v5state within 2 seconds of
 * detection, independent of incoming traffic.
 *
 * Three sinks, by severity. messages.log is the window: everything, bounded
 * by size. important.log (warn, error) and critical.log (alert, crit, fatal)
 * are additionally kept for a number of days each - seven, fourteen, thirty -
 * so an error or a crash is still there when somebody comes to look, which
 * a size-bounded window alone never promised.
 *
 * The sink follows the kernel ring as well (--kmsg, given by the manifest and
 * by S05): err and worse as they happen, and a kernel crash with its trace.
 * The ring on the box holds twelve minutes (measured 2026-12-05), so before
 * this a kernel error existed only until the next boot.
 */
#define _GNU_SOURCE
#include "v5logd.h"
#include "lg_ipc.h"
#include "lg_util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_CLIENTS 8
/* The producer caps a message at 1536 bytes (lg_ipc), so 4096 holds the whole
 * v5.log.v1 envelope with room for a foreign producer's longer line; a line
 * that still does not fit is counted and cut, never silently dropped. */
#define MAX_LINE 4096
#define REPLY_MAX 1024
#define IMPORTANT_NAME "important.log"
#define CRITICAL_NAME "critical.log"
/* Where the follower has read the ring to, this boot. It sits in the dmesg
 * class's glob on purpose: the rings S05 and S98 save and this file are one
 * record, and the logs class is the one the boot pass trims. */
#define CURSOR_NAME "dmesg.cursor"
#define SPOOL_BYTES_MAX (1024U * 1024U)
/* kmsg reads per pass of the loop: a kernel in a storm may not starve the
 * socket clients; the next pass reads the rest. */
#define KMSG_READS_PER_PASS 128
/* What one read may hand over: the device gives a record a read (a record is
 * at most 1024 bytes and its head), a pipe gives what it holds. */
#define KMSG_BUF 8192
#define RETENTION_PERIOD_MS (24ULL * 3600ULL * 1000ULL)
/* One ledger row a minute for kernel crash signatures: a storm of oopses is
 * one incident until a minute says otherwise. */
#define INTAKE_GAP_MS 60000ULL

struct client {
    int fd;
    char buf[MAX_LINE];
    size_t len;
    int no_reply;      /* V5 STREAM: payload lines are not acknowledged */
    int discarding;    /* an over-long line is being drained to its newline */
};

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--log-dir DIR] [--socket PATH] [--max-bytes N] [--keep N]\n"
            "          [--keep-important N] [--keep-critical N] [--min-free N]\n"
            "          [--alert-file PATH] [--state-socket PATH] [--kmsg PATH]\n"
            "          [--intake PATH] [--init-only] [--version]\n"
            "  Plain lines become v5.log.v1 envelopes; JSON objects pass through.\n"
            "  warn/error lines are also kept in " IMPORTANT_NAME " (7 and 14 days),\n"
            "  alert/crit/fatal in " CRITICAL_NAME " (30 days).\n"
            "  --kmsg names the kernel ring to follow: err and worse are kept as\n"
            "  they are printed, and a kernel crash with its trace.\n"
            "  --intake names the incident ledger's intake, for kernel crashes.\n"
            "  In-band commands: V5 PING | V5 STATS | V5 STREAM | V5 QUIT.\n"
            "  Lines spooled beside the socket while the sink was down are\n"
            "  ingested on the next start.\n",
            argv0);
}

static int send_line(int fd, const char *text)
{
    if (lg_write_all(fd, text, strlen(text)) != 0) {
        return -1;
    }
    return lg_write_all(fd, "\n", 1);
}

static int rotate(const char *dir, const char *name, unsigned keep)
{
    char src[512];
    char dst[512];

    for (unsigned i = keep - 1; i > 0; i--) {
        if (snprintf(src, sizeof(src), "%s/%s.%u", dir, name, i - 1) >= (int)sizeof(src) ||
            snprintf(dst, sizeof(dst), "%s/%s.%u", dir, name, i) >= (int)sizeof(dst)) {
            return -1;
        }
        (void)rename(src, dst);
    }
    if (snprintf(src, sizeof(src), "%s/%s", dir, name) >= (int)sizeof(src) ||
        snprintf(dst, sizeof(dst), "%s/%s.1", dir, name) >= (int)sizeof(dst)) {
        return -1;
    }
    return rename(src, dst) == 0 || errno == ENOENT ? 0 : -1;
}

/* Append one already-normalized JSON line. Returns 0, or -1 with a reason. */
static int append_json(const char *dir, const char *name, unsigned long long max_bytes,
                       unsigned keep, const char *json, struct v5_logd_stats *stats)
{
    char path[512];
    struct stat st;
    size_t len = strlen(json);
    int fd;
    ssize_t written;

    if (lg_path_join(path, sizeof(path), dir, name) != 0) {
        return -1;
    }
    if (stat(path, &st) == 0 &&
        v5_logd_should_rotate((unsigned long long)st.st_size, len + 1, max_bytes)) {
        if (rotate(dir, name, keep) != 0) {
            stats->dropped++;
            return -1;
        }
        stats->rotations++;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        stats->dropped++;
        return -1;
    }
    /* The line and its terminator are one write. A short write is rolled
     * back to the size the file had before it: a half line without a newline
     * would be glued to the next record and poison every strict JSONL reader.
     * O_APPEND makes the pre-size the write position, so truncate() removes
     * exactly the fragment this attempt left. */
    {
        struct stat before;
        struct iovec iov[2];
        off_t base = (fstat(fd, &before) == 0) ? before.st_size : -1;

        iov[0].iov_base = (void *)json;
        iov[0].iov_len = len;
        iov[1].iov_base = (void *)"\n";
        iov[1].iov_len = 1;
        written = writev(fd, iov, 2);
        if (written != (ssize_t)(len + 1)) {
            stats->bad_writes++;
            stats->dropped++;
            if (base >= 0 && ftruncate(fd, base) != 0) {
                stats->bad_writes++;
            }
            (void)close(fd);
            return -1;
        }
        /* Post-write check against the size this write should have produced,
         * not against the line length - the old form was true for any file
         * that already had content. */
        {
            struct stat after;
            if (fstat(fd, &after) != 0 ||
                (unsigned long long)after.st_size !=
                    (unsigned long long)(base >= 0 ? base : 0) + (unsigned long long)len + 1) {
                stats->bad_writes++;
                stats->dropped++;
                if (base >= 0 && ftruncate(fd, base) != 0) {
                    stats->bad_writes++;
                }
                (void)close(fd);
                return -1;
            }
            stats->bytes = (unsigned long long)after.st_size;
        }
    }
    (void)close(fd);
    stats->lines++;
    return 0;
}

struct logd {
    const char *dir;
    const char *name;
    const char *socket;
    const char *alert_file;
    const char *state_socket;
    unsigned long long max_bytes;
    unsigned long long min_free;
    unsigned keep;
    unsigned keep_important;
    unsigned keep_critical;
    unsigned long long alert_since_ms;
    int alert_active;
    unsigned long long last_alert_ms;
    unsigned long long free_bytes;
    int free_valid;
    char disk_state[16];                       /* what the bus last heard from us */
    char disk_event[16];
    int disk_dirty;                            /* last publish failed; retry */
    char spool_dir[192];                       /* <socket dir>/logspool */
    unsigned long long last_pub_lost;
    int loss_published;
    /* the kernel ring: the device the manifest hands over, its fd, the
     * follower's memory and the cursor's flushed value */
    const char *kmsg_path;
    int kmsg_fd;
    int kmsg_armed;            /* polled; disarmed when it polls busy forever */
    int kmsg_idle;
    char *kbuf;                /* what was read; klen is the unfinished tail */
    size_t klen;
    char cursor_path[512];
    struct v5_logd_kmsg kmsg;
    int cursor_dirty;
    int cursor_state;          /* what the load made of the file: 1/0/-1 */
    char cursor_note[96];      /* why it was ignored, when it was */
    char boot_id[40];
    /* the incident ledger's intake, handed over the same way; NULL = none */
    const char *intake;
    unsigned long long last_intake_ms;
    /* retention: when the last pass ran, and whether the clock was sane */
    unsigned long long next_retention_ms;
    int clock_sane;
    struct v5_logd_stats stats;
};

/* One appendix path with its own counters for the copies, so a failed
 * duplicate cannot move the main sink's line/byte numbers. */
static int append_named(struct logd *ld, const char *name, const char *json)
{
    return append_json(ld->dir, name, ld->max_bytes, ld->keep, json, &ld->stats);
}

static int append_tier(struct logd *ld, const char *name, unsigned keep, const char *json,
                       unsigned long long *count)
{
    struct v5_logd_stats scratch;

    memset(&scratch, 0, sizeof(scratch));
    if (append_json(ld->dir, name, ld->max_bytes, keep, json, &scratch) != 0) {
        ld->stats.dropped++;
        return -1;
    }
    (*count)++;
    return 0;
}

/* Every accepted record goes to the main sink; then by level to the sink
 * that keeps it for days: warn and error to important.log, alert and worse
 * to critical.log. Each has its own generations, so neither a noisy info
 * stream nor a storm of warnings can push a crash out of its window. */
static int append_line(struct logd *ld, const char *json)
{
    int rc = append_named(ld, ld->name, json);

    if (rc == 0) {
        if (v5_log_is_important(json)) {
            (void)append_tier(ld, IMPORTANT_NAME, ld->keep_important, json, &ld->stats.important);
        } else if (v5_log_is_critical(json)) {
            (void)append_tier(ld, CRITICAL_NAME, ld->keep_critical, json, &ld->stats.critical);
        }
    }
    return rc;
}

/* Refresh the cached free-space value. The guard must use the last known value
 * (not a per-iteration zero), otherwise a healthy disk looks full. */
static void refresh_free(struct logd *ld)
{
    if (lg_dir_free_bytes(ld->dir, &ld->free_bytes) == 0) {
        ld->free_valid = 1;
    } else {
        ld->free_valid = 0;
    }
}

/* The one place that publishes the disk fact. One attempt per call, retried
 * by the once-a-second tick while it is dirty, so an absent v5state costs at
 * most 300 ms of ingestion rather than the old 2 s spin. Everything that
 * changes the value goes through here, so the fact is a value with a
 * transition and a recovery instead of a latch (ADR-0018 rule 7). */
static void publish_disk(struct logd *ld, const char *value, unsigned long long freeb,
                         const char *event)
{
    char free_text[32];
    const char *keys[3] = { "health.logd_disk", "health.logd_free_bytes", "health.logd_event" };
    const char *values[3];
    unsigned long long now = lg_mono_ms();

    snprintf(ld->disk_state, sizeof(ld->disk_state), "%s", value);
    snprintf(ld->disk_event, sizeof(ld->disk_event), "%s", event);
    if (ld->state_socket == NULL || ld->state_socket[0] == '\0') {
        ld->stats.alert_latency_ms = 0;
        ld->disk_dirty = 1;
        return;
    }
    snprintf(free_text, sizeof(free_text), "%llu", freeb);
    values[0] = value;
    values[1] = free_text;
    values[2] = event;
    /* One bounded attempt per call; the once-a-second loop retries while the
     * fact is dirty. A 2 s blocking loop here would stop log ingestion for
     * the whole alert window and, with no v5state yet, spin against ENOENT. */
    ld->disk_dirty = lg_state_push_many(ld->state_socket, keys, values, 3, 300) != 0;
    ld->stats.alert_latency_ms = lg_mono_ms() - now;
}

static void raise_alert(struct logd *ld, unsigned long long freeb, const char *value,
                        const char *event)
{

    struct lg_buf buf;
    unsigned long long now = lg_mono_ms();
    unsigned long long latency = ld->alert_since_ms != 0 ? now - ld->alert_since_ms : 0;

    ld->stats.alerts++;
    ld->last_alert_ms = now;
    ld->stats.last_alert_ms = now;
    lg_buf_init(&buf);
    if (v5_log_alert_json(&buf, event, freeb, ld->min_free, latency) != 0) {
        lg_buf_free(&buf);
        return;
    }
    /* The alert belongs to the record, not only to tmpfs: /run disappears on
     * reboot, and an operator reading v5ctl logs or the GUI must see the same
     * low-disk moment the alert file carried. */
    (void)append_line(ld, lg_buf_cstr(&buf));
    if (ld->alert_file != NULL && ld->alert_file[0] != '\0') {
        (void)lg_atomic_write_path(ld->alert_file, lg_buf_cstr(&buf), buf.len);
    }
    publish_disk(ld, value, freeb, event);
    fprintf(stderr, "v5logd: alert %s free=%llu min=%llu latency_ms=%llu\n",
            event, freeb, ld->min_free, latency);
    lg_buf_free(&buf);
}


/* The spool lives beside the socket, so a host-test venue and the box derive
 * the same directory without a second configuration knob. */
static void set_spool_dir(struct logd *ld, const char *socket_path)
{
    const char *slash = strrchr(socket_path, '/');

    if (slash == NULL) {
        snprintf(ld->spool_dir, sizeof(ld->spool_dir), "./logspool");
    } else if (slash == socket_path) {
        snprintf(ld->spool_dir, sizeof(ld->spool_dir), "/logspool");
    } else {
        snprintf(ld->spool_dir, sizeof(ld->spool_dir), "%.*s/logspool",
                 (int)(slash - socket_path), socket_path);
    }
}

/* The sink's own lifecycle is a record too: a restart that leaves no line is
 * indistinguishable from a sink that never ran. */
static void log_self(struct logd *ld, const char *level, const char *event,
                     const char *detail)
{
    char stamp[32];
    struct lg_buf b;

    lg_iso8601(stamp, sizeof(stamp));
    lg_buf_init(&b);
    if (lg_buf_putf(&b, "{\"schema\":\"v5.log.v1\",\"ts\":") == 0 &&
        lg_buf_put_json_string(&b, stamp) == 0 &&
        lg_buf_putf(&b, ",\"ts_ms\":%llu,\"level\":\"%s\",\"src\":\"v5logd\","
                        "\"pid\":%ld,\"event\":",
                    lg_now_ms(), level, (long)getpid()) == 0 &&
        lg_buf_put_json_string(&b, event) == 0 &&
        lg_buf_puts(&b, ",\"detail\":") == 0 &&
        lg_buf_put_json_string(&b, detail == NULL ? "" : detail) == 0 &&
        lg_buf_putc(&b, '}') == 0) {
        (void)append_line(ld, lg_buf_cstr(&b));
    }
    lg_buf_free(&b);
}

/* Recover lines a producer spooled while this sink was absent (boot window,
 * restart, low disk). At-least-once: a crash between append and truncate can
 * duplicate a few lines, which is the right side of the trade for a log. */
static void ingest_spool(struct logd *ld)
{
    DIR *dir;
    struct dirent *de;
    int files = 0;

    if (ld->spool_dir[0] == '\0' || !ld->free_valid ||
        v5_logd_disk_low(ld->free_bytes, ld->min_free)) {
        return;
    }
    dir = opendir(ld->spool_dir);
    if (dir == NULL) {
        return;
    }
    while ((de = readdir(dir)) != NULL && files < 64) {
        size_t nlen = strlen(de->d_name);
        char path[512];
        struct stat st;
        char *body;
        char *save = NULL;
        char *line;
        int fd;
        ssize_t got;
        int ok = 1;

        if (nlen < 7 || strcmp(de->d_name + nlen - 6, ".jsonl") != 0) {
            continue;
        }
        if (lg_path_join(path, sizeof(path), ld->spool_dir, de->d_name) != 0) {
            continue;
        }
        fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            continue;
        }
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
            (unsigned long long)st.st_size > SPOOL_BYTES_MAX ||
            flock(fd, LOCK_EX) != 0) {
            (void)close(fd);
            continue;
        }
        body = malloc((size_t)st.st_size + 1);
        if (body == NULL) {
            (void)close(fd);
            continue;
        }
        got = read(fd, body, (size_t)st.st_size);
        if (got <= 0) {
            free(body);
            (void)flock(fd, LOCK_UN);
            (void)close(fd);
            continue;
        }
        body[got] = '\0';
        for (line = strtok_r(body, "\n", &save); line != NULL;
             line = strtok_r(NULL, "\n", &save)) {
            struct lg_buf normalized;

            if (line[0] == '\0') {
                continue;
            }
            lg_buf_init(&normalized);
            if (v5_log_normalize(line, &normalized) == 0 &&
                append_line(ld, lg_buf_cstr(&normalized)) == 0) {
                ld->stats.ingested++;
            } else {
                ok = 0;
            }
            lg_buf_free(&normalized);
            if (!ok) {
                break;
            }
        }
        /* Only consume what was fully appended; a failed pass retries and may
         * duplicate the prefix rather than lose the tail. */
        if (ok && got == (ssize_t)st.st_size) {
            if (ftruncate(fd, 0) != 0) {
                ld->stats.bad_writes++;
            }
        }
        free(body);
        (void)flock(fd, LOCK_UN);
        (void)close(fd);
        files++;
    }
    (void)closedir(dir);
}

/* The guard, as one place: 0 appended, -1 refused - and a refusal is counted,
 * so the loss is a published fact rather than a silent zero. */
static int append_guarded(struct logd *ld, const char *json)
{
    if (!ld->free_valid || v5_logd_disk_low(ld->free_bytes, ld->min_free)) {
        ld->stats.dropped++;
        return -1;
    }
    return append_line(ld, json);
}

/* --- the kernel ring ------------------------------------------------------- */

/* The cursor says how far this boot's ring has been read. It is written when
 * a kept line is behind it and never on a timer: a quiet kernel costs no
 * flash writes, and a sink that restarts re-reads only what it did not keep
 * (the ring itself bounds that to its own length). */
static void kmsg_cursor_flush(struct logd *ld)
{
    char text[96];

    if (!ld->cursor_dirty || ld->boot_id[0] == '\0') {
        return;
    }
    if (v5_logd_cursor_format(text, sizeof(text), ld->boot_id, ld->kmsg.cursor) == 0 &&
        lg_atomic_write_path_mode(ld->cursor_path, text, strlen(text), 0640) == 0) {
        ld->cursor_dirty = 0;
    }
}

/* What the load made of the file: 1 loaded, 0 no file, -1 present and not
 * used - this boot's id unreadable, the file unreadable, or not this boot's
 * (the note says which). A file that is not this boot's is not an error the
 * box must shout about, but a cursor that was there and was not used is
 * exactly the kind of silence that cost a day of duplicates on 2026-12-06:
 * the note goes into the record. */
static int kmsg_cursor_load(struct logd *ld)
{
    char text[96];
    unsigned long long seq = 0;
    struct stat st;

    ld->kmsg.cursor = 0;
    ld->kmsg.have_cursor = 0;
    ld->cursor_note[0] = '\0';
    if (stat(ld->cursor_path, &st) != 0) {
        return 0;
    }
    if (ld->boot_id[0] == '\0') {
        snprintf(ld->cursor_note, sizeof(ld->cursor_note), "boot id unreadable");
        return -1;
    }
    if (lg_read_file(ld->cursor_path, text, sizeof(text), NULL) != 0) {
        snprintf(ld->cursor_note, sizeof(ld->cursor_note), "read: %s", strerror(errno));
        return -1;
    }
    if (!v5_logd_cursor_parse(text, ld->boot_id, &seq)) {
        /* The common case: the file is the boot before this one's. Not news,
         * but worth one line at info - a cursor from another boot is the only
         * reason a restart re-reads the ring. */
        snprintf(ld->cursor_note, sizeof(ld->cursor_note), "not this boot's: %.40s", text);
        return -2;
    }
    ld->kmsg.cursor = seq;
    ld->kmsg.have_cursor = 1;
    return 1;
}

/* One kernel record as one v5.log.v1 line. The sink's stamp is the wall
 * clock it read the record at; kts is the kernel's own time since boot, which
 * is the one that still means something in a boot before the clock steps. */
static void kmsg_emit(struct logd *ld, const struct v5_kmsg_record *rec, const char *level,
                      int ctx)
{
    struct lg_buf b;
    char stamp[32];
    char cut[V5_LOG_MAX_PAYLOAD + 1];
    size_t keep = lg_utf8_prefix(rec->text, V5_LOG_MAX_PAYLOAD);
    int ok;

    memcpy(cut, rec->text, keep);
    cut[keep] = '\0';
    lg_iso8601(stamp, sizeof(stamp));
    lg_buf_init(&b);
    ok = lg_buf_putf(&b, "{\"schema\":\"v5.log.v1\",\"ts\":") == 0 &&
         lg_buf_put_json_string(&b, stamp) == 0 &&
         lg_buf_putf(&b, ",\"ts_ms\":%llu,\"level\":\"%s\",\"src\":\"kernel\","
                        "\"klevel\":%d,\"kseq\":%llu,\"kts\":%llu.%06llu,\"msg\":",
                     lg_now_ms(), level, rec->level, rec->seq,
                     rec->ts_us / 1000000ULL, rec->ts_us % 1000000ULL) == 0 &&
         lg_buf_put_json_string(&b, cut) == 0;
    if (ok && keep < rec->text_len) {
        ok = lg_buf_puts(&b, ",\"truncated\":true") == 0;
    }
    if (ok && ctx) {
        ok = lg_buf_puts(&b, ",\"ctx\":true") == 0;
    }
    if (ok && lg_buf_putc(&b, '}') != 0) {
        ok = 0;
    }
    if (!ok) {
        ld->stats.dropped++;
    } else if (append_guarded(ld, lg_buf_cstr(&b)) == 0) {
        ld->stats.kmsg++;
        ld->stats.kmsg_ctx += ctx != 0;
        ld->cursor_dirty = 1;
        /* A crash signature is the ledger's to hear about too, once a minute
         * however many follow: a storm of oopses is one incident. */
        if (v5_logd_kmsg_is_trigger(rec->text) && ld->intake != NULL &&
            (ld->last_intake_ms == 0 || lg_mono_ms() - ld->last_intake_ms >= INTAKE_GAP_MS)) {
            char head[128];

            snprintf(head, sizeof(head), "%.120s", cut);
            (void)lg_incident_intake(ld->intake, "SEV1", "system", "kernel.oops", 0,
                                     "critical.log", head);
            ld->last_intake_ms = lg_mono_ms();
        }
    }
    lg_buf_free(&b);
}

/* Read what the ring holds, a bounded number of reads per pass, so a kernel
 * in a storm cannot starve the socket clients. Returns the lines handled. */
static int kmsg_pump(struct logd *ld)
{
    int seen = 0;

    if (ld->kmsg_fd < 0) {
        return 0;
    }
    if (ld->kbuf == NULL) {
        ld->kbuf = malloc(KMSG_BUF);
        if (ld->kbuf == NULL) {
            ld->stats.dropped++;
            return 0;
        }
    }
    for (int i = 0; i < KMSG_READS_PER_PASS; i++) {
        struct v5_kmsg_scan sc;
        struct v5_kmsg_record rec;
        const char *level;
        int ctx;
        ssize_t n;

        if (ld->klen >= KMSG_BUF) {
            /* A whole buffer without one newline is not the ring: drop it, and
             * count it as what it is. */
            ld->stats.dropped++;
            ld->klen = 0;
        }
        n = read(ld->kmsg_fd, ld->kbuf + ld->klen, KMSG_BUF - ld->klen);
        if (n < 0) {
            if (errno == EPIPE) {
                /* The ring wrapped past this reader: the loss is counted, and
                 * the next record is the oldest one still there. */
                ld->stats.kmsg_overrun++;
                continue;
            }
            break; /* EAGAIN, or the device is gone */
        }
        if (n == 0) {
            break;
        }
        ld->klen += (size_t)n;
        v5_logd_kmsg_scan_init(&sc, ld->kbuf, ld->klen);
        while (v5_logd_kmsg_next(&sc, &rec) == 1) {
            int covered;

            seen++;
            if (rec.level < 0) {
                ld->stats.dropped++;
                continue;
            }
            covered = ld->kmsg.have_cursor && !rec.cont && rec.seq <= ld->kmsg.cursor;
            if (v5_logd_kmsg_decide(&ld->kmsg, &rec, lg_mono_ms(), &level, &ctx) == 1) {
                kmsg_emit(ld, &rec, level, ctx);
            } else if (covered) {
                ld->stats.kmsg_skipped++;
            }
            /* Every record the pass handled, kept or deliberately not, is behind
             * the cursor; only a kept one makes the file worth writing. It
             * moves forward only - the ring replays from its head for every
             * reader, and a record the load already covered must not pull the
             * cursor back to it (measured on the box 2026-12-06: a restarted
             * sink re-kept the whole ring because of exactly that). */
            v5_logd_kmsg_advance(&ld->kmsg, rec.seq);
        }
        /* The scan stops before an unfinished line; that tail waits for the
         * next read at the front of the buffer. */
        if (sc.pos > 0) {
            memmove(ld->kbuf, ld->kbuf + sc.pos, ld->klen - sc.pos);
            ld->klen -= sc.pos;
        }
    }
    return seen;
}

/* --- retention by severity ------------------------------------------------- */

/* One generation of one sink: the lines past their level's band go, and the
 * file is rewritten only when some did - on a quiet box that is at most one
 * rewrite of the oldest generation a day. Returns the lines expired. */
static unsigned long long retention_generation(struct logd *ld, const char *path,
                                               long long now_s)
{
    size_t cap = (size_t)ld->max_bytes + MAX_LINE + 16;
    struct stat st;
    unsigned long long expired = 0;
    unsigned long long kept_len = 0;
    char *body;
    char *kept = NULL;
    size_t *off = NULL;
    long long *next_real = NULL;
    size_t len = 0;
    size_t k = 0;
    int fd;

    if (stat(path, &st) != 0 || st.st_size <= 0) {
        return 0;
    }
    if ((size_t)st.st_size >= cap) {
        cap = (size_t)st.st_size + 1;
    }
    body = malloc(cap);
    if (body == NULL) {
        return 0;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        free(body);
        return 0;
    }
    for (;;) {
        ssize_t got = read(fd, body + len, cap - len - 1);

        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (got == 0) {
            break;
        }
        len += (size_t)got;
        if (len + 1 >= cap) {
            break; /* it grew while being read: another pass will have it */
        }
    }
    (void)close(fd);
    if (len == 0) {
        free(body);
        return 0;
    }

    /* the lines, by offset; a last line without its newline is a line too */
    off = malloc((len / 2 + 2) * sizeof(*off));
    if (off == NULL) {
        free(body);
        return 0;
    }
    off[0] = 0;
    for (size_t i = 0; i < len; i++) {
        if (body[i] == '\n') {
            off[++k] = i + 1;
        }
    }
    if (off[k] != len) {
        off[++k] = len;
    }
    /* k lines: [off[j], off[j + 1]). next_real[j]: the first real date among
     * the lines j..k-1, so a line written before the clock stepped is as old
     * as the first dated line after it. */
    next_real = malloc((k + 1) * sizeof(*next_real));
    kept = malloc(len);
    if (next_real == NULL || kept == NULL) {
        free(off);
        free(next_real);
        free(kept);
        free(body);
        return 0;
    }
    next_real[k] = -1;
    for (size_t j = k; j-- > 0;) {
        long long own = v5_logd_line_ts(body + off[j], off[j + 1] - off[j]);

        next_real[j] = own >= 0 ? own : next_real[j + 1];
    }
    for (size_t j = 0; j < k; j++) {
        size_t line_len = off[j + 1] - off[j];

        if (v5_logd_line_expired(body + off[j], line_len, now_s, next_real[j + 1])) {
            expired++;
            continue;
        }
        memcpy(kept + kept_len, body + off[j], line_len);
        kept_len += line_len;
    }
    free(off);
    free(next_real);
    free(body);
    if (expired == 0) {
        free(kept);
        return 0;
    }
    if (kept_len == 0) {
        (void)unlink(path);
    } else if (lg_atomic_write_path_mode(path, kept, kept_len, 0640) != 0) {
        expired = 0; /* nothing was changed: say so by counting nothing */
    }
    free(kept);
    return expired;
}

/* The bands need a sane wall clock, so the pass waits for one: at the start
 * when the clock is already real, the moment it becomes real (the first NTP
 * answer of a boot steps it there), and then once a day. */
static void retention_pass(struct logd *ld)
{
    long long now_s = (long long)(lg_now_ms() / 1000ULL);
    const char *sinks[2] = { IMPORTANT_NAME, CRITICAL_NAME };
    unsigned keeps[2];
    unsigned long long expired = 0;
    char detail[96];

    ld->next_retention_ms = lg_mono_ms() + RETENTION_PERIOD_MS;
    ld->clock_sane = lg_clock_sane(now_s);
    if (!ld->clock_sane) {
        return;
    }
    keeps[0] = ld->keep_important;
    keeps[1] = ld->keep_critical;
    for (int s = 0; s < 2; s++) {
        char name[64];
        char path[512];

        for (unsigned gen = keeps[s] - 1; gen >= 1; gen--) {
            snprintf(name, sizeof(name), "%s.%u", sinks[s], gen);
            if (lg_path_join(path, sizeof(path), ld->dir, name) == 0) {
                expired += retention_generation(ld, path, now_s);
            }
        }
        if (lg_path_join(path, sizeof(path), ld->dir, sinks[s]) == 0) {
            expired += retention_generation(ld, path, now_s);
        }
    }
    if (expired > 0) {
        ld->stats.expired += expired;
        snprintf(detail, sizeof(detail), "%llu lines past their band", expired);
        log_self(ld, "info", "retention", detail);
    }
}

/* Loss is a fact a consumer can judge, not a number that only exists until
 * someone remembers to ask STATS. Published on change, and once at start so
 * "no loss yet" is distinguishable from "the producer never ran". */
static void publish_loss(struct logd *ld)
{
    /* dropped already contains every refusal, a bad write included;
     * bad_writes stays a separate STATS detail so the two are not summed. */
    unsigned long long lost = ld->stats.dropped + ld->stats.truncated;
    char lost_text[32];
    const char *keys[1] = { "health.logd_lost" };
    const char *values[1];

    if (ld->state_socket == NULL || ld->state_socket[0] == '\0') {
        return;
    }
    /* One key, not two: the fact table's headroom is a reviewed budget
     * (test_state_capacity), and ingested is already in V5 STATS. */
    if (ld->loss_published && lost == ld->last_pub_lost) {
        return;
    }
    snprintf(lost_text, sizeof(lost_text), "%llu", lost);
    values[0] = lost_text;
    if (lg_state_push_many(ld->state_socket, keys, values, 1, 300) == 0) {
        ld->last_pub_lost = lost;
        ld->loss_published = 1;
    }
}


/* One line from a client. Returns 0 when the connection should close. */
static int process_line(struct logd *ld, struct client *cl, char *line, char *reply,
                        size_t replysz)
{
    struct lg_buf payload;

    reply[0] = '\0';
    if (line[0] == '\0') {
        return 1;
    }
    if (!cl->no_reply) {
        if (strcmp(line, "V5 PING") == 0) {
            snprintf(reply, replysz, "OK");
            return 1;
        }
        if (strcmp(line, "V5 QUIT") == 0) {
            snprintf(reply, replysz, "BYE");
            return 0;
        }
        if (strcmp(line, "V5 STREAM") == 0) {
            cl->no_reply = 1;
            snprintf(reply, replysz, "OK stream");
            return 1;
        }
        if (strcmp(line, "V5 STATS") == 0) {
            char stats[900];
            unsigned long long free_now = 0;
            (void)lg_dir_free_bytes(ld->dir, &free_now);
            v5_logd_stats_json(&ld->stats, free_now, ld->min_free, stats, sizeof(stats));
            snprintf(reply, replysz, "OK %s", stats);
            return 1;
        }
    }
    lg_buf_init(&payload);
    if (v5_log_normalize(line, &payload) != 0) {
        snprintf(reply, replysz, "ERR encode");
        ld->stats.dropped++;
    } else if (append_guarded(ld, lg_buf_cstr(&payload)) != 0) {
        snprintf(reply, replysz, "ERR guard");
    } else {
        snprintf(reply, replysz, "OK");
    }
    lg_buf_free(&payload);
    return 1;
}

int main(int argc, char **argv)
{
    struct logd ld;
    const char *socket_arg = NULL;
    char socket_path[108];
    int listen_fd = -1;
    struct client clients[MAX_CLIENTS];
    struct sigaction sa;
    int init_only = 0;
    char *reply = NULL;
    unsigned long long last_disk_check = 0;

    memset(&ld, 0, sizeof(ld));
    ld.dir = "/data/v5/logs";
    ld.name = "messages.log";
    /* Two sinks x 6 generations x 2 MiB = 24 MiB; with the modem logs' 8 MiB
     * cap (3 x 9 MiB), dmesg/boot/uplink/journal the class stays under its
     * 64 MiB (storage-budget.md). The important copy keeps warn/error
     * evidence through a noisy info stream. */
    ld.max_bytes = 2ULL * 1024ULL * 1024ULL;
    ld.min_free = 64ULL * 1024ULL * 1024ULL;
    ld.keep = 6;
    /* The two sinks that keep by days need room for a storm as well: 64 MiB
     * of warn and error is four days at one line a second, 16 MiB of crash
     * records far more than a box should ever write. The classes table
     * (configs/storage/classes.tsv) holds the same numbers. */
    ld.keep_important = 32;
    ld.keep_critical = 8;
    ld.kmsg_fd = -1;
    ld.kmsg_armed = 1;
    ld.alert_file = "/run/v5/logd_alert.json";
    ld.state_socket = "/run/v5/state.sock";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--log-dir") == 0 && i + 1 < argc) {
            ld.dir = argv[++i];
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            socket_arg = argv[++i];
        } else if (strcmp(argv[i], "--max-bytes") == 0 && i + 1 < argc) {
            if (lg_parse_size(argv[++i], &ld.max_bytes) != 0 || ld.max_bytes < 4096) {
                fprintf(stderr, "v5logd: invalid --max-bytes\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--min-free") == 0 && i + 1 < argc) {
            if (lg_parse_size(argv[++i], &ld.min_free) != 0) {
                fprintf(stderr, "v5logd: invalid --min-free\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--keep") == 0 && i + 1 < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 10);
            if (v == 0 || v > 32) {
                fprintf(stderr, "v5logd: invalid --keep\n");
                return 2;
            }
            ld.keep = (unsigned)v;
        } else if ((strcmp(argv[i], "--keep-important") == 0 ||
                    strcmp(argv[i], "--keep-critical") == 0) && i + 1 < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 10);
            if (v == 0 || v > 64) {
                fprintf(stderr, "v5logd: invalid %s\n", argv[i - 1]);
                return 2;
            }
            if (strcmp(argv[i - 1], "--keep-important") == 0) {
                ld.keep_important = (unsigned)v;
            } else {
                ld.keep_critical = (unsigned)v;
            }
        } else if (strcmp(argv[i], "--alert-file") == 0 && i + 1 < argc) {
            ld.alert_file = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            ld.state_socket = argv[++i];
        } else if (strcmp(argv[i], "--kmsg") == 0 && i + 1 < argc) {
            ld.kmsg_path = argv[++i];
        } else if (strcmp(argv[i], "--intake") == 0 && i + 1 < argc) {
            ld.intake = argv[++i];
        } else if (strcmp(argv[i], "--init-only") == 0) {
            init_only = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("v5logd 0.4.0 (v5.log.v1, spool, important and critical sinks, kmsg)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5logd: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (lg_mkdir_p(ld.dir, 0750) != 0) {
        fprintf(stderr, "v5logd: mkdir %s: %s\n", ld.dir, strerror(errno));
        return 1;
    }
    if (init_only) {
        printf("%s/%s\n", ld.dir, ld.name);
        return 0;
    }
    if (socket_arg != NULL) {
        if (snprintf(socket_path, sizeof(socket_path), "%s", socket_arg) >= (int)sizeof(socket_path)) {
            fprintf(stderr, "v5logd: socket path too long\n");
            return 1;
        }
    } else if (snprintf(socket_path, sizeof(socket_path), "/run/v5/log.sock") >= (int)sizeof(socket_path)) {
        fprintf(stderr, "v5logd: socket path too long\n");
        return 1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    {
        char err[160];
        listen_fd = lg_unix_listen(socket_path, 8, err, sizeof(err));
        if (listen_fd < 0) {
            fprintf(stderr, "v5logd: %s\n", err);
            return 1;
        }
    }
    reply = malloc(REPLY_MAX);
    if (reply == NULL) {
        fprintf(stderr, "v5logd: out of memory\n");
        return 1;
    }
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].len = 0;
        clients[i].no_reply = 0;
        clients[i].discarding = 0;
    }
    set_spool_dir(&ld, socket_path);
    (void)lg_mkdir_p(ld.spool_dir, 0750);
    printf("v5logd: dir=%s socket=%s min_free=%llu max_bytes=%llu spool=%s\n",
           ld.dir, socket_path, ld.min_free, ld.max_bytes, ld.spool_dir);
    fflush(stdout);
    /* The kernel ring, when the manifest hands it over (ADR-0018 rule 4: a
     * component reads only the device it is given). Non-blocking, always: the
     * device blocks a reader that has caught up, and a blocked sink is no
     * sink. A ring that cannot be opened costs its lines, not the log. */
    (void)lg_path_join(ld.cursor_path, sizeof(ld.cursor_path), ld.dir, CURSOR_NAME);
    (void)lg_boot_id(ld.boot_id, sizeof(ld.boot_id));
    if (ld.kmsg_path != NULL && ld.kmsg_path[0] != '\0') {
        ld.kmsg_fd = open(ld.kmsg_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (ld.kmsg_fd < 0) {
            char detail[192];

            snprintf(detail, sizeof(detail), "%s: %s", ld.kmsg_path, strerror(errno));
            refresh_free(&ld);
            log_self(&ld, "warn", "kmsg_unavailable", detail);
        } else {
            ld.cursor_state = kmsg_cursor_load(&ld);
        }
    }
    if (ld.cursor_state == -1) {
        log_self(&ld, "warn", "cursor_ignored", ld.cursor_note);
    } else if (ld.cursor_state == -2) {
        log_self(&ld, "info", "cursor_other_boot", ld.cursor_note);
    }
    refresh_free(&ld);
    retention_pass(&ld);
    ingest_spool(&ld);
    {
        char detail[192];

        /* Where the ring was picked up, in the one line a restart leaves. */
        if (ld.kmsg_fd >= 0 && ld.kmsg.have_cursor) {
            snprintf(detail, sizeof(detail), "%s ring=%llu", socket_path, ld.kmsg.cursor);
        } else {
            snprintf(detail, sizeof(detail), "%s ring=none", socket_path);
        }
        log_self(&ld, "info", "sink_start", detail);
    }
    publish_loss(&ld);
    while (!stop_requested) {
        struct pollfd pfds[MAX_CLIENTS + 2];
        int nfds = 1;
        unsigned long long now = lg_mono_ms();
        int timeout = 500;

        if (now - last_disk_check >= 1000) {
            const char *state;

            last_disk_check = now;
            refresh_free(&ld);
            state = v5_logd_disk_state(ld.free_valid, ld.free_bytes, ld.min_free);
            if (strcmp(state, "ok") != 0) {
                if (!ld.alert_active) {
                    ld.alert_active = 1;
                    ld.alert_since_ms = now;
                }
                if (strcmp(state, ld.disk_state) != 0 || ld.stats.alerts == 0 ||
                    now - ld.last_alert_ms >= 60000) {
                    raise_alert(&ld, ld.free_bytes, state,
                                strcmp(state, "critical") == 0 ? "disk_low" : "disk_unknown");
                }
            } else if (ld.alert_active) {
                /* The condition cleared: the fact has to clear with it, or a
                 * consumer keeps reading the last full-disk moment forever. */
                ld.alert_active = 0;
                ld.alert_since_ms = 0;
                publish_disk(&ld, "ok", ld.free_bytes, "cleared");
                fprintf(stderr, "v5logd: disk recovered free=%llu min=%llu\n",
                        ld.free_bytes, ld.min_free);
            } else if (ld.disk_state[0] == '\0') {
                publish_disk(&ld, "ok", ld.free_bytes, "ok");
            }
            if (ld.disk_dirty && ld.state_socket != NULL && ld.state_socket[0] != '\0') {
                publish_disk(&ld, ld.disk_state, ld.free_bytes, ld.disk_event);
            }
            if (ld.kmsg_fd >= 0) {
                /* What the rate limit held back is said once, as a record. */
                unsigned held = v5_logd_kmsg_suppressed(&ld.kmsg, now);

                if (held > 0) {
                    char detail[96];

                    ld.stats.kmsg_suppressed += held;
                    snprintf(detail, sizeof(detail), "%u kernel lines held back by the rate limit",
                             held);
                    log_self(&ld, "warn", "kmsg_suppressed", detail);
                }
                kmsg_cursor_flush(&ld);
                if (!ld.kmsg_armed) {
                    ld.kmsg_armed = 1; /* a device that polled busy: look again */
                    ld.kmsg_idle = 0;
                }
            }
            if (!ld.clock_sane || now >= ld.next_retention_ms) {
                retention_pass(&ld);
            }
            ingest_spool(&ld);
            publish_loss(&ld);
        }
        pfds[0].fd = listen_fd;
        pfds[0].events = POLLIN;
        if (ld.kmsg_fd >= 0) {
            pfds[nfds].fd = ld.kmsg_fd;
            pfds[nfds].events = ld.kmsg_armed ? POLLIN : 0;
            nfds++;
        }
        for (size_t i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                pfds[nfds].fd = clients[i].fd;
                pfds[nfds].events = POLLIN;
                nfds++;
            }
        }
        if (poll(pfds, (nfds_t)nfds, timeout) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ld.kmsg_fd >= 0 && ld.kmsg_armed &&
            (pfds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
            /* A stand-in that polls readable with nothing to read (a FIFO
             * with no writer) must not spin the loop: after a few empty
             * passes the device is left to the once-a-second tick. */
            if (kmsg_pump(&ld) == 0) {
                if (++ld.kmsg_idle >= 3) {
                    ld.kmsg_armed = 0;
                }
            } else {
                ld.kmsg_idle = 0;
            }
        }
        if (pfds[0].revents & POLLIN) {
            for (;;) {
                int cfd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                int placed = 0;
                if (cfd < 0) {
                    break;
                }
                for (size_t i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].fd < 0) {
                        clients[i].fd = cfd;
                        clients[i].len = 0;
                        clients[i].no_reply = 0;
                        clients[i].discarding = 0;
                        placed = 1;
                        break;
                    }
                }
                if (!placed) {
                    (void)send_line(cfd, "ERR busy");
                    (void)close(cfd);
                }
            }
        }
        for (size_t i = 0; i < MAX_CLIENTS; i++) {
            int slot = -1;
            ssize_t n;
            char tmp[MAX_LINE];
            size_t off = 0;

            if (clients[i].fd < 0) {
                continue;
            }
            for (int j = 1; j < nfds; j++) {
                if (pfds[j].fd == clients[i].fd) {
                    slot = j;
                    break;
                }
            }
            if (slot < 0 || !(pfds[slot].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            n = recv(clients[i].fd, tmp, sizeof(tmp), 0);
            if (n <= 0) {
                close(clients[i].fd);
                clients[i].fd = -1;
                clients[i].len = 0;
                continue;
            }
            /* A line that did not fit was counted once and is drained to its
             * newline, so the connection survives and the next record is not
             * glued to the fragment. */
            if (clients[i].discarding) {
                char *nl = memchr(tmp, '\n', (size_t)n);
                if (nl == NULL) {
                    continue;
                }
                off = (size_t)(nl - tmp) + 1;
                clients[i].discarding = 0;
                clients[i].len = 0;
            }
            while (off < (size_t)n) {
                char *nl = memchr(tmp + off, '\n', (size_t)n - off);
                size_t take = nl != NULL ? (size_t)(nl - (tmp + off)) : (size_t)n - off;
                int keep;

                if (clients[i].len + take > sizeof(clients[i].buf) - 1) {
                    ld.stats.truncated++;
                    clients[i].len = 0;
                    if (!clients[i].no_reply) {
                        (void)send_line(clients[i].fd, "ERR line too long");
                    }
                    if (nl != NULL) {
                        off += take + 1;
                        continue;
                    }
                    clients[i].discarding = 1;
                    break;
                }
                memcpy(clients[i].buf + clients[i].len, tmp + off, take);
                clients[i].len += take;
                if (nl == NULL) {
                    off = (size_t)n;
                    break;
                }
                clients[i].buf[clients[i].len] = '\0';
                if (clients[i].len > 0 && clients[i].buf[clients[i].len - 1] == '\r') {
                    clients[i].buf[--clients[i].len] = '\0';
                }
                keep = process_line(&ld, &clients[i], clients[i].buf, reply, REPLY_MAX);
                /* The STREAM command itself is acknowledged before the mode
                 * takes effect; every later payload line is not. */
                if (reply[0] != '\0' &&
                    (!clients[i].no_reply || strcmp(reply, "OK stream") == 0)) {
                    (void)send_line(clients[i].fd, reply);
                }
                clients[i].len = 0;
                off += take + 1;
                if (!keep) {
                    close(clients[i].fd);
                    clients[i].fd = -1;
                    clients[i].len = 0;
                    break;
                }
            }
        }
    }
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0) {
            (void)close(clients[i].fd);
        }
    }
    /* How far the ring was read is worth one write before the sink goes: the
     * next one starts there instead of behind it. */
    kmsg_cursor_flush(&ld);
    if (ld.kmsg_fd >= 0) {
        (void)close(ld.kmsg_fd);
    }
    free(ld.kbuf);
    log_self(&ld, "info", "sink_stop", socket_path);
    (void)close(listen_fd);
    (void)unlink(socket_path);
    free(reply);
    return 0;
}
