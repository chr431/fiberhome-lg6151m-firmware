/* lg_proc - exact process identity from /proc (no pattern-scan lookup). */
#define _GNU_SOURCE
#include "lg_proc.h"
#include "lg_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int read_small_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0) {
        return -1;
    }
    n = read(fd, buf, cap - 1);
    (void)close(fd);
    if (n < 0) {
        return -1;
    }
    buf[n] = '\0';
    return 0;
}

int lg_read_cmdline(pid_t pid, struct lg_cmdline *out)
{
    char path[64];
    char buf[4096];
    ssize_t n;
    size_t start = 0;
    int fd;

    if (out == NULL) {
        errno = EINVAL;
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (snprintf(path, sizeof(path), "/proc/%ld/cmdline", (long)pid) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    (void)close(fd);
    if (n < 0) {
        return -1;
    }
    buf[n] = '\0';
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] != '\0') {
            continue;
        }
        if (out->argc < LG_ARGV_MAX) {
            size_t len = (size_t)(i - (ssize_t)start);
            if (len >= LG_ARG_MAX) {
                len = LG_ARG_MAX - 1;
            }
            memcpy(out->argv[out->argc], buf + start, len);
            out->argv[out->argc][len] = '\0';
            out->argc++;
        }
        start = (size_t)i + 1;
    }
    return 0;
}

int lg_argv_equal(const char *const *a, int ac, const char *const *b, int bc)
{
    if (ac != bc) {
        return 0;
    }
    for (int i = 0; i < ac; i++) {
        if (a[i] == NULL || b[i] == NULL) {
            if (a[i] != b[i]) {
                return 0;
            }
            continue;
        }
        if (strcmp(a[i], b[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

int lg_cmdline_matches(const struct lg_cmdline *have, const struct lg_cmdline *want)
{
    if (have == NULL || want == NULL || have->argc != want->argc) {
        return 0;
    }
    for (int i = 0; i < have->argc; i++) {
        if (strcmp(have->argv[i], want->argv[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

int lg_cmdline_build(struct lg_cmdline *out, const char *exec,
                     const char *const *args, int argc)
{
    if (out == NULL || exec == NULL) {
        errno = EINVAL;
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (strlen(exec) >= LG_ARG_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    snprintf(out->argv[0], LG_ARG_MAX, "%s", exec);
    out->argc = 1;
    for (int i = 0; i < argc; i++) {
        if (out->argc >= LG_ARGV_MAX || args[i] == NULL || strlen(args[i]) >= LG_ARG_MAX) {
            errno = ENAMETOOLONG;
            return -1;
        }
        snprintf(out->argv[out->argc], LG_ARG_MAX, "%s", args[i]);
        out->argc++;
    }
    return 0;
}

int lg_process_start_ms(pid_t pid, unsigned long long *out)
{
    char path[64];
    char buf[4096];
    char *p;
    int field = 0;

    if (out == NULL) {
        return -1;
    }
    if (snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid) >= (int)sizeof(path)) {
        return -1;
    }
    if (read_small_file(path, buf, sizeof(buf)) != 0) {
        return -1;
    }
    /* The comm field may contain spaces and parentheses; skip past the last ')'. */
    p = strrchr(buf, ')');
    if (p == NULL) {
        return -1;
    }
    p++;
    while (*p != '\0') {
        while (*p == ' ') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        field++;
        /* field 3 is state, so starttime (field 22) is field index 20 here. */
        if (field == 20) {
            unsigned long long ticks;
            long hz;
            char *end = NULL;
            errno = 0;
            ticks = strtoull(p, &end, 10);
            if (errno != 0 || end == p) {
                return -1;
            }
            hz = sysconf(_SC_CLK_TCK);
            if (hz <= 0) {
                hz = 100;
            }
            *out = ticks * 1000ULL / (unsigned long long)hz;
            return 0;
        }
        while (*p != '\0' && *p != ' ') {
            p++;
        }
    }
    return -1;
}

int lg_proc_is_ancestor(pid_t pid)
{
    pid_t cur = getpid();
    for (int depth = 0; depth < 32; depth++) {
        char path[64];
        char buf[2048];
        char *line;

        if (cur <= 0) {
            break;
        }
        if (cur == pid) {
            return 1;
        }
        if (snprintf(path, sizeof(path), "/proc/%ld/status", (long)cur) >= (int)sizeof(path)) {
            break;
        }
        if (read_small_file(path, buf, sizeof(buf)) != 0) {
            break;
        }
        line = strstr(buf, "\nPPid:");
        if (line == NULL) {
            break;
        }
        {
            long next = strtol(line + 6, NULL, 10);
            if (next <= 1) {
                break;
            }
            cur = (pid_t)next;
        }
    }
    return 0;
}

pid_t lg_proc_ppid(pid_t pid)
{
    char path[64];
    char buf[4096];
    char *p;
    int field = 0;

    if (snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid) >= (int)sizeof(path)) {
        return -1;
    }
    if (read_small_file(path, buf, sizeof(buf)) != 0) {
        return -1;
    }
    /* The comm field may contain spaces and parentheses: skip past the last
     * ')', after which field 1 is the state and field 2 is PPID. */
    p = strrchr(buf, ')');
    if (p == NULL) {
        return -1;
    }
    p++;
    while (*p != '\0') {
        char *end = NULL;
        long v;

        while (*p == ' ') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        field++;
        if (field == 2) {
            errno = 0;
            v = strtol(p, &end, 10);
            if (errno != 0 || end == p) {
                return -1;
            }
            return (pid_t)v;
        }
        while (*p != '\0' && *p != ' ') {
            p++;
        }
    }
    return -1;
}

/* Is entry i a worker: is its parent another entry of the same walk? A parent
 * this walk did not see (-1, or gone) makes it an instance. */
static int seen_is_worker(const struct lg_proc_seen *seen, size_t n, size_t i)
{
    if (seen[i].ppid <= 0) {
        return 0;
    }
    for (size_t k = 0; k < n; k++) {
        if (k != i && seen[k].pid == seen[i].ppid) {
            return 1;
        }
    }
    return 0;
}

void lg_proc_classify(const struct lg_proc_seen *seen, size_t n, int *instances, int *workers)
{
    int inst = 0;
    int work = 0;

    for (size_t i = 0; i < n; i++) {
        if (seen_is_worker(seen, n, i)) {
            work++;
        } else {
            inst++;
        }
    }
    if (instances != NULL) {
        *instances = inst;
    }
    if (workers != NULL) {
        *workers = work;
    }
}

static int proc_scan_impl(const struct lg_cmdline *want, pid_t *pids, int max,
                            int *total, char *err, size_t errsz,
                            int include_observer)
{
    DIR *dir;
    struct dirent *ent;
    struct lg_proc_seen seen[LG_PROC_SEEN_MAX];
    size_t nseen = 0;
    int overflow = 0;
    int instances = 0;
    int workers = 0;
    int filled = 0;
    pid_t self = getpid();

    if (total != NULL) {
        *total = 0;
    }
    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    dir = opendir("/proc");
    if (dir == NULL) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "opendir /proc: %s", strerror(errno));
        }
        return -1;
    }
    while ((ent = readdir(dir)) != NULL) {
        pid_t pid;
        struct lg_cmdline have;

        if (!lg_is_digits(ent->d_name)) {
            continue;
        }
        pid = (pid_t)strtol(ent->d_name, NULL, 10);
        if (pid <= 0 || (pid == self && !include_observer)) {
            continue;
        }
        if (lg_read_cmdline(pid, &have) != 0 || have.argc == 0) {
            continue;
        }
        if (!lg_cmdline_matches(&have, want)) {
            continue;
        }
        /* In observer-attested mode the observer itself is the expected
         * instance; ancestors other than self are still excluded. */
        if (pid != self || !include_observer) {
            if (lg_proc_is_ancestor(pid)) {
                continue;
            }
        }
        if (nseen < LG_PROC_SEEN_MAX) {
            seen[nseen].pid = pid;
            seen[nseen].ppid = lg_proc_ppid(pid);
            nseen++;
        } else {
            /* Past the cap every further match reads as an instance. */
            overflow++;
        }
    }
    (void)closedir(dir);
    lg_proc_classify(seen, nseen, &instances, &workers);
    instances += overflow;
    if (total != NULL) {
        *total = instances;
    }
    if (pids != NULL && max > 0) {
        for (size_t i = 0; i < nseen && filled < max; i++) {
            if (!seen_is_worker(seen, nseen, i)) {
                pids[filled++] = seen[i].pid;
            }
        }
    }
    return 0;
}

int lg_proc_scan(const struct lg_cmdline *want, pid_t *pids, int max, int *total,
                 char *err, size_t errsz)
{
    return proc_scan_impl(want, pids, max, total, err, errsz, 0);
}

int lg_proc_scan_with_observer(const struct lg_cmdline *want, pid_t *pids, int max,
                               int *total, char *err, size_t errsz)
{
    return proc_scan_impl(want, pids, max, total, err, errsz, 1);
}

static const char *path_basename(const char *s)
{
    const char *slash = strrchr(s, '/');

    return slash != NULL ? slash + 1 : s;
}

static int argv0_equal(const char *have, const char *want)
{
    if (strcmp(have, want) == 0) {
        return 1;
    }
    /* A wanted name with no '/' also matches a path's basename: a launcher
     * may hold the token either way, and both are one exact token, not a
     * substring of it. */
    return strchr(want, '/') == NULL && strcmp(path_basename(have), want) == 0;
}

static int slot_matches(const struct lg_cmdline *have, const struct lg_cmdline *want, int mode)
{
    if (want->argc <= 0 || have->argc <= 0) {
        return 0;
    }
    if (mode == LG_PROC_MATCH_ARGV0) {
        return argv0_equal(have->argv[0], want->argv[0]);
    }
    return lg_cmdline_matches(have, want);
}

void lg_proc_roster_init(struct lg_proc_roster *r)
{
    if (r != NULL) {
        memset(r, 0, sizeof(*r));
    }
}

int lg_proc_roster_add(struct lg_proc_roster *r, const struct lg_cmdline *want, int mode)
{
    if (r == NULL || want == NULL || want->argc <= 0 || want->argv[0][0] == '\0') {
        return -1;
    }
    if (r->n >= LG_PROC_ROSTER_MAX) {
        return -1;
    }
    r->slot[r->n].want = *want;
    r->slot[r->n].mode = mode;
    r->slot[r->n].count = 0;
    return (int)r->n++;
}

int lg_proc_roster_scan(struct lg_proc_roster *r, char *err, size_t errsz)
{
    DIR *dir;
    struct dirent *ent;
    struct lg_cmdline own;
    pid_t self = getpid();
    int overflow[LG_PROC_ROSTER_MAX];

    if (r == NULL) {
        return -1;
    }
    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    r->processes = 0;
    for (size_t i = 0; i < LG_PROC_ROSTER_MAX; i++) {
        overflow[i] = 0;
    }
    for (size_t i = 0; i < r->n; i++) {
        r->slot[i].count = 0;
        r->slot[i].workers = 0;
        r->slot[i].nseen = 0;
    }
    dir = opendir("/proc");
    if (dir == NULL) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "opendir /proc: %s", strerror(errno));
        }
        return -1;
    }
    while ((ent = readdir(dir)) != NULL) {
        pid_t pid;
        pid_t ppid = -1;
        struct lg_cmdline have;
        int ppid_read = 0;

        if (!lg_is_digits(ent->d_name)) {
            continue;
        }
        pid = (pid_t)strtol(ent->d_name, NULL, 10);
        if (pid <= 0 || pid == self || lg_proc_is_ancestor(pid)) {
            continue;
        }
        if (lg_read_cmdline(pid, &have) != 0 || have.argc == 0) {
            continue;
        }
        r->processes++;
        for (size_t i = 0; i < r->n; i++) {
            if (!slot_matches(&have, &r->slot[i].want, r->slot[i].mode)) {
                continue;
            }
            /* The parent is read once per process, and only for a match. */
            if (!ppid_read) {
                ppid = lg_proc_ppid(pid);
                ppid_read = 1;
            }
            if (r->slot[i].nseen < LG_PROC_SEEN_MAX) {
                r->slot[i].seen[r->slot[i].nseen].pid = pid;
                r->slot[i].seen[r->slot[i].nseen].ppid = ppid;
                r->slot[i].nseen++;
            } else {
                overflow[i]++;
            }
        }
    }
    (void)closedir(dir);
    /* The observer is not absent from its own observation: the walk excluded
     * self, so put it back where its own cmdline is the wanted identity. */
    if (lg_read_cmdline(self, &own) == 0 && own.argc > 0) {
        for (size_t i = 0; i < r->n; i++) {
            if (slot_matches(&own, &r->slot[i].want, r->slot[i].mode) &&
                r->slot[i].nseen < LG_PROC_SEEN_MAX) {
                r->slot[i].seen[r->slot[i].nseen].pid = self;
                r->slot[i].seen[r->slot[i].nseen].ppid = lg_proc_ppid(self);
                r->slot[i].nseen++;
            }
        }
    }
    for (size_t i = 0; i < r->n; i++) {
        int instances = 0;
        int workers = 0;

        lg_proc_classify(r->slot[i].seen, r->slot[i].nseen, &instances, &workers);
        r->slot[i].count = instances + overflow[i];
        r->slot[i].workers = workers;
    }
    return 0;
}

int lg_proc_roster_count(const struct lg_proc_roster *r, int slot)
{
    if (r == NULL || slot < 0 || (size_t)slot >= r->n) {
        return 0;
    }
    return r->slot[slot].count;
}

int lg_proc_roster_workers(const struct lg_proc_roster *r, int slot)
{
    if (r == NULL || slot < 0 || (size_t)slot >= r->n) {
        return 0;
    }
    return r->slot[slot].workers;
}
