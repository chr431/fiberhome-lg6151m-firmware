/* storage_core - the /data budget policy, with no I/O. Original code, MIT. */
#define _GNU_SOURCE
#include "storage_core.h"

#include <errno.h>
#include <fnmatch.h>
#include <stdio.h>
#include <string.h>

#include "../common/lg_util.h"

static int err_set(char *err, size_t errsz, const char *what)
{
    if (err != NULL && errsz > 0) {
        snprintf(err, errsz, "%s", what);
    }
    return -1;
}

static int split_tabs(char *line, char *fields[], int max)
{
    int n = 0;
    char *p = line;

    fields[n++] = p;
    while (*p != '\0' && n < max) {
        if (*p == '\t') {
            *p = '\0';
            fields[n++] = p + 1;
        }
        p++;
    }
    return n;
}

static void strip_eol(char *line)
{
    size_t len = strlen(line);

    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        line[--len] = '\0';
    }
}

int v5_store_parse_header(const char *line, unsigned long long *reserve,
                          unsigned long long *total)
{
    char buf[256];
    char *fields[3];
    int n;

    if (line == NULL || line[0] != '#') {
        return 0;
    }
    if (strlen(line) >= sizeof(buf)) {
        return 0;
    }
    snprintf(buf, sizeof(buf), "%s", line + 1);
    strip_eol(buf);
    n = split_tabs(buf, fields, 3);
    if (n != 2) {
        return 0;
    }
    if (strcmp(fields[0], "reserve_bytes") == 0 && reserve != NULL) {
        return lg_parse_u64(fields[1], reserve) == 0 ? 1 : 0;
    }
    if (strcmp(fields[0], "total_cap_bytes") == 0 && total != NULL) {
        return lg_parse_u64(fields[1], total) == 0 ? 1 : 0;
    }
    return 0;
}

int v5_store_parse_class(const char *line, struct v5_store_class *out,
                         char *err, size_t errsz)
{
    char buf[512];
    char *fields[8];
    int n;

    if (line == NULL || out == NULL) {
        return err_set(err, errsz, "null row");
    }
    if (strlen(line) >= sizeof(buf)) {
        return err_set(err, errsz, "row too long");
    }
    snprintf(buf, sizeof(buf), "%s", line);
    strip_eol(buf);
    n = split_tabs(buf, fields, 8);
    if (n != 7) {
        return err_set(err, errsz, "a class row needs 7 tab-separated fields");
    }
    if (fields[0][0] == '\0' || strlen(fields[0]) >= sizeof(out->name)) {
        return err_set(err, errsz, "class name empty or too long");
    }
    if (strcmp(fields[0], "class") == 0) {
        return 1;                          /* the header row */
    }
    if (fields[1][0] != '/' || strlen(fields[1]) >= sizeof(out->path)) {
        return err_set(err, errsz, "path must be absolute and short");
    }
    if (strlen(fields[2]) >= sizeof(out->glob)) {
        return err_set(err, errsz, "glob too long");
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", fields[0]);
    snprintf(out->path, sizeof(out->path), "%s", fields[1]);
    snprintf(out->glob, sizeof(out->glob), "%s", fields[2]);
    if (lg_parse_u64(fields[3], &out->cap_bytes) != 0 || out->cap_bytes == 0) {
        return err_set(err, errsz, "cap_bytes must be a positive integer");
    }
    {
        unsigned long long v;

        if (lg_parse_u64(fields[4], &v) != 0 || v > 1000000ULL) {
            return err_set(err, errsz, "keep_newest must be a small integer");
        }
        out->keep_newest = (unsigned)v;
    }
    {
        unsigned long long v;

        if (lg_parse_u64(fields[5], &v) != 0 || v > 1000ULL) {
            return err_set(err, errsz, "evict_order must be a small integer");
        }
        out->evict_order = (unsigned)v;
    }
    if (strlen(fields[6]) >= sizeof(out->owner)) {
        return err_set(err, errsz, "owner too long");
    }
    snprintf(out->owner, sizeof(out->owner), "%s", fields[6]);
    return 0;
}

int v5_store_config_ok(const struct v5_store_class *classes, unsigned ncls,
                       unsigned long long total_bytes, char *err, size_t errsz)
{
    unsigned long long sum = 0;
    unsigned i, j;

    if (classes == NULL || ncls == 0) {
        return err_set(err, errsz, "no classes");
    }
    for (i = 0; i < ncls; i++) {
        if (classes[i].cap_bytes == 0 || classes[i].path[0] != '/') {
            return err_set(err, errsz, "a class is missing a cap or a path");
        }
        for (j = 0; j < i; j++) {
            if (strcmp(classes[i].name, classes[j].name) == 0) {
                return err_set(err, errsz, "duplicate class name");
            }
        }
        sum += classes[i].cap_bytes;
    }
    if (total_bytes != 0 && sum > total_bytes) {
        return err_set(err, errsz, "the class caps sum past total_cap_bytes");
    }
    return 0;
}

int v5_store_parse_pin(const char *line, char *out, size_t outsz)
{
    size_t len;

    if (line == NULL || out == NULL || outsz == 0) {
        return -1;
    }
    len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        len--;
    }
    if (len == 0 || line[0] != '/') {
        return 0;
    }
    if (len + 1 > outsz) {
        return -1;
    }
    memcpy(out, line, len);
    out[len] = '\0';
    return 1;
}

/* ---- planning --------------------------------------------------------- */

struct usage {
    unsigned long long bytes;
    unsigned count;
    unsigned long long unpinned_bytes;   /* what this class could give up */
    unsigned long long held_bytes;       /* open by a process: never deleted */
    unsigned held_count;
    unsigned droppable_count;            /* entries keep_newest may drop */
};

static void usage_of(const struct v5_store_entry *entries, unsigned nent,
                     unsigned ncls, struct usage *used)
{
    unsigned i;

    memset(used, 0, sizeof(struct usage) * (ncls == 0 ? 1 : ncls));
    for (i = 0; i < nent; i++) {
        int c = entries[i].cls;

        if (c < 0 || (unsigned)c >= ncls) {
            continue;
        }
        used[c].bytes += entries[i].bytes;
        used[c].count++;
        if (entries[i].held) {
            used[c].held_bytes += entries[i].bytes;
            used[c].held_count++;
        }
        if (!entries[i].pinned && !entries[i].held) {
            used[c].unpinned_bytes += entries[i].bytes;
            used[c].droppable_count++;
        }
    }
}

/* Oldest deletable entry of class |cls|, ties broken by path. -1 when none. */
static int oldest_unpinned(const struct v5_store_entry *entries, unsigned nent,
                           int cls, const unsigned char *taken)
{
    int best = -1;
    unsigned i;

    for (i = 0; i < nent; i++) {
        if (taken[i] || entries[i].cls != cls || entries[i].pinned || entries[i].held) {
            continue;
        }
        if (best < 0 || entries[i].mtime < entries[best].mtime ||
            (entries[i].mtime == entries[best].mtime &&
             strcmp(entries[i].path, entries[best].path) < 0)) {
            best = (int)i;
        }
    }
    return best;
}

static void take(const struct v5_store_entry *entries, unsigned nent, int idx,
                 unsigned char *taken, struct v5_store_plan *plan,
                 struct usage *used, unsigned ncls)
{
    int c = entries[idx].cls;

    taken[idx] = 1;
    plan->del[plan->n++] = idx;
    plan->freed += entries[idx].bytes;
    if (c >= 0 && (unsigned)c < ncls) {
        used[c].bytes -= entries[idx].bytes;
        used[c].count--;
        used[c].droppable_count--;
    }
    (void)nent;
}

int v5_store_class_of(const struct v5_store_class *classes, unsigned ncls,
                      const char *dir, const char *name)
{
    unsigned i;

    if (classes == NULL || dir == NULL || name == NULL) {
        return -1;
    }
    for (i = 0; i < ncls && i < V5_STORE_MAX_CLASSES; i++) {
        if (strcmp(classes[i].path, dir) == 0 && fnmatch(classes[i].glob, name, 0) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int v5_store_plan(const struct v5_store_class *classes, unsigned ncls,
                  struct v5_store_entry *entries, unsigned nent,
                  unsigned long long reserve, unsigned long long free_bytes,
                  int request_cls, unsigned long long request_bytes,
                  struct v5_store_plan *plan)
{
    unsigned char taken[V5_STORE_MAX_ENTRIES];
    struct usage used[V5_STORE_MAX_CLASSES];
    unsigned long long available;
    unsigned i;
    int progress = 1;

    if (classes == NULL || entries == NULL || plan == NULL || ncls == 0 ||
        ncls > V5_STORE_MAX_CLASSES || nent > V5_STORE_MAX_ENTRIES) {
        return -1;
    }
    memset(plan, 0, sizeof(*plan));
    memset(taken, 0, sizeof(taken));
    usage_of(entries, nent, ncls, used);
    plan->admit = request_bytes == 0 ? 1 : 0;

    /* 1. every class back inside its own cap and count. */
    for (i = 0; i < ncls; i++) {
        while (used[i].bytes > classes[i].cap_bytes ||
               (classes[i].keep_newest != 0 &&
                used[i].droppable_count > classes[i].keep_newest)) {
            int idx = oldest_unpinned(entries, nent, (int)i, taken);

            if (idx < 0) {
                size_t at;

                snprintf(plan->reason, sizeof(plan->reason),
                         "%s: over budget with nothing deletable to drop", classes[i].name);
                if (used[i].held_count > 0) {
                    at = strlen(plan->reason);
                    snprintf(plan->reason + at, sizeof(plan->reason) - at,
                             " (%u open, %llu B)", used[i].held_count,
                             used[i].held_bytes);
                }
                break;
            }
            take(entries, nent, idx, taken, plan, used, ncls);
        }
    }

    /* 2. the reserve: the weakest class gives up space first. */
    available = free_bytes + plan->freed;
    while (available < reserve + request_bytes && progress) {
        int pick_cls = -1;
        unsigned best_order = 0;
        int idx;

        progress = 0;
        for (i = 0; i < ncls; i++) {
            if (classes[i].evict_order == 0 || used[i].count == 0) {
                continue;
            }
            if (used[i].unpinned_bytes == 0) {
                continue;
            }
            if (pick_cls < 0 || classes[i].evict_order > best_order) {
                pick_cls = (int)i;
                best_order = classes[i].evict_order;
            }
        }
        if (pick_cls < 0) {
            snprintf(plan->reason, sizeof(plan->reason),
                     "reserve short and no class may yield");
            break;
        }
        idx = oldest_unpinned(entries, nent, pick_cls, taken);
        if (idx < 0) {
            break;
        }
        take(entries, nent, idx, taken, plan, used, ncls);
        available = free_bytes + plan->freed;
        progress = 1;
    }

    /* 3. the request itself. */
    if (request_bytes > 0) {
        if (request_cls < 0 || (unsigned)request_cls >= ncls) {
            snprintf(plan->reason, sizeof(plan->reason), "unknown class for the request");
            plan->admit = 0;
            return 0;
        }
        if (used[request_cls].bytes + request_bytes > classes[request_cls].cap_bytes) {
            snprintf(plan->reason, sizeof(plan->reason),
                     "%s: %llu B requested, %llu B left after eviction",
                     classes[request_cls].name,
                     request_bytes,
                     classes[request_cls].cap_bytes - used[request_cls].bytes);
            plan->admit = 0;
            return 0;
        }
        if (free_bytes + plan->freed < reserve + request_bytes) {
            snprintf(plan->reason, sizeof(plan->reason),
                     "reserve: %llu B free + %llu B freed, need %llu B plus the reserve",
                     free_bytes, plan->freed, request_bytes);
            plan->admit = 0;
            return 0;
        }
        plan->admit = 1;
        snprintf(plan->reason, sizeof(plan->reason), "admitted");
    }
    return 0;
}
