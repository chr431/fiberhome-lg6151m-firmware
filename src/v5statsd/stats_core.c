/* stats_core - the statistics reader plane's decisions (see stats_core.h).
 *
 * No sysfs, no fork, no socket: the store and the label files' text are its
 * only inputs. That is what lets the host test judge a week's arithmetic without a
 * device, and what keeps the daemon's I/O layer small enough to read.
 */
#define _GNU_SOURCE
#include "stats_core.h"
#include "lg_json.h"
#include "lg_util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <linux/netlink.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void set_err(char *err, size_t errsz, const char *fmt, ...)
{
    va_list ap;

    if (err == NULL || errsz == 0) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(err, errsz, fmt, ap);
    va_end(ap);
}

const char *stats_dim_name(enum stats_dim dim)
{
    return dim == STATS_DIM_DEVICE ? "device" : "egress";
}

int stats_dim_parse(const char *text, enum stats_dim *out)
{
    if (text == NULL || out == NULL) {
        return -1;
    }
    if (strcmp(text, "egress") == 0) {
        *out = STATS_DIM_EGRESS;
        return 0;
    }
    if (strcmp(text, "device") == 0) {
        *out = STATS_DIM_DEVICE;
        return 0;
    }
    return -1;
}

size_t stats_window_hours(enum stats_range range)
{
    return range == STATS_RANGE_MONTH ? STATS_BUCKETS_MONTH : STATS_BUCKETS_WEEK;
}

size_t stats_bucket_hours(enum stats_range range)
{
    return range == STATS_RANGE_MONTH ? STATS_HOURS_PER_BUCKET_MONTH : 1;
}

long long stats_hour_epoch(long long epoch)
{
    if (epoch <= 0) {
        return 0;
    }
    return epoch - (epoch % STATS_HOUR_S);
}

/* ------------------------------------------------------------------ deltas */

static int find_counter(const struct stats_counter *items, size_t n, const char *key)
{
    for (size_t i = 0; i < n; i++) {
        if (strcmp(items[i].key, key) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void delta_one(struct stats_counter *last, size_t *n_last,
                      const struct stats_counter *cur, size_t n_cur,
                      struct stats_counter *out, size_t *n_out,
                      unsigned long long *resets)
{
    for (size_t i = 0; i < n_cur; i++) {
        struct stats_counter d;
        int idx = find_counter(last, *n_last, cur[i].key);

        memset(&d, 0, sizeof(d));
        (void)snprintf(d.key, sizeof(d.key), "%s", cur[i].key);
        if (idx < 0) {
            /* First sight: the bytes this counter already carries happened
             * before the daemon looked, and billing them to this hour would
             * put traffic nobody can account for on today's page. */
            if (*n_last < STATS_MAX_KEYS) {
                last[*n_last] = cur[i];
                (*n_last)++;
            }
        } else {
            /* A reload resets the kernel's counters (a ruleset reload for the
             * sets, a driver rebind for the interface): a smaller reading is
             * not negative traffic, so the delta is zero and the event is
             * counted instead of hidden. */
            if (cur[i].up >= last[idx].up) {
                d.up = cur[i].up - last[idx].up;
            } else {
                (*resets)++;
            }
            if (cur[i].down >= last[idx].down) {
                d.down = cur[i].down - last[idx].down;
            } else {
                (*resets)++;
            }
            last[idx] = cur[i];
        }
        if (*n_out < STATS_MAX_KEYS) {
            out[(*n_out)++] = d;
        }
    }
}

int stats_delta(struct stats_delta_state *st, const struct stats_sample *now,
                struct stats_sample *delta, unsigned long long *resets)
{
    if (st == NULL || now == NULL || delta == NULL) {
        return -1;
    }
    memset(delta, 0, sizeof(*delta));
    delta_one(st->egress, &st->n_egress, now->egress, now->n_egress,
              delta->egress, &delta->n_egress, resets);
    delta_one(st->device, &st->n_device, now->device, now->n_device,
              delta->device, &delta->n_device, resets);
    return 0;
}

static void accum_one(struct stats_counter *sums, size_t *n_sums,
                      const struct stats_counter *delta, size_t n_delta)
{
    for (size_t i = 0; i < n_delta; i++) {
        int idx = find_counter(sums, *n_sums, delta[i].key);

        if (idx >= 0) {
            sums[idx].up += delta[i].up;
            sums[idx].down += delta[i].down;
        } else if (*n_sums < STATS_MAX_KEYS) {
            sums[*n_sums] = delta[i];
            (*n_sums)++;
        }
    }
}

void stats_accum_add(struct stats_accum *a, const struct stats_sample *delta)
{
    if (a == NULL || delta == NULL) {
        return;
    }
    accum_one(a->sums.egress, &a->sums.n_egress, delta->egress, delta->n_egress);
    accum_one(a->sums.device, &a->sums.n_device, delta->device, delta->n_device);
}

/* -------------------------------------------------------------- the store */

int stats_store_path(char *out, size_t outsz, const char *dir, long long hour)
{
    struct tm tm;
    time_t t;

    if (out == NULL || outsz == 0 || dir == NULL || dir[0] == '\0') {
        return -1;
    }
    t = (time_t)hour;
    if (gmtime_r(&t, &tm) == NULL) {
        return -1;
    }
    if (snprintf(out, outsz, "%s/%04d-%02d.tsv", dir, tm.tm_year + 1900,
                 tm.tm_mon + 1) >= (int)outsz) {
        return -1;
    }
    return 0;
}

/* One store row. The dimension is written as its word, not as 0/1: this file
 * is read by people and by awk as much as by this daemon. */
static int row_format(struct lg_buf *b, long long hour, enum stats_dim dim,
                      const char *key, unsigned long long up, unsigned long long down)
{
    return lg_buf_putf(b, "%lld\t%s\t%s\t%llu\t%llu\n", hour, stats_dim_name(dim), key,
                       up, down);
}

int stats_tsv_flush(const char *dir, struct stats_accum *a, size_t *rows,
                    char *err, size_t errsz)
{
    struct lg_buf b;
    struct stat st;
    char path[512];
    int fd;
    int have_rows;
    size_t written = 0;

    if (rows != NULL) {
        *rows = 0;
    }
    if (a == NULL) {
        return 0;
    }
    have_rows = (a->sums.n_egress > 0 || a->sums.n_device > 0);
    if (!have_rows) {
        return 0; /* nothing accumulated: no file, no empty row */
    }
    if (dir == NULL || dir[0] == '\0') {
        set_err(err, errsz, "no store directory");
        return -1;
    }
    if (lg_mkdir_p(dir, 0755) != 0) {
        set_err(err, errsz, "mkdir %s: %s", dir, strerror(errno));
        return -1;
    }
    if (stats_store_path(path, sizeof(path), dir, a->hour) != 0) {
        set_err(err, errsz, "store path for hour %lld", a->hour);
        return -1;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        set_err(err, errsz, "open %s: %s", path, strerror(errno));
        return -1;
    }
    lg_buf_init(&b);
    if (fstat(fd, &st) != 0 || st.st_size == 0) {
        (void)lg_buf_putf(&b, "# %s hour_epoch\tdim\tkey\tup\tdown\n", STATS_TSV_VERSION);
    }
    for (size_t i = 0; i < a->sums.n_egress; i++) {
        const struct stats_counter *c = &a->sums.egress[i];

        if (row_format(&b, a->hour, STATS_DIM_EGRESS, c->key, c->up, c->down) != 0) {
            break;
        }
        written++;
    }
    for (size_t i = 0; i < a->sums.n_device && !b.failed; i++) {
        const struct stats_counter *c = &a->sums.device[i];

        if (row_format(&b, a->hour, STATS_DIM_DEVICE, c->key, c->up, c->down) != 0) {
            break;
        }
        written++;
    }
    if (b.failed || lg_write_all(fd, b.data, b.len) != 0 || fsync(fd) != 0) {
        set_err(err, errsz, "write %s: %s", path, strerror(errno));
        lg_buf_free(&b);
        (void)close(fd);
        /* The pending rows are dropped, not retried: a short write leaves an
         * unknown prefix on disk, and a retry would count that prefix twice.
         * A lost flush is reported; a doubled one would be silent. */
        memset(&a->sums, 0, sizeof(a->sums));
        return -1;
    }
    lg_buf_free(&b);
    if (close(fd) != 0) {
        set_err(err, errsz, "close %s: %s", path, strerror(errno));
        memset(&a->sums, 0, sizeof(a->sums));
        return -1;
    }
    memset(&a->sums, 0, sizeof(a->sums));
    if (rows != NULL) {
        *rows = written;
    }
    return 0;
}

static void sort_names(char names[][32], size_t n)
{
    for (size_t i = 1; i < n; i++) {
        char key[32];

        memcpy(key, names[i], sizeof(key));
        size_t j = i;
        while (j > 0 && strcmp(names[j - 1], key) > 0) {
            memcpy(names[j], names[j - 1], sizeof(key));
            j--;
        }
        memcpy(names[j], key, sizeof(key));
    }
}

int stats_store_files(const char *dir, char names[][32], size_t cap, size_t *n)
{
    DIR *d;
    struct dirent *de;
    size_t used = 0;

    if (n != NULL) {
        *n = 0;
    }
    if (dir == NULL || dir[0] == '\0' || names == NULL || cap == 0) {
        return -1;
    }
    d = opendir(dir);
    if (d == NULL) {
        return -1; /* no store yet: STATUS says so with an empty list */
    }
    while ((de = readdir(d)) != NULL && used < cap) {
        size_t len = strlen(de->d_name);

        if (len < 5 || len >= 32 || strcmp(de->d_name + len - 4, ".tsv") != 0) {
            continue;
        }
        memcpy(names[used], de->d_name, len + 1);
        used++;
    }
    closedir(d);
    sort_names(names, used);
    if (n != NULL) {
        *n = used;
    }
    return 0;
}

int stats_tsv_parse_row(const char *line, struct stats_row *out)
{
    char buf[STATS_ROW_MAX];
    char *field[5];
    char *p;
    char *end;
    size_t n = 0;
    size_t len;
    long long hour;
    unsigned long long up;
    unsigned long long down;

    if (line == NULL || out == NULL || line[0] == '#' || line[0] == '\n' || line[0] == '\0') {
        return -1;
    }
    len = strlen(line);
    if (len >= sizeof(buf)) {
        return -1;
    }
    memcpy(buf, line, len + 1);
    buf[strcspn(buf, "\r\n")] = '\0';
    p = buf;
    while (n < 5) {
        char *tab;

        field[n++] = p;
        tab = strchr(p, '\t');
        if (tab == NULL) {
            break;
        }
        *tab = '\0';
        p = tab + 1;
    }
    if (n != 5) {
        return -1;
    }
    errno = 0;
    hour = strtoll(field[0], &end, 10);
    if (end == field[0] || *end != '\0' || errno != 0 || hour < 0) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (stats_dim_parse(field[1], &out->dim) != 0) {
        return -1;
    }
    if (field[2][0] == '\0' || strlen(field[2]) >= STATS_KEY_MAX) {
        return -1;
    }
    errno = 0;
    up = strtoull(field[3], &end, 10);
    if (end == field[3] || *end != '\0' || errno != 0) {
        return -1;
    }
    errno = 0;
    down = strtoull(field[4], &end, 10);
    if (end == field[4] || *end != '\0' || errno != 0) {
        return -1;
    }
    out->hour = hour;
    (void)snprintf(out->key, sizeof(out->key), "%s", field[2]);
    out->up = up;
    out->down = down;
    return 0;
}

static void read_month(const char *path, long long from_hour, long long to_hour,
                       stats_row_fn fn, void *ctx, struct stats_scan *scan)
{
    FILE *f;
    char line[STATS_ROW_MAX];

    f = fopen(path, "r");
    if (f == NULL) {
        if (errno != ENOENT) {
            scan->failed++; /* absent is "no data yet"; unreadable is a fault */
        }
        return;
    }
    scan->files++;
    while (fgets(line, sizeof(line), f) != NULL) {
        size_t len = strlen(line);
        struct stats_row row;

        if (len + 1 == sizeof(line) && line[len - 1] != '\n') {
            /* An overlong line is refused whole rather than parsed from its
             * prefix: half a row is a number from nowhere. */
            int c;

            while ((c = fgetc(f)) != EOF && c != '\n') {
            }
            scan->skipped++;
            continue;
        }
        if (stats_tsv_parse_row(line, &row) != 0) {
            if (line[0] != '#' && line[0] != '\n') {
                scan->skipped++;
            }
            continue;
        }
        /* The bucket a row belongs to is the hour it falls in, whatever a
         * hand-written or older row says: one normalisation, one arithmetic. */
        row.hour = stats_hour_epoch(row.hour);
        if (row.hour < from_hour || row.hour > to_hour) {
            continue;
        }
        scan->rows++;
        fn(ctx, &row);
    }
    if (ferror(f)) {
        scan->failed++;
    }
    (void)fclose(f);
}

/* Fast-path month scanner for stats_query_json(): filters out-of-window
 * timestamps and non-target dimensions inline before strtoll/strtoull parsing,
 * while falling back to stats_tsv_parse_row on any suspicious/corrupt line so
 * scan->skipped semantics match read_month(). */
static int fast_hour_dim(const char *line, long long *out_hour, int *out_dim_match,
                         enum stats_dim want)
{
    const char *p = line;
    unsigned long long h = 0;
    size_t digits = 0;
    const char *wname = want == STATS_DIM_DEVICE ? "device" : "egress";
    const char *oname = want == STATS_DIM_DEVICE ? "egress" : "device";

    if (*p < '0' || *p > '9') {
        return -1;
    }
    while (*p >= '0' && *p <= '9') {
        if (++digits > 18) {
            return -1;
        }
        h = h * 10ULL + (unsigned long long)(*p - '0');
        p++;
    }
    if (*p != '\t') {
        return -1;
    }
    p++;
    *out_hour = stats_hour_epoch((long long)h);
    if (memcmp(p, wname, 6) == 0 && p[6] == '\t') {
        *out_dim_match = 1;
        return 0;
    }
    if (memcmp(p, oname, 6) == 0 && p[6] == '\t') {
        *out_dim_match = 0;
        return 0;
    }
    return -1;
}

static void read_month_dim(const char *path, long long from_hour, long long to_hour,
                           enum stats_dim want, stats_row_fn fn, void *ctx,
                           struct stats_scan *scan, char *io_buf, size_t io_buf_sz)
{
    FILE *f;
    char line[STATS_ROW_MAX];

    f = fopen(path, "r");
    if (f == NULL) {
        if (errno != ENOENT) {
            scan->failed++;
        }
        return;
    }
    if (io_buf != NULL && io_buf_sz > 0) {
        (void)setvbuf(f, io_buf, _IOFBF, io_buf_sz);
    }
    scan->files++;
    while (fgets(line, sizeof(line), f) != NULL) {
        size_t len = strlen(line);
        struct stats_row row;
        long long norm_h = 0;
        int dim_match = 0;

        if (len + 1 == sizeof(line) && line[len - 1] != '\n') {
            int c;

            while ((c = fgetc(f)) != EOF && c != '\n') {
            }
            scan->skipped++;
            continue;
        }
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\0') {
            continue;
        }
        if (fast_hour_dim(line, &norm_h, &dim_match, want) == 0) {
            if (norm_h < from_hour || norm_h > to_hour) {
                continue;
            }
            if (!dim_match) {
                scan->rows++;
                continue;
            }
        }
        if (stats_tsv_parse_row(line, &row) != 0) {
            scan->skipped++;
            continue;
        }
        row.hour = stats_hour_epoch(row.hour);
        if (row.hour < from_hour || row.hour > to_hour) {
            continue;
        }
        scan->rows++;
        if (row.dim == want) {
            fn(ctx, &row);
        }
    }
    if (ferror(f)) {
        scan->failed++;
    }
    (void)fclose(f);
}

static void foreach_row_dim(const char *dir, long long from_hour, long long to_hour,
                            enum stats_dim want, stats_row_fn fn, void *ctx,
                            struct stats_scan *scan)
{
    struct stats_scan local;
    struct tm first;
    struct tm last;
    time_t tf;
    time_t tl;
    int year;
    int month;
    char *io_buf;

    if (scan == NULL) {
        scan = &local;
    }
    memset(scan, 0, sizeof(*scan));
    if (dir == NULL || dir[0] == '\0' || fn == NULL || to_hour < from_hour) {
        return;
    }
    tf = (time_t)from_hour;
    tl = (time_t)to_hour;
    if (gmtime_r(&tf, &first) == NULL || gmtime_r(&tl, &last) == NULL) {
        return;
    }
    io_buf = malloc(65536);
    year = first.tm_year;
    month = first.tm_mon;
    for (;;) {
        char path[512];

        if (snprintf(path, sizeof(path), "%s/%04d-%02d.tsv", dir, year + 1900,
                     month + 1) >= (int)sizeof(path)) {
            break;
        }
        read_month_dim(path, from_hour, to_hour, want, fn, ctx, scan, io_buf,
                       io_buf != NULL ? 65536 : 0);
        if (year == last.tm_year && month == last.tm_mon) {
            break;
        }
        month++;
        if (month > 11) {
            month = 0;
            year++;
        }
        if (year > last.tm_year) {
            break;
        }
    }
    free(io_buf);
}

void stats_foreach_row(const char *dir, long long from_hour, long long to_hour,
                       stats_row_fn fn, void *ctx, struct stats_scan *scan)
{
    struct stats_scan local;
    struct tm first;
    struct tm last;
    time_t tf;
    time_t tl;
    int year;
    int month;

    if (scan == NULL) {
        scan = &local;
    }
    memset(scan, 0, sizeof(*scan));
    if (dir == NULL || dir[0] == '\0' || fn == NULL || to_hour < from_hour) {
        return;
    }
    tf = (time_t)from_hour;
    tl = (time_t)to_hour;
    if (gmtime_r(&tf, &first) == NULL || gmtime_r(&tl, &last) == NULL) {
        return;
    }
    year = first.tm_year;
    month = first.tm_mon;
    for (;;) {
        char path[512];

        if (snprintf(path, sizeof(path), "%s/%04d-%02d.tsv", dir, year + 1900,
                     month + 1) >= (int)sizeof(path)) {
            return;
        }
        read_month(path, from_hour, to_hour, fn, ctx, scan);
        if (year == last.tm_year && month == last.tm_mon) {
            return;
        }
        month++;
        if (month > 11) {
            month = 0;
            year++;
        }
        if (year > last.tm_year) {
            return;
        }
    }
}

/* ---------------------------------------------------------------- labels */

/* Six hex pairs joined by colons: the shape dnsmasq writes a hardware
 * address in. (No literal one here: leak_check refuses a MAC-shaped string in
 * git, comments included, and it is right to.) */
static int is_mac(const char *s)
{
    if (strlen(s) != 17) {
        return 0;
    }
    for (size_t i = 0; i < 17; i++) {
        if (i % 3 == 2) {
            if (s[i] != ':') {
                return 0;
            }
        } else if (isxdigit((unsigned char)s[i]) == 0) {
            return 0;
        }
    }
    return 1;
}

/* Four decimal parts, each 0..255. The counters key IPv4 addresses only, so an
 * address that is not one of those can be no label for a row this plane holds
 * (a dnsmasq lease file mixes DHCPv6 "ia" lines in, and they are not devices
 * here). */
static int is_ipv4(const char *s)
{
    int parts = 0;
    int digits = 0;
    int value = 0;

    for (const char *p = s; *p != '\0'; p++) {
        if (*p >= '0' && *p <= '9') {
            value = value * 10 + (*p - '0');
            if (++digits > 3 || value > 255) {
                return 0;
            }
        } else if (*p == '.') {
            if (digits == 0 || parts >= 3) {
                return 0;
            }
            parts++;
            digits = 0;
            value = 0;
        } else {
            return 0;
        }
    }
    return parts == 3 && digits > 0;
}

/* A multicast group is not a device. 224.0.0.0/4 (and the limited broadcast
 * address) are destinations, not clients: the ruleset stopped counting them on
 * 2026-11-22, and a row the store recorded before that must not keep them on
 * the page for a month - "239.255.255.250" beside an operator's laptop reads as
 * a client that does not exist. Nothing else is filtered: an address outside a
 * plausible host range is still a device if the counters saw traffic for it. */
static int is_multicast(const char *s)
{
    unsigned v = 0;
    size_t i = 0;

    if (strcmp(s, "255.255.255.255") == 0) {
        return 1;
    }
    while (i < 3 && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (unsigned)(s[i] - '0');
        i++;
    }
    return i > 0 && s[i] == '.' && v >= 224 && v <= 239;
}

/* A dhcp-host field that is neither the MAC, the address nor the name: a
 * "set:<pool>" or "tag:<tag>" option, dnsmasq's own "ignore", a lease time
 * ("12h", "infinite"). Reading one as a name would label a device "set:lan",
 * and a label is the one string an operator reads. */
static int is_dhcp_option(const char *s)
{
    size_t n = strlen(s);
    size_t i = 0;

    if (n == 0) {
        return 1;
    }
    if (strcmp(s, "ignore") == 0 || strcmp(s, "infinite") == 0) {
        return 1;
    }
    if (strchr(s, ':') != NULL) {
        return 1;
    }
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        i++;
    }
    return i > 0 && i + 1 == n && strchr("smhdw", s[i]) != NULL;
}

/* "<ip> <hwtype> <flags> <mac> <mask> <dev>": the kernel's neighbour table,
 * which is the only file that ties a hardware address to the address a counter
 * saw. Flags 0x0 is an entry the kernel has not resolved: it holds no MAC, so
 * there is nothing to join. */
static void arp_line(struct stats_labels *l, char *line)
{
    char *tok[7];
    char *p = line;
    size_t n = 0;

    while (n < 7 && *p != '\0') {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        tok[n++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t') {
            p++;
        }
        if (*p != '\0') {
            *p++ = '\0';
        }
    }
    if (n < 4 || !is_ipv4(tok[0]) || !is_mac(tok[3]) || strcmp(tok[2], "0x0") == 0) {
        return;
    }
    for (size_t i = 0; i < l->n_arps; i++) {
        if (strcmp(l->arps[i].ip, tok[0]) == 0) {
            (void)snprintf(l->arps[i].mac, sizeof(l->arps[i].mac), "%s", tok[3]);
            return;
        }
    }
    if (l->n_arps >= STATS_MAX_ARPS) {
        return;
    }
    (void)snprintf(l->arps[l->n_arps].ip, sizeof(l->arps[l->n_arps].ip), "%s", tok[0]);
    (void)snprintf(l->arps[l->n_arps].mac, sizeof(l->arps[l->n_arps].mac), "%s", tok[3]);
    l->n_arps++;
}

/* "dhcp-host=<mac>,set:<pool>,<ip>,<name>". The fields are classified, not
 * counted: the pool tag is optional, so a position would be a second parser
 * hiding in the first. */
static void host_line(struct stats_labels *l, char *line)
{
    char mac[STATS_MAC_MAX] = "";
    char ip[STATS_KEY_MAX] = "";
    char name[STATS_LABEL_MAX] = "";
    char *p;

    if (strncmp(line, "dhcp-host=", 10) != 0) {
        return;
    }
    p = line + 10;
    while (p != NULL && *p != '\0') {
        char *tok = p;
        char *comma = strchr(p, ',');

        if (comma != NULL) {
            *comma = '\0';
            p = comma + 1;
        } else {
            p = NULL;
        }
        if (is_mac(tok)) {
            (void)snprintf(mac, sizeof(mac), "%s", tok);
        } else if (is_ipv4(tok)) {
            (void)snprintf(ip, sizeof(ip), "%s", tok);
        } else if (!is_dhcp_option(tok)) {
            (void)snprintf(name, sizeof(name), "%s", tok);
        }
    }
    if (name[0] == '\0' || (mac[0] == '\0' && ip[0] == '\0')) {
        return;
    }
    for (size_t i = 0; i < l->n_hosts; i++) {
        if (strcmp(l->hosts[i].mac, mac) == 0 && strcmp(l->hosts[i].ip, ip) == 0) {
            (void)snprintf(l->hosts[i].name, sizeof(l->hosts[i].name), "%s", name);
            return;
        }
    }
    if (l->n_hosts >= STATS_MAX_HOSTS) {
        return;
    }
    (void)snprintf(l->hosts[l->n_hosts].mac, sizeof(l->hosts[l->n_hosts].mac), "%s", mac);
    (void)snprintf(l->hosts[l->n_hosts].ip, sizeof(l->hosts[l->n_hosts].ip), "%s", ip);
    (void)snprintf(l->hosts[l->n_hosts].name, sizeof(l->hosts[l->n_hosts].name), "%s", name);
    l->n_hosts++;
}

/* "<epoch> <mac> <ip> <hostname> <clientid>": a lease. The hostname is the
 * label when it is present and not "*"; anything else keeps the address,
 * because an unnamed device is still a device. */
static void lease_line(struct stats_labels *l, char *line)
{
    char *tok[5];
    char *p = line;
    size_t n = 0;
    const char *ip;
    const char *host;
    const char *label;

    while (n < 5 && *p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\r') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        tok[n++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r') {
            p++;
        }
        if (*p != '\0') {
            *p++ = '\0';
        }
    }
    if (n < 4) {
        return;
    }
    ip = tok[2];
    host = tok[3];
    if (!is_ipv4(ip)) {
        return; /* a DHCPv6 line, or a lease file that is not one */
    }
    label = (host[0] != '\0' && strcmp(host, "*") != 0) ? host : ip;
    for (size_t i = 0; i < l->n_leases; i++) {
        if (strcmp(l->leases[i].ip, ip) == 0) {
            (void)snprintf(l->leases[i].label, sizeof(l->leases[i].label), "%s", label);
            return;
        }
    }
    if (l->n_leases >= STATS_MAX_LEASES) {
        return;
    }
    (void)snprintf(l->leases[l->n_leases].ip, sizeof(l->leases[l->n_leases].ip), "%s", ip);
    (void)snprintf(l->leases[l->n_leases].label, sizeof(l->leases[l->n_leases].label),
                   "%s", label);
    l->n_leases++;
}

/* One line at a time, so the three parsers cannot disagree about what a line
 * is. An overlong line loses its tail rather than being reinterpreted as two
 * shorter ones, and a CR is not part of the last field. */
typedef void (*label_line_fn)(struct stats_labels *l, char *line);

static void each_label_line(struct stats_labels *l, const char *text, size_t len,
                            label_line_fn fn)
{
    size_t i = 0;

    if (l == NULL || text == NULL) {
        return;
    }
    while (i < len) {
        char line[STATS_LABEL_MAX + STATS_KEY_MAX];
        size_t j = 0;

        while (i < len && text[i] != '\n' && j + 1 < sizeof(line)) {
            line[j++] = text[i++];
        }
        while (i < len && text[i] != '\n') {
            i++;
        }
        if (i < len) {
            i++;
        }
        while (j > 0 && line[j - 1] == '\r') {
            j--;
        }
        line[j] = '\0';
        fn(l, line);
    }
}

void stats_labels_reset(struct stats_labels *l)
{
    if (l != NULL) {
        l->n_leases = 0;
        l->n_hosts = 0;
        l->n_arps = 0;
    }
}

void stats_leases_parse(struct stats_labels *l, const char *text, size_t len)
{
    each_label_line(l, text, len, lease_line);
}

void stats_hosts_parse(struct stats_labels *l, const char *text, size_t len)
{
    each_label_line(l, text, len, host_line);
}

void stats_arp_parse(struct stats_labels *l, const char *text, size_t len)
{
    each_label_line(l, text, len, arp_line);
}

const char *stats_label(const struct stats_labels *l, const char *ip)
{
    if (l == NULL || ip == NULL) {
        return ip;
    }
    for (size_t i = 0; i < l->n_leases; i++) {
        if (strcmp(l->leases[i].ip, ip) == 0 && strcmp(l->leases[i].label, ip) != 0) {
            return l->leases[i].label;
        }
    }
    for (size_t i = 0; i < l->n_hosts; i++) {
        if (l->hosts[i].name[0] != '\0' && strcmp(l->hosts[i].ip, ip) == 0) {
            return l->hosts[i].name;
        }
    }
    for (size_t i = 0; i < l->n_arps; i++) {
        if (strcmp(l->arps[i].ip, ip) != 0) {
            continue;
        }
        for (size_t j = 0; j < l->n_hosts; j++) {
            if (l->hosts[j].name[0] != '\0' &&
                strcmp(l->hosts[j].mac, l->arps[i].mac) == 0) {
                return l->hosts[j].name;
            }
        }
    }
    return ip;
}

/* ------------------------------------------------------------ nft counters */

static const struct lg_json *unwrap_elem(const struct lg_json *item)
{
    const struct lg_json *inner = lg_json_obj_get(item, "elem");

    /* nft prints a counted element as {"elem":{"val":..,"counter":..}}; a
     * hand-built fixture and older listings put the fields directly on the
     * item. Both are read, so a shape change reports counters instead of
     * zero. */
    if (inner != NULL && inner->type == LG_JSON_OBJ) {
        return inner;
    }
    return item;
}

static int set_name(const struct lg_json *set, enum stats_dim *dim)
{
    const char *name = lg_json_get_str(set, "name", NULL);
    const char *table = lg_json_get_str(set, "table", NULL);

    if (name != NULL && strcmp(name, "clients4_up") == 0) {
        *dim = STATS_DIM_DEVICE;
        return 1;
    }
    if (name != NULL && strcmp(name, "clients4_down") == 0) {
        *dim = STATS_DIM_DEVICE;
        return -1;
    }
    if (table != NULL && strcmp(table, "clients4_up") == 0) {
        *dim = STATS_DIM_DEVICE;
        return 1;
    }
    if (table != NULL && strcmp(table, "clients4_down") == 0) {
        *dim = STATS_DIM_DEVICE;
        return -1;
    }
    return 0;
}

int stats_parse_nft_counters(const char *json, struct stats_sample *out,
                             char *err, size_t errsz)
{
    struct lg_json *root;
    const struct lg_json *list;
    char perr[128];

    if (json == NULL || out == NULL) {
        return -1;
    }
    /* The device dimension only: the caller may already have filled the egress
     * keys of this sample, and wiping them here loses a reading that
     * succeeded. */
    out->n_device = 0;
    memset(out->device, 0, sizeof(out->device));
    root = lg_json_parse(json, perr, sizeof(perr));
    if (root == NULL) {
        set_err(err, errsz, "nft json: %s", perr);
        return -1;
    }
    list = lg_json_obj_get(root, "nftables");
    if (list == NULL || list->type != LG_JSON_ARR) {
        set_err(err, errsz, "nft json: no nftables array");
        lg_json_free(root);
        return -1;
    }
    for (size_t i = 0; i < lg_json_len(list); i++) {
        const struct lg_json *item = lg_json_at(list, i);
        const struct lg_json *set = lg_json_obj_get(item, "set");
        const struct lg_json *elem;
        enum stats_dim dim = STATS_DIM_DEVICE;
        int which;

        if (set == NULL || set->type != LG_JSON_OBJ) {
            continue;
        }
        which = set_name(set, &dim);
        if (which == 0) {
            continue; /* not one of the two sets this plane counts */
        }
        elem = lg_json_obj_get(set, "elem");
        if (elem == NULL || elem->type != LG_JSON_ARR) {
            continue;
        }
        for (size_t k = 0; k < lg_json_len(elem); k++) {
            const struct lg_json *body = unwrap_elem(lg_json_at(elem, k));
            const struct lg_json *counter = lg_json_obj_get(body, "counter");
            const char *addr = lg_json_str(lg_json_obj_get(body, "val"));
            long long bytes;
            int idx;

            if (addr == NULL || addr[0] == '\0' || strlen(addr) >= STATS_KEY_MAX) {
                continue;
            }
            bytes = lg_json_get_int(counter, "bytes", -1);
            if (bytes < 0) {
                continue;
            }
            idx = find_counter(out->device, out->n_device, addr);
            if (idx < 0) {
                if (out->n_device >= STATS_MAX_KEYS) {
                    continue; /* the cap is named in STATUS, never silently packed */
                }
                idx = (int)out->n_device++;
                memset(&out->device[idx], 0, sizeof(out->device[idx]));
                (void)snprintf(out->device[idx].key, sizeof(out->device[idx].key), "%s", addr);
            }
            if (which > 0) {
                out->device[idx].up = (unsigned long long)bytes;
            } else {
                out->device[idx].down = (unsigned long long)bytes;
            }
        }
    }
    lg_json_free(root);
    return 0;
}

/* Parse `nft list table inet v5` - the text rendering, because the nft binary
 * in this image is built without JSON support ("JSON support not compiled-in"
 * on the box, 2026-11-22; the -j path in stats_parse_nft_counters stays for a
 * tool that has it). Each element prints as
 *     10.0.0.5 counter packets 7 bytes 442 expires 59m47s690ms
 * inside the set's own `elements = { ... }` list, and the list can wrap. */
int stats_parse_nft_text(const char *text, struct stats_sample *out, char *err,
                         size_t errsz)
{
    const char *p = text;
    int which = 0;

    if (text == NULL || out == NULL) {
        return -1;
    }
    out->n_device = 0;
    memset(out->device, 0, sizeof(out->device));
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
        char line[512];
        size_t copy = len < sizeof(line) - 1 ? len : sizeof(line) - 1;

        memcpy(line, p, copy);
        line[copy] = '\0';
        p = nl != NULL ? nl + 1 : p + len;
        if (strstr(line, "set clients4_up") != NULL) {
            which = 1;
        } else if (strstr(line, "set clients4_down") != NULL) {
            which = -1;
        } else if (strstr(line, "elements = {") != NULL && which != 0) {
            /* The list may wrap: gather until the line that closes the block. */
            char buf[8192];
            size_t used = 0;
            const char *q = strstr(line, "elements = {") + strlen("elements = {");
            int guard = 0;

            while (used + 256 < sizeof(buf) && guard++ < 256) {
                size_t take = strlen(q);
                if (take > sizeof(buf) - used - 1) {
                    take = sizeof(buf) - used - 1;
                }
                memcpy(buf + used, q, take);
                used += take;
                buf[used] = '\0';
                if (strchr(q, '}') != NULL || nl == NULL) {
                    break;
                }
                nl = strchr(p, '\n');
                copy = nl != NULL ? (size_t)(nl - p) : strlen(p);
                if (copy > sizeof(line) - 1) {
                    copy = sizeof(line) - 1;
                }
                memcpy(line, p, copy);
                line[copy] = '\0';
                q = line;
                p = nl != NULL ? nl + 1 : p + strlen(p);
            }
            for (const char *cp = strstr(buf, " counter packets "); cp != NULL;
                 cp = strstr(cp + 1, " counter packets ")) {
                const char *s = cp;
                char addr[STATS_KEY_MAX];
                size_t alen;
                unsigned long long packets = 0, bytes = 0;
                int idx;

                while (s > buf && s[-1] != '{' && s[-1] != ',' && s[-1] != '\n') {
                    s--;
                }
                while (s < cp && (*s == ' ' || *s == '\t')) {
                    s++;
                }
                alen = (size_t)(cp - s);
                while (alen > 0 && (s[alen - 1] == ' ' || s[alen - 1] == '\t')) {
                    alen--;
                }
                if (alen == 0 || alen >= sizeof(addr)) {
                    continue;
                }
                memcpy(addr, s, alen);
                addr[alen] = '\0';
                if (sscanf(cp, " counter packets %llu bytes %llu", &packets, &bytes) != 2) {
                    continue;
                }
                (void)packets;
                idx = find_counter(out->device, out->n_device, addr);
                if (idx < 0) {
                    if (out->n_device >= STATS_MAX_KEYS) {
                        continue;
                    }
                    idx = (int)out->n_device++;
                    memset(&out->device[idx], 0, sizeof(out->device[idx]));
                    (void)snprintf(out->device[idx].key, sizeof(out->device[idx].key),
                                   "%s", addr);
                }
                if (which > 0) {
                    out->device[idx].up = bytes;
                } else {
                    out->device[idx].down = bytes;
                }
            }
        } else if (line[0] == '}' && line[1] == '\0') {
            which = 0;
        }
    }
    (void)err;
    (void)errsz;
    return 0;
}

/* -------------------------------------------------------------- time text */

int stats_rfc3339(char *out, size_t outsz, long long epoch)
{
    struct tm tm;
    time_t t;

    if (out == NULL || outsz == 0) {
        return -1;
    }
    t = (time_t)epoch;
    if (gmtime_r(&t, &tm) == NULL) {
        return -1;
    }
    if (strftime(out, outsz, "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------- the answer */

#define STATS_KEY_HASH_CAP 512

static uint32_t fnv1a_key(const char *s)
{
    uint32_t h = 2166136261u;

    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

struct stats_entry {
    char key[STATS_KEY_MAX];
    char label[STATS_LABEL_MAX];
    unsigned long long up;
    unsigned long long down;
    unsigned long long total;
    int series;
};

struct totals_ctx {
    struct stats_entry *e;
    int16_t hash[STATS_KEY_HASH_CAP];
    size_t n;
    size_t cap;
    enum stats_dim dim;
    const struct stats_labels *labels;
    int overflow;
};

static const char *label_for(const struct stats_labels *labels, const char *key)
{
    return stats_label(labels, key);
}

/* The one rule both readers apply: a key this dimension does not name is not
 * a row for it. They must agree - a row the totals drop but the series keep
 * lands in a bucket that does not exist. */
static int dim_ignores_key(enum stats_dim dim, const char *key)
{
    return dim == STATS_DIM_DEVICE && is_multicast(key);
}

static void totals_row(void *ctx, const struct stats_row *row)
{
    struct totals_ctx *c = ctx;
    struct stats_entry *e;
    uint32_t slot;

    if (row->dim != c->dim || dim_ignores_key(row->dim, row->key)) {
        return;
    }
    slot = fnv1a_key(row->key) & (STATS_KEY_HASH_CAP - 1);
    for (size_t probe = 0; probe < STATS_KEY_HASH_CAP; probe++) {
        int16_t idx = c->hash[(slot + probe) & (STATS_KEY_HASH_CAP - 1)];

        if (idx < 0) {
            slot = (uint32_t)((slot + probe) & (STATS_KEY_HASH_CAP - 1));
            break;
        }
        if (strcmp(c->e[idx].key, row->key) == 0) {
            c->e[idx].up += row->up;
            c->e[idx].down += row->down;
            c->e[idx].total += row->up + row->down;
            return;
        }
    }
    if (c->n >= c->cap) {
        c->overflow = 1;
        return;
    }
    c->hash[slot] = (int16_t)c->n;
    e = &c->e[c->n++];
    memset(e, 0, sizeof(*e));
    (void)snprintf(e->key, sizeof(e->key), "%s", row->key);
    (void)snprintf(e->label, sizeof(e->label), "%s", label_for(c->labels, row->key));
    e->up = row->up;
    e->down = row->down;
    e->total = row->up + row->down;
}

struct series_ctx {
    const struct stats_entry *e;
    const size_t *sel;
    int16_t hash[STATS_KEY_HASH_CAP];
    size_t n_sel;
    enum stats_dim dim;
    long long from_hour;
    size_t hours_per_bucket;
    size_t nbuckets;
    unsigned long long *const *up;
    unsigned long long *const *down;
    unsigned long long *other_up;
    unsigned long long *other_down;
};

static void series_row(void *ctx, const struct stats_row *row)
{
    struct series_ctx *c = ctx;
    size_t idx;
    uint32_t slot;

    if (row->dim != c->dim || row->hour < c->from_hour ||
        dim_ignores_key(row->dim, row->key)) {
        return;
    }
    idx = (size_t)((row->hour - c->from_hour) /
                   ((long long)c->hours_per_bucket * STATS_HOUR_S));
    if (idx >= c->nbuckets) {
        return;
    }
    slot = fnv1a_key(row->key) & (STATS_KEY_HASH_CAP - 1);
    for (size_t probe = 0; probe < STATS_KEY_HASH_CAP; probe++) {
        int16_t si = c->hash[(slot + probe) & (STATS_KEY_HASH_CAP - 1)];

        if (si < 0) {
            break;
        }
        if (strcmp(c->e[c->sel[si]].key, row->key) == 0) {
            c->up[si][idx] += row->up;
            c->down[si][idx] += row->down;
            return;
        }
    }
    if (c->other_up == NULL) {
        /* No entry and no "other" bucket: the row belongs to nothing. It cannot
         * happen while both readers share dim_ignores_key; a dropped row beats a
         * crash if they ever disagree. */
        return;
    }
    c->other_up[idx] += row->up;
    c->other_down[idx] += row->down;
}

/* Where |key| sits in the configured egress order; SIZE_MAX when it is not
 * named there, so the configured interfaces keep the operator's order and
 * every other one follows alphabetically. */
static size_t egress_rank(const char *order, const char *key)
{
    char list[256];
    char *save = NULL;
    char *tok;
    size_t rank = 0;

    if (order == NULL || order[0] == '\0') {
        return (size_t)-1;
    }
    (void)snprintf(list, sizeof(list), "%s", order);
    for (tok = strtok_r(list, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ') {
            tok++;
        }
        if (strcmp(tok, key) == 0) {
            return rank;
        }
        rank++;
    }
    return (size_t)-1;
}

static int entry_before(const struct stats_entry *e, size_t a, size_t b,
                        enum stats_by by, const char *egress_order)
{
    if (by == STATS_BY_EGRESS) {
        size_t ra = egress_rank(egress_order, e[a].key);
        size_t rb = egress_rank(egress_order, e[b].key);

        if (ra != rb) {
            return ra < rb;
        }
        return strcmp(e[a].key, e[b].key) < 0;
    }
    if (e[a].total != e[b].total) {
        return e[a].total > e[b].total;
    }
    /* Equal totals are common (two idle hosts at zero): the label decides, so
     * a page that is refreshed twice does not reshuffle its own rows. */
    if (strcmp(e[a].label, e[b].label) != 0) {
        return strcmp(e[a].label, e[b].label) < 0;
    }
    return strcmp(e[a].key, e[b].key) < 0;
}

static void order_entries(const struct stats_entry *e, size_t n, enum stats_by by,
                          const char *egress_order, size_t *order)
{
    for (size_t i = 0; i < n; i++) {
        order[i] = i;
    }
    for (size_t i = 1; i < n; i++) {
        size_t key = order[i];
        size_t j = i;

        while (j > 0 && entry_before(e, key, order[j - 1], by, egress_order)) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = key;
    }
}

static void note_add(char *note, size_t cap, const char *fmt, ...)
{
    size_t used = strlen(note);
    va_list ap;

    if (used >= cap) {
        return;
    }
    if (used != 0) {
        if (used + 2 >= cap) {
            return;
        }
        note[used++] = ';';
        note[used++] = ' ';
        note[used] = '\0';
    }
    va_start(ap, fmt);
    (void)vsnprintf(note + used, cap - used, fmt, ap);
    va_end(ap);
}

int stats_query_json(const struct stats_query *q, char *out, size_t outsz,
                     char *err, size_t errsz)
{
    struct stats_entry *entries = NULL;
    size_t *order = NULL;
    size_t *sel = NULL;
    unsigned long long **up = NULL;
    unsigned long long **down = NULL;
    unsigned long long *other_up = NULL;
    unsigned long long *other_down = NULL;
    struct stats_scan scan;
    struct lg_buf b;
    char note[220] = "";
    char from_text[32] = "";
    char to_text[32] = "";
    long long from_hour;
    long long to_hour;
    size_t hours_per_bucket;
    size_t nbuckets;
    size_t n_entries = 0;
    size_t limit;
    size_t n_series = 0;
    unsigned long long total_up = 0;
    unsigned long long total_down = 0;
    int rc = -1;

    if (q == NULL || out == NULL || outsz == 0) {
        set_err(err, errsz, "no query");
        return -1;
    }
    hours_per_bucket = stats_bucket_hours(q->range);
    nbuckets = stats_window_hours(q->range) / hours_per_bucket;
    {
        long long width = (long long)hours_per_bucket * STATS_HOUR_S;
        long long now = stats_hour_epoch(q->now_hour);

        /* Aligned to the bucket so the same minute lands in the same bar for
         * every reader, and the bucket we are inside is the last one. */
        from_hour = (now - (now % width)) - (long long)(nbuckets - 1) * width;
        to_hour = now;
    }

    entries = calloc(STATS_MAX_KEYS, sizeof(*entries));
    order = calloc(STATS_MAX_KEYS, sizeof(*order));
    sel = calloc(STATS_MAX_SERIES, sizeof(*sel));
    if (entries == NULL || order == NULL || sel == NULL) {
        set_err(err, errsz, "out of memory");
        goto out;
    }
    {
        struct totals_ctx ctx;

        memset(&ctx, 0, sizeof(ctx));
        for (size_t i = 0; i < STATS_KEY_HASH_CAP; i++) {
            ctx.hash[i] = -1;
        }
        ctx.e = entries;
        ctx.cap = STATS_MAX_KEYS;
        ctx.dim = q->by == STATS_BY_DEVICE ? STATS_DIM_DEVICE : STATS_DIM_EGRESS;
        ctx.labels = q->labels;
        foreach_row_dim(q->stats_dir, from_hour, to_hour, ctx.dim, totals_row, &ctx, &scan);
        n_entries = ctx.n;
        if (ctx.overflow) {
            note_add(note, sizeof(note), "keys capped at %d", STATS_MAX_KEYS);
        }
    }
    for (size_t i = 0; i < n_entries; i++) {
        total_up += entries[i].up;
        total_down += entries[i].down;
    }
    order_entries(entries, n_entries, q->by, q->egress_order, order);
    /* One slot is kept for the remainder, so "top N" always means N series
     * plus "other" and the answer never grows past STATS_MAX_SERIES. */
    limit = (q->top == 0 || q->top >= n_entries) ? n_entries : q->top;
    if (limit > STATS_MAX_SERIES - 1) {
        limit = STATS_MAX_SERIES - 1;
    }
    for (size_t i = 0; i < limit; i++) {
        sel[i] = order[i];
        entries[sel[i]].series = 1;
    }
    n_series = limit;
    if (n_entries > limit) {
        n_series = limit + 1;
    }
    up = calloc(n_series == 0 ? 1 : n_series, sizeof(*up));
    down = calloc(n_series == 0 ? 1 : n_series, sizeof(*down));
    if (up == NULL || down == NULL) {
        set_err(err, errsz, "out of memory");
        goto out;
    }
    for (size_t i = 0; i < limit; i++) {
        up[i] = calloc(nbuckets, sizeof(**up));
        down[i] = calloc(nbuckets, sizeof(**down));
        if (up[i] == NULL || down[i] == NULL) {
            set_err(err, errsz, "out of memory");
            goto out;
        }
    }
    if (n_entries > limit) {
        other_up = calloc(nbuckets, sizeof(*other_up));
        other_down = calloc(nbuckets, sizeof(*other_down));
        if (other_up == NULL || other_down == NULL) {
            set_err(err, errsz, "out of memory");
            goto out;
        }
    }
    {
        struct series_ctx ctx;

        memset(&ctx, 0, sizeof(ctx));
        for (size_t i = 0; i < STATS_KEY_HASH_CAP; i++) {
            ctx.hash[i] = -1;
        }
        for (size_t i = 0; i < limit; i++) {
            uint32_t slot = fnv1a_key(entries[sel[i]].key) & (STATS_KEY_HASH_CAP - 1);
            for (size_t probe = 0; probe < STATS_KEY_HASH_CAP; probe++) {
                uint32_t idx = (uint32_t)((slot + probe) & (STATS_KEY_HASH_CAP - 1));
                if (ctx.hash[idx] < 0) {
                    ctx.hash[idx] = (int16_t)i;
                    break;
                }
            }
        }
        ctx.e = entries;
        ctx.sel = sel;
        ctx.n_sel = limit;
        ctx.dim = q->by == STATS_BY_DEVICE ? STATS_DIM_DEVICE : STATS_DIM_EGRESS;
        ctx.from_hour = from_hour;
        ctx.hours_per_bucket = hours_per_bucket;
        ctx.nbuckets = nbuckets;
        ctx.up = up;
        ctx.down = down;
        ctx.other_up = other_up;
        ctx.other_down = other_down;
        foreach_row_dim(q->stats_dir, from_hour, to_hour, ctx.dim, series_row, &ctx, &scan);
    }

    if (scan.files == 0) {
        note_add(note, sizeof(note), "no store files in this window");
    }
    if (scan.failed > 0) {
        note_add(note, sizeof(note), "%zu store files unreadable", scan.failed);
    }
    if (scan.skipped > 0) {
        note_add(note, sizeof(note), "%zu rows skipped", scan.skipped);
    }
    if (n_entries == 0) {
        note_add(note, sizeof(note), "no counters in this window");
    } else if (n_entries > limit) {
        note_add(note, sizeof(note), "top %zu by total bytes; the rest is summed in \"other\"",
                 limit);
    }
    if (stats_rfc3339(from_text, sizeof(from_text), from_hour) != 0 ||
        stats_rfc3339(to_text, sizeof(to_text), to_hour) != 0) {
        set_err(err, errsz, "time text");
        goto out;
    }

    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":\"v5.stats.query.v1\",\"range\":");
    lg_buf_put_json_string(&b, q->range == STATS_RANGE_MONTH ? "month" : "week");
    lg_buf_puts(&b, ",\"by\":");
    lg_buf_put_json_string(&b, q->by == STATS_BY_DEVICE ? "device" : "egress");
    lg_buf_putf(&b, ",\"as_of_ms\":%lld", q->as_of_ms);
    lg_buf_putf(&b, ",\"bucket_s\":%llu,\"buckets\":[",
                (unsigned long long)hours_per_bucket * STATS_HOUR_S);
    for (size_t i = 0; i < nbuckets; i++) {
        if (i > 0) {
            lg_buf_putc(&b, ',');
        }
        lg_buf_putf(&b, "%llu",
                    (unsigned long long)(from_hour + (long long)i *
                                         (long long)hours_per_bucket * STATS_HOUR_S));
    }
    lg_buf_puts(&b, "],\"series\":[");
    for (size_t s = 0; s < n_series; s++) {
        int is_other = (n_entries > limit && s == limit);
        const unsigned long long *sup = is_other ? other_up : up[s];
        const unsigned long long *sdown = is_other ? other_down : down[s];
        const struct stats_entry *e = is_other ? NULL : &entries[sel[s]];

        if (s > 0) {
            lg_buf_putc(&b, ',');
        }
        lg_buf_puts(&b, "{\"id\":");
        lg_buf_put_json_string(&b, is_other ? "other" : e->key);
        lg_buf_puts(&b, ",\"label\":");
        lg_buf_put_json_string(&b, is_other ? "other" : e->label);
        lg_buf_puts(&b, ",\"up\":[");
        for (size_t i = 0; i < nbuckets; i++) {
            if (i > 0) {
                lg_buf_putc(&b, ',');
            }
            lg_buf_putf(&b, "%llu", sup[i]);
        }
        lg_buf_puts(&b, "],\"down\":[");
        for (size_t i = 0; i < nbuckets; i++) {
            if (i > 0) {
                lg_buf_putc(&b, ',');
            }
            lg_buf_putf(&b, "%llu", sdown[i]);
        }
        lg_buf_puts(&b, "]}");
    }
    lg_buf_puts(&b, "],\"totals\":{\"up\":");
    lg_buf_putf(&b, "%llu", total_up);
    lg_buf_puts(&b, ",\"down\":");
    lg_buf_putf(&b, "%llu", total_down);
    lg_buf_puts(&b, "},\"from\":");
    lg_buf_put_json_string(&b, from_text);
    lg_buf_puts(&b, ",\"to\":");
    lg_buf_put_json_string(&b, to_text);
    if (note[0] != '\0') {
        lg_buf_puts(&b, ",\"note\":");
        lg_buf_put_json_string(&b, note);
    }
    lg_buf_putc(&b, '}');
    if (b.failed || b.len + 1 > outsz) {
        set_err(err, errsz, "answer exceeds %zu bytes", outsz);
        lg_buf_free(&b);
        goto out;
    }
    memcpy(out, b.data, b.len);
    out[b.len] = '\0';
    lg_buf_free(&b);
    rc = 0;

out:
    for (size_t i = 0; up != NULL && i < n_series; i++) {
        free(up[i]);
    }
    for (size_t i = 0; down != NULL && i < n_series; i++) {
        free(down[i]);
    }
    free(up);
    free(down);
    free(other_up);
    free(other_down);
    free(entries);
    free(order);
    free(sel);
    return rc;
}

/* ---- conntrack netlink accounting --------------------------------------- */

static int parse_ipv4_host(const char *s, uint32_t *out)
{
    struct in_addr a;

    if (s == NULL || inet_pton(AF_INET, s, &a) != 1) {
        return -1;
    }
    *out = ntohl(a.s_addr);
    return 0;
}

void stats_ct_fmt_ip4(uint32_t ip, char *out, size_t outsz)
{
    if (out == NULL || outsz == 0) {
        return;
    }
    (void)snprintf(out, outsz, "%u.%u.%u.%u", (unsigned)((ip >> 24) & 0xffu),
                   (unsigned)((ip >> 16) & 0xffu), (unsigned)((ip >> 8) & 0xffu),
                   (unsigned)(ip & 0xffu));
}

int stats_ct_parse_subnets(const char *spec, struct stats_ct_subnet *out, size_t max,
                           size_t *n_out)
{
    char buf[512];
    char *save = NULL;
    char *tok;
    size_t n = 0;

    if (n_out != NULL) {
        *n_out = 0;
    }
    if (spec == NULL || out == NULL || max == 0) {
        return -1;
    }
    if (strlen(spec) >= sizeof(buf)) {
        return -1;
    }
    (void)snprintf(buf, sizeof(buf), "%s", spec);
    for (tok = strtok_r(buf, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        char *slash;
        char *at;
        char *end = NULL;
        long prefix;
        uint32_t net = 0;
        uint32_t router = 0;
        uint32_t mask;

        while (*tok == ' ' || *tok == '\t') {
            tok++;
        }
        if (*tok == '\0') {
            continue;
        }
        if (n >= max) {
            return -1;
        }
        at = strchr(tok, '@');
        if (at != NULL) {
            *at = '\0';
            if (parse_ipv4_host(at + 1, &router) != 0) {
                return -1;
            }
        }
        slash = strchr(tok, '/');
        if (slash == NULL) {
            return -1;
        }
        *slash = '\0';
        if (parse_ipv4_host(tok, &net) != 0) {
            return -1;
        }
        errno = 0;
        prefix = strtol(slash + 1, &end, 10);
        if (end == slash + 1 || *end != '\0' || errno != 0 || prefix < 1 || prefix > 32) {
            return -1;
        }
        mask = prefix == 32 ? 0xffffffffu : (0xffffffffu << (32 - (int)prefix));
        out[n].net = net & mask;
        out[n].mask = mask;
        out[n].router = router;
        n++;
    }
    if (n_out != NULL) {
        *n_out = n;
    }
    return n > 0 ? 0 : -1;
}

static int ip4_is_special(uint32_t ip)
{
    /* Multicast 224.0.0.0/4, loopback 127.0.0.0/8, unspecified 0/8, bcast. */
    if ((ip & 0xf0000000u) == 0xe0000000u) {
        return 1;
    }
    if ((ip & 0xff000000u) == 0x7f000000u || (ip & 0xff000000u) == 0u || ip == 0xffffffffu) {
        return 1;
    }
    return 0;
}

static int find_client_subnet(const struct stats_ct_subnet *subnets, size_t n_subnets,
                              uint32_t ip, int *is_router)
{
    if (is_router != NULL) {
        *is_router = 0;
    }
    for (size_t i = 0; i < n_subnets; i++) {
        if ((ip & subnets[i].mask) == subnets[i].net) {
            if (subnets[i].router != 0 && ip == subnets[i].router) {
                if (is_router != NULL) {
                    *is_router = 1;
                }
            }
            return (int)i;
        }
    }
    return -1;
}

int stats_ct_classify(const struct stats_ct_subnet *subnets, size_t n_subnets,
                      uint32_t orig_src, uint32_t orig_dst,
                      uint32_t reply_src, uint32_t reply_dst,
                      uint64_t orig_bytes, uint64_t reply_bytes,
                      uint32_t *client_ip_out, uint64_t *up_out, uint64_t *down_out)
{
    int src_sub, dst_sub, rsrc_sub;
    int src_rtr = 0, dst_rtr = 0, rsrc_rtr = 0;

    if (subnets == NULL || n_subnets == 0 || client_ip_out == NULL ||
        up_out == NULL || down_out == NULL) {
        return 0;
    }
    if (ip4_is_special(orig_src) || ip4_is_special(orig_dst)) {
        return 0;
    }
    src_sub = find_client_subnet(subnets, n_subnets, orig_src, &src_rtr);
    dst_sub = find_client_subnet(subnets, n_subnets, orig_dst, &dst_rtr);
    /* Outbound flow initiated by a client (LAN/guest -> WAN). */
    if (src_sub >= 0 && !src_rtr && dst_sub < 0) {
        *client_ip_out = orig_src;
        *up_out = orig_bytes;
        *down_out = reply_bytes;
        return 1;
    }
    /* Inbound DNAT / port-forwarded flow (WAN -> LAN host via reply tuple). */
    if (src_sub < 0 && !ip4_is_special(reply_src) && !ip4_is_special(reply_dst)) {
        rsrc_sub = find_client_subnet(subnets, n_subnets, reply_src, &rsrc_rtr);
        if (rsrc_sub >= 0 && !rsrc_rtr && !(dst_sub >= 0 && dst_rtr && orig_dst != reply_src)) {
            /* Exclude local connections terminated on the router itself unless
             * DNAT translated orig_dst (WAN IP) to reply_src (LAN host). */
            *client_ip_out = reply_src;
            *down_out = orig_bytes;
            *up_out = reply_bytes;
            return 1;
        }
    }
    (void)dst_rtr;
    return 0;
}

static uint32_t ct_hash_id(uint32_t id)
{
    id ^= id >> 16;
    id *= 0x7feb352du;
    id ^= id >> 15;
    id *= 0x846ca68bu;
    id ^= id >> 16;
    return id & (STATS_CT_HASH_CAP - 1u);
}

static struct stats_ct_slot *ct_find_slot(struct stats_ct_tracker *t, uint32_t id,
                                          struct stats_ct_slot **free_slot_out)
{
    uint32_t h = ct_hash_id(id);
    struct stats_ct_slot *first_free = NULL;

    for (size_t probe = 0; probe < STATS_CT_HASH_CAP; probe++) {
        uint32_t idx = (uint32_t)((h + probe) & (STATS_CT_HASH_CAP - 1u));
        struct stats_ct_slot *s = &t->slots[idx];

        if (s->state == 0) {
            if (free_slot_out != NULL) {
                *free_slot_out = first_free != NULL ? first_free : s;
            }
            return NULL;
        }
        if (s->state == 2) {
            if (first_free == NULL) {
                first_free = s;
            }
            continue;
        }
        if (s->id == id) {
            return s;
        }
    }
    if (free_slot_out != NULL) {
        *free_slot_out = first_free;
    }
    return NULL;
}

static void ct_rehash(struct stats_ct_tracker *t)
{
    struct stats_ct_slot *tmp = calloc(STATS_CT_HASH_CAP, sizeof(*tmp));

    if (tmp == NULL) {
        return;
    }
    t->n_active = 0;
    t->n_tombstones = 0;
    for (size_t i = 0; i < STATS_CT_HASH_CAP; i++) {
        if (t->slots[i].state != 1) {
            continue;
        }
        uint32_t h = ct_hash_id(t->slots[i].id);
        for (size_t probe = 0; probe < STATS_CT_HASH_CAP; probe++) {
            uint32_t idx = (uint32_t)((h + probe) & (STATS_CT_HASH_CAP - 1u));
            if (tmp[idx].state == 0) {
                tmp[idx] = t->slots[i];
                t->n_active++;
                break;
            }
        }
    }
    memcpy(t->slots, tmp, sizeof(t->slots));
    free(tmp);
}

static void ct_add_total(struct stats_ct_tracker *t, uint32_t client_ip,
                         uint64_t up, uint64_t down)
{
    char key[STATS_KEY_MAX];
    int idx;

    if (up == 0 && down == 0) {
        return;
    }
    stats_ct_fmt_ip4(client_ip, key, sizeof(key));
    idx = find_counter(t->totals, t->n_totals, key);
    if (idx >= 0) {
        t->totals[idx].up += up;
        t->totals[idx].down += down;
    } else if (t->n_totals < STATS_MAX_KEYS) {
        struct stats_counter *c = &t->totals[t->n_totals++];
        memset(c, 0, sizeof(*c));
        (void)snprintf(c->key, sizeof(c->key), "%s", key);
        c->up = up;
        c->down = down;
    }
}

void stats_ct_tracker_init(struct stats_ct_tracker *t,
                           const struct stats_ct_subnet *subnets, size_t n_subnets)
{
    if (t == NULL) {
        return;
    }
    memset(t, 0, sizeof(*t));
    if (subnets != NULL && n_subnets > 0) {
        size_t copy = n_subnets < STATS_CT_MAX_SUBNETS ? n_subnets : STATS_CT_MAX_SUBNETS;
        memcpy(t->subnets, subnets, copy * sizeof(subnets[0]));
        t->n_subnets = copy;
    }
}

void stats_ct_on_destroy(struct stats_ct_tracker *t, uint32_t id, uint32_t client_ip,
                         uint64_t final_up, uint64_t final_down)
{
    struct stats_ct_slot *s;

    if (t == NULL || client_ip == 0) {
        return;
    }
    s = ct_find_slot(t, id, NULL);
    if (s != NULL) {
        uint64_t du = final_up >= s->up ? final_up - s->up : final_up;
        uint64_t dd = final_down >= s->down ? final_down - s->down : final_down;
        if (t->primed) {
            ct_add_total(t, s->client_ip != 0 ? s->client_ip : client_ip, du, dd);
        }
        s->state = 2;
        if (t->n_active > 0) {
            t->n_active--;
        }
        t->n_tombstones++;
        return;
    }
    if (t->primed) {
        ct_add_total(t, client_ip, final_up, final_down);
    }
}

void stats_ct_begin_dump(struct stats_ct_tracker *t)
{
    if (t == NULL) {
        return;
    }
    t->gen++;
    if (t->gen == 0) {
        t->gen = 1;
    }
}

void stats_ct_on_dump(struct stats_ct_tracker *t, uint32_t id, uint32_t client_ip,
                      uint64_t cur_up, uint64_t cur_down)
{
    struct stats_ct_slot *free_slot = NULL;
    struct stats_ct_slot *s;

    if (t == NULL || client_ip == 0) {
        return;
    }
    s = ct_find_slot(t, id, &free_slot);
    if (s != NULL) {
        if (t->primed) {
            /* A smaller counter means an ID reuse after a missed destroy event. */
            uint64_t du = (cur_up >= s->up && cur_down >= s->down) ? (cur_up - s->up) : cur_up;
            uint64_t dd = (cur_up >= s->up && cur_down >= s->down) ? (cur_down - s->down) : cur_down;
            ct_add_total(t, client_ip, du, dd);
        }
        s->client_ip = client_ip;
        s->up = cur_up;
        s->down = cur_down;
        s->seen_gen = t->gen;
        return;
    }
    if (t->primed) {
        ct_add_total(t, client_ip, cur_up, cur_down);
    }
    if (free_slot != NULL && t->n_active < (STATS_CT_HASH_CAP - 64)) {
        if (free_slot->state == 2 && t->n_tombstones > 0) {
            t->n_tombstones--;
        }
        free_slot->id = id;
        free_slot->client_ip = client_ip;
        free_slot->up = cur_up;
        free_slot->down = cur_down;
        free_slot->seen_gen = t->gen;
        free_slot->state = 1;
        t->n_active++;
    }
}

void stats_ct_end_dump(struct stats_ct_tracker *t)
{
    if (t == NULL) {
        return;
    }
    for (size_t i = 0; i < STATS_CT_HASH_CAP; i++) {
        if (t->slots[i].state == 1 && t->slots[i].seen_gen != t->gen) {
            t->slots[i].state = 2;
            if (t->n_active > 0) {
                t->n_active--;
            }
            t->n_tombstones++;
        }
    }
    if (t->n_tombstones > 512) {
        ct_rehash(t);
    }
    t->primed = 1;
}

void stats_ct_export(const struct stats_ct_tracker *t, struct stats_sample *out)
{
    if (t == NULL || out == NULL) {
        return;
    }
    out->n_device = 0;
    for (size_t i = 0; i < t->n_totals && out->n_device < STATS_MAX_KEYS; i++) {
        out->device[out->n_device++] = t->totals[i];
    }
}

void stats_ct_consume_delta(struct stats_ct_tracker *t, struct stats_sample *delta)
{
    if (t == NULL || delta == NULL) {
        return;
    }
    delta->n_device = 0;
    for (size_t i = 0; i < t->n_totals; i++) {
        const struct stats_counter *cur = &t->totals[i];
        int idx = find_counter(t->prev_exported, t->n_prev_exported, cur->key);
        struct stats_counter d;

        memset(&d, 0, sizeof(d));
        (void)snprintf(d.key, sizeof(d.key), "%s", cur->key);
        if (idx >= 0) {
            d.up = cur->up >= t->prev_exported[idx].up ? cur->up - t->prev_exported[idx].up : 0;
            d.down = cur->down >= t->prev_exported[idx].down
                         ? cur->down - t->prev_exported[idx].down
                         : 0;
            t->prev_exported[idx] = *cur;
        } else {
            d.up = cur->up;
            d.down = cur->down;
            if (t->n_prev_exported < STATS_MAX_KEYS) {
                t->prev_exported[t->n_prev_exported++] = *cur;
            }
        }
        if ((d.up > 0 || d.down > 0) && delta->n_device < STATS_MAX_KEYS) {
            delta->device[delta->n_device++] = d;
        }
    }
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t *p)
{
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8) | (uint64_t)p[7];
}

static void parse_tuple_ip4(const uint8_t *buf, size_t len,
                            uint32_t *src, uint32_t *dst, int *found)
{
    size_t off = 0;

    while (off + sizeof(struct nlattr) <= len) {
        struct nlattr na;
        size_t pay_off = off + NLA_HDRLEN;
        size_t pay_len;
        uint16_t type;

        memcpy(&na, buf + off, sizeof(na));
        if (na.nla_len < NLA_HDRLEN || off + na.nla_len > len) {
            break;
        }
        pay_len = na.nla_len - NLA_HDRLEN;
        type = na.nla_type & NLA_TYPE_MASK;
        if (type == CTA_TUPLE_IP) {
            size_t ioff = 0;
            const uint8_t *ipbuf = buf + pay_off;
            int got_s = 0, got_d = 0;
            while (ioff + sizeof(struct nlattr) <= pay_len) {
                struct nlattr ina;
                size_t ipay_off = ioff + NLA_HDRLEN;
                size_t ipay_len;
                uint16_t itype;

                memcpy(&ina, ipbuf + ioff, sizeof(ina));
                if (ina.nla_len < NLA_HDRLEN || ioff + ina.nla_len > pay_len) {
                    break;
                }
                ipay_len = ina.nla_len - NLA_HDRLEN;
                itype = ina.nla_type & NLA_TYPE_MASK;
                if (itype == CTA_IP_V4_SRC && ipay_len == 4) {
                    *src = read_be32(ipbuf + ipay_off);
                    got_s = 1;
                } else if (itype == CTA_IP_V4_DST && ipay_len == 4) {
                    *dst = read_be32(ipbuf + ipay_off);
                    got_d = 1;
                }
                ioff += (size_t)NLA_ALIGN(ina.nla_len);
            }
            if (got_s && got_d) {
                *found = 1;
            }
        }
        off += (size_t)NLA_ALIGN(na.nla_len);
    }
}

static void parse_counters(const uint8_t *buf, size_t len, uint64_t *bytes, int *found)
{
    size_t off = 0;

    while (off + sizeof(struct nlattr) <= len) {
        struct nlattr na;
        size_t pay_off = off + NLA_HDRLEN;
        size_t pay_len;
        uint16_t type;

        memcpy(&na, buf + off, sizeof(na));
        if (na.nla_len < NLA_HDRLEN || off + na.nla_len > len) {
            break;
        }
        pay_len = na.nla_len - NLA_HDRLEN;
        type = na.nla_type & NLA_TYPE_MASK;
        if (type == CTA_COUNTERS_BYTES && pay_len == 8) {
            *bytes = read_be64(buf + pay_off);
            *found = 1;
        } else if (type == CTA_COUNTERS32_BYTES && pay_len == 4) {
            *bytes = (uint64_t)read_be32(buf + pay_off);
            *found = 1;
        }
        off += (size_t)NLA_ALIGN(na.nla_len);
    }
}

int stats_ct_parse_nlmsg(const void *nlh_ptr, size_t max_bytes,
                         struct stats_ct_event *out)
{
    const struct nlmsghdr *nlh = (const struct nlmsghdr *)nlh_ptr;
    struct nfgenmsg nfg;
    const uint8_t *attr;
    size_t attr_len;
    size_t hdr_and_gen = NLMSG_HDRLEN + NLMSG_ALIGN(sizeof(struct nfgenmsg));
    uint8_t msg_type;
    size_t off = 0;

    if (nlh_ptr == NULL || out == NULL || max_bytes < NLMSG_HDRLEN) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (nlh->nlmsg_len < NLMSG_HDRLEN || nlh->nlmsg_len > max_bytes) {
        return -1;
    }
    if (nlh->nlmsg_type == NLMSG_NOOP || nlh->nlmsg_type == NLMSG_DONE) {
        return 0;
    }
    if (nlh->nlmsg_type == NLMSG_ERROR) {
        struct nlmsgerr nerr;
        if (nlh->nlmsg_len < NLMSG_HDRLEN + sizeof(nerr)) {
            return -1;
        }
        memcpy(&nerr, (const uint8_t *)nlh_ptr + NLMSG_HDRLEN, sizeof(nerr));
        return nerr.error == 0 ? 0 : -1;
    }
    if (NFNL_SUBSYS_ID(nlh->nlmsg_type) != NFNL_SUBSYS_CTNETLINK) {
        return 0;
    }
    if (nlh->nlmsg_len < hdr_and_gen) {
        return -1;
    }
    memcpy(&nfg, (const uint8_t *)nlh_ptr + NLMSG_HDRLEN, sizeof(nfg));
    if (nfg.nfgen_family != AF_INET) {
        return 0;
    }
    msg_type = NFNL_MSG_TYPE(nlh->nlmsg_type);
    out->is_delete = (msg_type == IPCTNL_MSG_CT_DELETE);

    attr = (const uint8_t *)nlh_ptr + hdr_and_gen;
    attr_len = nlh->nlmsg_len - hdr_and_gen;
    while (off + sizeof(struct nlattr) <= attr_len) {
        struct nlattr na;
        size_t pay_off = off + NLA_HDRLEN;
        size_t pay_len;
        uint16_t type;

        memcpy(&na, attr + off, sizeof(na));
        if (na.nla_len < NLA_HDRLEN || off + na.nla_len > attr_len) {
            break;
        }
        pay_len = na.nla_len - NLA_HDRLEN;
        type = na.nla_type & NLA_TYPE_MASK;
        if (type == CTA_TUPLE_ORIG) {
            parse_tuple_ip4(attr + pay_off, pay_len, &out->orig_src, &out->orig_dst,
                            &out->has_orig);
        } else if (type == CTA_TUPLE_REPLY) {
            parse_tuple_ip4(attr + pay_off, pay_len, &out->reply_src, &out->reply_dst,
                            &out->has_reply);
        } else if (type == CTA_COUNTERS_ORIG) {
            parse_counters(attr + pay_off, pay_len, &out->orig_bytes, &out->has_orig_cnt);
        } else if (type == CTA_COUNTERS_REPLY) {
            parse_counters(attr + pay_off, pay_len, &out->reply_bytes, &out->has_reply_cnt);
        } else if (type == CTA_ID && pay_len == 4) {
            out->id = read_be32(attr + pay_off);
            out->has_id = 1;
        }
        off += (size_t)NLA_ALIGN(na.nla_len);
    }
    if (!out->has_orig || !out->has_reply || !out->has_id ||
        (!out->has_orig_cnt && !out->has_reply_cnt)) {
        return 0;
    }
    return 1;
}

