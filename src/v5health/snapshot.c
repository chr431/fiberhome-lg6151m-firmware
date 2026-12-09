/* snapshot - the evidence a serious incident leaves behind. Original code,
 * MIT. See snapshot.h. */
#define _POSIX_C_SOURCE 200809L

#include "snapshot.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define SNAPSHOT_PATH 4096
/* The room kept back for the closing note, so a truncated file says so. */
#define SNAPSHOT_RESERVE 64
/* pids looked at per snapshot, and the most read from the ring before the
 * read is given up as "not the tail". */
#define SNAPSHOT_PIDS 4096
#define SNAPSHOT_RING_READ_CAP (4ULL << 20)

struct sink {
    char *buf;
    size_t cap;
    size_t len;
    int truncated;
};

static void put(struct sink *s, const char *text, size_t n)
{
    size_t room = s->cap > s->len ? s->cap - s->len : 0;

    if (n > room) {
        if (room > 0) {
            memcpy(s->buf + s->len, text, room);
            s->len += room;
        }
        s->truncated = 1;
        return;
    }
    memcpy(s->buf + s->len, text, n);
    s->len += n;
}

static void put_text(struct sink *s, const char *text)
{
    put(s, text, strlen(text));
}

static void put_line(struct sink *s, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) {
        put(s, line, (size_t)n >= sizeof line ? sizeof line - 1 : (size_t)n);
    }
}

/* The first lines of a file, at most max_lines of them. */
static void put_lines(struct sink *s, const char *path, size_t max_lines)
{
    char buf[2048];
    size_t lines = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        return;
    }
    while (lines < max_lines) {
        char *p = buf;
        char *end;
        ssize_t n = read(fd, buf, sizeof buf);

        if (n <= 0) {
            break;
        }
        end = buf + n;
        while (p < end && lines < max_lines) {
            char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t l = nl != NULL ? (size_t)(nl - p) + 1 : (size_t)(end - p);

            put(s, p, l);
            lines++;
            p += l;
        }
    }
    close(fd);
}

/* A short leaf as one token: what the file holds, without the newline the
 * kernel ends it with and with nothing unprintable in it. */
static void put_leaf_token(struct sink *s, const char *proc_root, const char *pid,
                           const char *leaf)
{
    char path[SNAPSHOT_PATH];
    char buf[160];
    ssize_t n;
    int fd;

    if (snprintf(path, sizeof path, "%s/%s/%s", proc_root, pid, leaf) >= (int)sizeof path) {
        return;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) {
        return;
    }
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
        n--;
    }
    for (ssize_t i = 0; i < n; i++) {
        buf[i] = (unsigned char)buf[i] < 32 || buf[i] == ' ' ? '?' : buf[i];
    }
    put(s, buf, (size_t)n);
}

/* A task's command line as one line: NULs to spaces, bounded, printable. */
static void put_cmdline(struct sink *s, const char *proc_root, const char *pid)
{
    char path[SNAPSHOT_PATH];
    char buf[256];
    size_t i;
    ssize_t n;
    int fd;

    put_text(s, " cmd=");
    if (snprintf(path, sizeof path, "%s/%s/cmdline", proc_root, pid) >= (int)sizeof path) {
        put_text(s, "?");
        return;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        put_text(s, "[kernel thread]");
        return;
    }
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) {
        put_text(s, "[kernel thread]");
        return;
    }
    for (i = 0; i < (size_t)n; i++) {
        buf[i] = buf[i] == '\0' ? ' ' : (unsigned char)buf[i] < 32 ? '?' : buf[i];
    }
    if (buf[n - 1] == ' ') {
        n--;
    }
    put(s, buf, (size_t)n);
}

/* The state letter of /proc/<pid>/stat, 0 when it cannot be read. The name
 * in parentheses may hold spaces, so the state is what follows the last ')'. */
static char task_state(const char *proc_root, const char *pid)
{
    char path[SNAPSHOT_PATH];
    char buf[1024];
    char *rp;
    ssize_t n;
    int fd;

    if (snprintf(path, sizeof path, "%s/%s/stat", proc_root, pid) >= (int)sizeof path) {
        return 0;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';
    rp = strrchr(buf, ')');
    if (rp == NULL || rp[1] != ' ') {
        return 0;
    }
    return rp[2];
}

static int all_digits(const char *s)
{
    if (*s == '\0') {
        return 0;
    }
    for (; *s != '\0'; s++) {
        if (!isdigit((unsigned char)*s)) {
            return 0;
        }
    }
    return 1;
}

static int pid_cmp(const void *a, const void *b)
{
    long long x = strtoll(*(char *const *)a, NULL, 10);
    long long y = strtoll(*(char *const *)b, NULL, 10);

    return x < y ? -1 : x > y ? 1 : 0;
}

/* Every task in an uninterruptible wait, lowest pid first: its wchan, name,
 * command line and kernel stack. */
static void put_blocked(struct sink *s, const char *proc_root)
{
    char path[SNAPSHOT_PATH];
    DIR *dir;
    struct dirent *e;
    char **pids = NULL;
    size_t n = 0, cap = 0;

    dir = opendir(proc_root);
    if (dir == NULL) {
        put_line(s, "== tasks in D state: none can be listed (%s: %s)\n", proc_root,
                 strerror(errno));
        return;
    }
    while ((e = readdir(dir)) != NULL && n < SNAPSHOT_PIDS) {
        if (!all_digits(e->d_name) || task_state(proc_root, e->d_name) != 'D') {
            continue;
        }
        if (n == cap) {
            size_t grown_cap = cap != 0 ? cap * 2 : 32;
            char **grown = realloc(pids, grown_cap * sizeof *grown);

            if (grown == NULL) {
                break;
            }
            pids = grown;
            cap = grown_cap;
        }
        pids[n] = strdup(e->d_name);
        if (pids[n] != NULL) {
            n++;
        }
    }
    closedir(dir);
    qsort(pids, n, sizeof *pids, pid_cmp);
    put_line(s, "== tasks in D state: %zu%s\n", n,
             n > V5_SNAPSHOT_TASKS ? " (the lowest pids are listed)" : "");
    for (size_t i = 0; i < n && i < V5_SNAPSHOT_TASKS; i++) {
        put_line(s, "== pid %s wchan=", pids[i]);
        put_leaf_token(s, proc_root, pids[i], "wchan");
        put_text(s, " name=");
        put_leaf_token(s, proc_root, pids[i], "comm");
        put_cmdline(s, proc_root, pids[i]);
        put_text(s, "\n");
        if (snprintf(path, sizeof path, "%s/%s/stack", proc_root, pids[i]) < (int)sizeof path) {
            put_lines(s, path, V5_SNAPSHOT_STACK_LINES);
        }
        free(pids[i]);
    }
    free(pids);
}

/* The last keep bytes of the kernel ring. /dev/kmsg answers EAGAIN at the
 * end of what is buffered; a ring bigger than the read cap leaves "not the
 * tail" said out loud rather than shown as if it were. */
static void put_ring_tail(struct sink *s, const char *path, size_t keep)
{
    /* One read is never larger than the window kept, so "this read fills the
     * window" is the whole of the first branch below. */
    char chunk[V5_SNAPSHOT_RING_BYTES];
    char *tail;
    size_t tail_len = 0;
    unsigned long long total = 0;
    int complete = 1;
    int fd;

    if (keep > sizeof chunk) {
        keep = sizeof chunk;
    }

    if (path == NULL || path[0] == '\0') {
        put_text(s, "== kernel ring: not given, not read\n");
        return;
    }
    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        put_line(s, "== kernel ring: none (%s: %s)\n", path, strerror(errno));
        return;
    }
    (void)lseek(fd, 0, SEEK_SET);
    tail = malloc(keep);
    while (tail != NULL) {
        ssize_t n = read(fd, chunk, sizeof chunk);

        if (n <= 0) {
            break;
        }
        total += (unsigned long long)n;
        if ((size_t)n >= keep) {
            memcpy(tail, chunk + n - keep, keep);
            tail_len = keep;
        } else if (tail_len + (size_t)n > keep) {
            size_t drop = tail_len + (size_t)n - keep;

            memmove(tail, tail + drop, tail_len - drop);
            memcpy(tail + tail_len - drop, chunk, (size_t)n);
            tail_len = keep;
        } else {
            memcpy(tail + tail_len, chunk, (size_t)n);
            tail_len += (size_t)n;
        }
        if (total > SNAPSHOT_RING_READ_CAP) {
            complete = 0;
            break;
        }
    }
    close(fd);
    put_line(s, "== kernel ring %s: the last %zu bytes%s\n", path, tail_len,
             complete ? "" : " of a ring too large to read to its end - not its tail");
    if (tail != NULL && tail_len > 0) {
        char *start = tail;
        size_t len = tail_len;

        if (total > tail_len) {
            /* The first line is a fragment unless it began the ring. */
            char *nl = memchr(tail, '\n', tail_len);

            if (nl != NULL) {
                start = nl + 1;
                len = tail_len - (size_t)(start - tail);
            }
        }
        put(s, start, len);
        if (len == 0 || start[len - 1] != '\n') {
            put_text(s, "\n");
        }
    }
    free(tail);
}

static int name_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Only the newest V5_SNAPSHOT_KEEP files named <prefix>* stay. */
static void prune(const char *dir, const char *prefix)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char **names = NULL;
    size_t n = 0, cap = 0;
    size_t plen = strlen(prefix);

    if (d == NULL) {
        return;
    }
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, prefix, plen) != 0) {
            continue;
        }
        if (n == cap) {
            size_t grown_cap = cap != 0 ? cap * 2 : 16;
            char **grown = realloc(names, grown_cap * sizeof *grown);

            if (grown == NULL) {
                break;
            }
            names = grown;
            cap = grown_cap;
        }
        names[n] = strdup(e->d_name);
        if (names[n] != NULL) {
            n++;
        }
    }
    closedir(d);
    qsort(names, n, sizeof *names, name_cmp);
    for (size_t i = 0; n > V5_SNAPSHOT_KEEP && i + V5_SNAPSHOT_KEEP < n; i++) {
        char path[SNAPSHOT_PATH];

        if (snprintf(path, sizeof path, "%s/%s", dir, names[i]) < (int)sizeof path) {
            (void)unlink(path);
        }
    }
    for (size_t i = 0; i < n; i++) {
        free(names[i]);
    }
    free(names);
}

int v5_snapshot_due(int sev, unsigned long long now_ms, int have_last,
                    unsigned long long last_ms)
{
    if (sev < 1 || sev > 2) {
        return 0;
    }
    if (!have_last) {
        return 1;
    }
    return now_ms - last_ms >= V5_SNAPSHOT_GAP_MS ? 1 : 0;
}

long long v5_snapshot_write(const char *ledger, const char *proc_root, const char *ring_path,
                            const char *header, unsigned long long now_ms)
{
    struct sink s;
    char path[SNAPSHOT_PATH];
    char name[SNAPSHOT_PATH];
    char tmp[SNAPSHOT_PATH];
    char *dir = NULL;
    const char *base;
    const char *slash;
    long long result = -1;
    time_t now = time(NULL);
    char stamp[40];
    int fd;

    if (ledger == NULL || ledger[0] == '\0') {
        return 0;
    }
    s.buf = malloc(V5_SNAPSHOT_MAX_BYTES);
    if (s.buf == NULL) {
        return -1;
    }
    s.cap = V5_SNAPSHOT_MAX_BYTES - SNAPSHOT_RESERVE;
    s.len = 0;
    s.truncated = 0;

    stamp[0] = '\0';
    if (now != (time_t)-1) {
        strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
    }
    put_line(&s, "=== v5.health.snapshot.v1 ts=%s boot_ms=%llu\n", stamp, now_ms);
    if (header != NULL) {
        put_text(&s, header);
        if (header[0] != '\0' && header[strlen(header) - 1] != '\n') {
            put_text(&s, "\n");
        }
    }
    put_text(&s, "loadavg: ");
    if (snprintf(path, sizeof path, "%s/loadavg", proc_root) < (int)sizeof path) {
        put_lines(&s, path, 1);
    }
    put_blocked(&s, proc_root);
    put_ring_tail(&s, ring_path, V5_SNAPSHOT_RING_BYTES);
    if (s.truncated) {
        put_text(&s, "\n[truncated: the snapshot keeps its first bytes]\n");
    }

    /* Written whole under a temporary name and renamed: a reader never sees
     * half a snapshot, and a box that dies mid-write leaves no file at all.
     * The names sort by time: thirteen digits of monotonic milliseconds. */
    if (snprintf(name, sizeof name, "%s.snapshot-%013llu", ledger, now_ms) >= (int)sizeof name ||
        snprintf(tmp, sizeof tmp, "%s.tmp", name) >= (int)sizeof tmp) {
        goto out;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0640);
    if (fd < 0) {
        goto out;
    }
    {
        size_t off = 0;
        int failed = 0;

        while (off < s.len) {
            ssize_t n = write(fd, s.buf + off, s.len - off);

            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                failed = 1;
                break;
            }
            off += (size_t)n;
        }
        if (close(fd) != 0) {
            failed = 1;
        }
        if (failed) {
            (void)unlink(tmp);
            goto out;
        }
    }
    if (rename(tmp, name) != 0) {
        (void)unlink(tmp);
        goto out;
    }
    result = (long long)s.len;

    slash = strrchr(ledger, '/');
    base = slash != NULL ? slash + 1 : ledger;
    if (slash == ledger) {
        dir = strdup("/");
    } else if (slash != NULL) {
        dir = strndup(ledger, (size_t)(slash - ledger));
    }
    {
        char prefix[SNAPSHOT_PATH];
        int n = snprintf(prefix, sizeof prefix, "%s.snapshot-", base);

        if (n > 0 && n < (int)sizeof prefix) {
            prune(dir != NULL ? dir : ".", prefix);
        }
    }
out:
    free(dir);
    free(s.buf);
    return result;
}
