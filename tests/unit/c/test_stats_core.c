/* test_stats_core - the host half of the statistics reader plane.
 *
 * Every rule v5statsd can get wrong is in stats_core: what a counter delta
 * means after a reload, which hour a sample belongs to, what a reader owes the
 * duplicate rows a periodic flush leaves, and which devices an answer shows.
 * This judges all of them without a device, a kernel counter or a lease file -
 * a week of traffic must not be the first place a bucketing error shows up.
 *
 * The venue is mkdtemp under /tmp: no /data, no /sys, nothing of the host's.
 */
#define _GNU_SOURCE
#include "stats_core.h"
#include "lg_json.h"

#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>

#ifndef NFNETLINK_V0
#define NFNETLINK_V0 0
#endif

static int failures;
static int checks;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

static void check_str(const char *got, const char *want, const char *what, int line)
{
    checks++;
    if (got == NULL || strcmp(got, want) != 0) {
        printf("FAIL line %d: %s:\n  got  '%s'\n  want '%s'\n", line, what,
               got != NULL ? got : "(null)", want);
        failures++;
    }
}

#define CHECK_STR(got, want) check_str((got), (want), #got, __LINE__)

/* 2023-11-14T22:00:00Z, one hour boundary: every fixture below is built from
 * this instant so the assertions can name an exact bucket index. */
static const long long k_hour = 1699999200;

static char root[512];
static char answer[STATS_ANSWER_MAX];
/* The row count of a flush the test does not assert on. */
static size_t flushed;

/* A dummy hardware address, composed from numbers instead of written as a
 * literal: leak_check (ADR-0004, invariant 4) fails any MAC-shaped string in
 * git, fixtures included, and it is right to. */
static const char *dummy_mac(char *out, size_t outsz, unsigned n)
{
    (void)snprintf(out, outsz, "%02x:%02x:%02x:%02x:%02x:%02x", 0x02, 0, 0, 0, 0x40, n);
    return out;
}

static void count(struct stats_counter *c, const char *key, unsigned long long up,
                  unsigned long long down)
{
    memset(c, 0, sizeof(*c));
    (void)snprintf(c->key, sizeof(c->key), "%s", key);
    c->up = up;
    c->down = down;
}

/* A caller-owned buffer, not a shared static: a test that asks for two venues
 * must not have its first path rewritten under it (this bit once - the store
 * query then read a directory that did not exist and looked like a summing
 * bug). */
static void venue(char *out, size_t outsz, const char *tag)
{
    (void)snprintf(out, outsz, "%s/%s", root, tag);
}

static struct lg_json *query(const char *dir, enum stats_range range, enum stats_by by,
                             size_t top, long long now_hour, const char *order,
                             const struct stats_labels *labels, char *err, size_t errsz)
{
    struct stats_query q;
    struct lg_json *doc;
    char reason[160] = "";

    memset(&q, 0, sizeof(q));
    q.stats_dir = dir;
    q.range = range;
    q.by = by;
    q.top = top;
    q.egress_order = order;
    q.now_hour = now_hour;
    q.as_of_ms = 1700000000123LL;
    q.labels = labels;
    if (stats_query_json(&q, answer, sizeof(answer), reason, sizeof(reason)) != 0) {
        (void)snprintf(err, errsz, "%s", reason);
        return NULL;
    }
    doc = lg_json_parse(answer, err, errsz);
    return doc;
}

static void test_delta(void)
{
    struct stats_delta_state st;
    struct stats_sample now;
    struct stats_sample delta;
    unsigned long long resets = 0;

    memset(&st, 0, sizeof(st));
    memset(&now, 0, sizeof(now));
    now.n_egress = 1;
    count(&now.egress[0], "eth1", 100, 200);
    CHECK(stats_delta(&st, &now, &delta, &resets) == 0);
    CHECK(delta.n_egress == 1);
    /* First sight is not a delta: the counter's history happened before the
     * daemon existed, and billing it to now would invent traffic. */
    CHECK(delta.egress[0].up == 0);
    CHECK(delta.egress[0].down == 0);
    CHECK(resets == 0);

    count(&now.egress[0], "eth1", 150, 260);
    CHECK(stats_delta(&st, &now, &delta, &resets) == 0);
    CHECK(delta.egress[0].up == 50);
    CHECK(delta.egress[0].down == 60);
    CHECK(resets == 0);

    /* A reload zeroes the kernel's counters: a smaller reading is not negative
     * traffic, it is an event - and the byte gap is never invented. */
    count(&now.egress[0], "eth1", 10, 300);
    CHECK(stats_delta(&st, &now, &delta, &resets) == 0);
    CHECK(delta.egress[0].up == 0);
    CHECK(delta.egress[0].down == 40);
    CHECK(resets == 1);

    /* A second key appears: it joins with zero and is remembered from then on. */
    now.n_egress = 2;
    count(&now.egress[1], "wwan0", 7, 9);
    CHECK(stats_delta(&st, &now, &delta, &resets) == 0);
    CHECK(delta.n_egress == 2);
    CHECK(delta.egress[1].up == 0);
    count(&now.egress[1], "wwan0", 12, 9);
    CHECK(stats_delta(&st, &now, &delta, &resets) == 0);
    CHECK(delta.egress[1].up == 5);
    CHECK(delta.egress[1].down == 0); /* unchanged, not reset */
    CHECK(resets == 1);

    /* Both counters can roll at once: two events, one sample. */
    count(&now.egress[0], "eth1", 1, 1);
    CHECK(stats_delta(&st, &now, &delta, &resets) == 0);
    CHECK(resets == 3);
    CHECK(delta.egress[0].up == 0);
    CHECK(delta.egress[0].down == 0);
}

static void test_hours(void)
{
    struct stats_accum a;
    struct stats_sample d;

    CHECK(stats_hour_epoch(k_hour) == k_hour);
    CHECK(stats_hour_epoch(k_hour + 1) == k_hour);
    CHECK(stats_hour_epoch(k_hour + 3599) == k_hour);
    CHECK(stats_hour_epoch(k_hour + 3600) == k_hour + 3600);
    CHECK(stats_hour_epoch(0) == 0);
    CHECK(stats_window_hours(STATS_RANGE_WEEK) == STATS_BUCKETS_WEEK);
    CHECK(stats_window_hours(STATS_RANGE_MONTH) == STATS_BUCKETS_MONTH);
    CHECK(stats_bucket_hours(STATS_RANGE_WEEK) == 1);
    CHECK(stats_bucket_hours(STATS_RANGE_MONTH) == STATS_HOURS_PER_BUCKET_MONTH);

    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    d.n_egress = 1;
    count(&d.egress[0], "eth1", 10, 20);
    stats_accum_add(&a, &d);
    stats_accum_add(&a, &d);
    /* Two ticks in one hour are one hour's traffic: the accumulator adds, the
     * store row does not. */
    CHECK(a.sums.n_egress == 1);
    CHECK(a.sums.egress[0].up == 20);
    CHECK(a.sums.egress[0].down == 40);
}

struct sum_ctx {
    size_t rows;
    unsigned long long up;
    unsigned long long down;
    long long first_hour;
    long long last_hour;
};

static void sum_row(void *ctx, const struct stats_row *row)
{
    struct sum_ctx *c = ctx;

    if (c->rows == 0) {
        c->first_hour = row->hour;
    }
    c->last_hour = row->hour;
    c->rows++;
    c->up += row->up;
    c->down += row->down;
}

static size_t file_lines(const char *path, char *first, size_t firstsz)
{
    FILE *f = fopen(path, "r");
    char line[512];
    size_t n = 0;

    if (first != NULL && firstsz > 0) {
        first[0] = '\0';
    }
    if (f == NULL) {
        return 0;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        if (n == 0 && first != NULL && firstsz > 0) {
            size_t len = strlen(line);

            if (len >= firstsz) {
                len = firstsz - 1;
            }
            memcpy(first, line, len);
            first[len] = '\0';
        }
        n++;
    }
    (void)fclose(f);
    return n;
}

static void test_store(void)
{
    char dir[640];

    venue(dir, sizeof(dir), "store");
    struct stats_accum a;
    struct stats_sample d;
    struct stats_row row;
    struct stats_scan scan;
    struct sum_ctx sum;
    struct lg_json *doc;
    char path[640];
    char first[256];
    char err[160] = "";
    size_t rows = 0;

    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    d.n_egress = 1;
    count(&d.egress[0], "eth1", 10, 20);
    d.n_device = 1;
    count(&d.device[0], "10.0.0.5", 100, 200);

    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &rows, err, sizeof(err)) == 0);
    CHECK(rows == 2);
    /* The accumulator is emptied by a flush, so the next flush writes only
     * what happened after it - the reader sums rows, and a cumulative row per
     * flush would count the same bytes twelve times an hour. */
    CHECK(a.sums.n_egress == 0);
    CHECK(a.sums.n_device == 0);

    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &rows, err, sizeof(err)) == 0);
    CHECK(rows == 2);

    CHECK(stats_store_path(path, sizeof(path), dir, k_hour) == 0);
    CHECK(strstr(path, "2023-11.tsv") != NULL);
    CHECK(file_lines(path, first, sizeof(first)) == 5); /* header + 4 rows */
    CHECK_STR(first, "# v5.stats.v1 hour_epoch\tdim\tkey\tup\tdown\n");

    /* Both flushes are visible to the reader: two rows per (hour, dim, key),
     * which is the duplicate the summing path exists for. */
    memset(&sum, 0, sizeof(sum));
    memset(&scan, 0, sizeof(scan));
    stats_foreach_row(dir, k_hour, k_hour, sum_row, &sum, &scan);
    CHECK(scan.rows == 4);
    CHECK(scan.skipped == 0);

    /* A row parses, and a comment does not. */
    CHECK(stats_tsv_parse_row("1699999200\tegress\teth1\t11\t22\n", &row) == 0);
    CHECK(row.hour == k_hour);
    CHECK(row.dim == STATS_DIM_EGRESS);
    CHECK_STR(row.key, "eth1");
    CHECK(row.up == 11);
    CHECK(row.down == 22);
    CHECK(stats_tsv_parse_row("# v5.stats.v1 hour_epoch\tdim\tkey\tup\tdown\n", &row) != 0);
    CHECK(stats_tsv_parse_row("\n", &row) != 0);
    CHECK(stats_tsv_parse_row("1699999200\twan\teth1\t1\t2\n", &row) != 0);
    CHECK(stats_tsv_parse_row("1699999200\tegress\teth1\tx\t2\n", &row) != 0);

    /* The file list STATUS reports. */
    {
        char names[STATS_MAX_FILES][32];
        char missing[640];
        size_t files = 0;

        CHECK(stats_store_files(dir, names, STATS_MAX_FILES, &files) == 0);
        CHECK(files == 1);
        CHECK_STR(names[0], "2023-11.tsv");
        venue(missing, sizeof(missing), "no-such-dir");
        CHECK(stats_store_files(missing, names, STATS_MAX_FILES, &files) != 0);
    }

    /* The reader sums the duplicate rows: 20 up and 40 down for the hour. */
    doc = query(dir, STATS_RANGE_WEEK, STATS_BY_EGRESS, 0, k_hour, "eth1", NULL, err,
                sizeof(err));
    CHECK(doc != NULL);
    if (doc != NULL) {
        const struct lg_json *series = lg_json_obj_get(doc, "series");
        const struct lg_json *s0 = lg_json_at(series, 0);
        const struct lg_json *up = lg_json_obj_get(s0, "up");
        const struct lg_json *totals = lg_json_obj_get(doc, "totals");

        CHECK(lg_json_len(series) == 1);
        CHECK(lg_json_int(lg_json_at(up, STATS_BUCKETS_WEEK - 1), -1) == 20);
        CHECK(lg_json_int(lg_json_obj_get(totals, "up"), -1) == 20);
        CHECK(lg_json_int(lg_json_obj_get(totals, "down"), -1) == 40);
        lg_json_free(doc);
    }
}

static void test_rollover(void)
{
    char dir[640];

    venue(dir, sizeof(dir), "rollover");
    struct stats_accum a;
    struct stats_sample d;
    struct sum_ctx sum;
    struct stats_scan scan;
    char err[160] = "";
    size_t rows = 0;

    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    d.n_egress = 1;
    count(&d.egress[0], "eth1", 5, 5);
    stats_accum_add(&a, &d);
    /* The rollover path the daemon runs: flush what the old hour accumulated,
     * then start the new hour. The rows must stay tagged with the old hour. */
    CHECK(stats_tsv_flush(dir, &a, &rows, err, sizeof(err)) == 0);
    CHECK(rows == 1);
    a.hour = k_hour + STATS_HOUR_S;
    count(&d.egress[0], "eth1", 7, 9);
    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &rows, err, sizeof(err)) == 0);
    CHECK(rows == 1);

    memset(&sum, 0, sizeof(sum));
    memset(&scan, 0, sizeof(scan));
    stats_foreach_row(dir, k_hour, k_hour + STATS_HOUR_S, sum_row, &sum, &scan);
    CHECK(scan.files == 1);
    CHECK(scan.skipped == 0);
    CHECK(sum.rows == 2);
    CHECK(sum.up == 12);
    CHECK(sum.down == 14);
    CHECK(sum.first_hour == k_hour);
    CHECK(sum.last_hour == k_hour + STATS_HOUR_S);

    /* A window that ends before the second hour excludes it: the filter is on
     * the row's own hour, not on the file it lives in. */
    memset(&sum, 0, sizeof(sum));
    stats_foreach_row(dir, k_hour, k_hour, sum_row, &sum, &scan);
    CHECK(sum.rows == 1);
    CHECK(sum.up == 5);
}

static void test_window(void)
{
    char dir[640];

    venue(dir, sizeof(dir), "window");
    struct stats_accum a;
    struct stats_sample d;
    struct lg_json *doc;
    char err[160] = "";

    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    d.n_egress = 1;
    count(&d.egress[0], "eth1", 4096, 8192);
    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &flushed, err, sizeof(err)) == 0);

    /* Five hours later the same traffic sits at index 168-1-5 and every hour
     * after it is a zero, not a gap: the page draws a bucket per hour or it
     * draws a lie about the shape of the week. */
    doc = query(dir, STATS_RANGE_WEEK, STATS_BY_EGRESS, 0, k_hour + 5 * STATS_HOUR_S, "eth1",
                NULL, err, sizeof(err));
    CHECK(doc != NULL);
    if (doc != NULL) {
        const struct lg_json *buckets = lg_json_obj_get(doc, "buckets");
        const struct lg_json *series = lg_json_obj_get(doc, "series");
        const struct lg_json *s0 = lg_json_at(series, 0);
        const struct lg_json *up = lg_json_obj_get(s0, "up");
        const struct lg_json *down = lg_json_obj_get(s0, "down");
        unsigned long long total = 0;

        CHECK(lg_json_len(buckets) == STATS_BUCKETS_WEEK);
        CHECK(lg_json_len(up) == STATS_BUCKETS_WEEK);
        CHECK(lg_json_len(down) == STATS_BUCKETS_WEEK);
        CHECK(lg_json_int(lg_json_at(buckets, 0), -1) == k_hour - 162 * STATS_HOUR_S);
        CHECK(lg_json_int(lg_json_at(buckets, STATS_BUCKETS_WEEK - 1), -1) ==
              k_hour + 5 * STATS_HOUR_S);
        for (size_t i = 0; i < lg_json_len(up); i++) {
            total += (unsigned long long)lg_json_int(lg_json_at(up, i), 0);
        }
        CHECK(total == 4096);
        /* index 162 holds the hour k_hour; 161 is the hour before it and 163
         * the hour after, both empty. */
        CHECK(lg_json_int(lg_json_at(up, STATS_BUCKETS_WEEK - 6), -1) == 4096);
        CHECK(lg_json_int(lg_json_at(down, STATS_BUCKETS_WEEK - 6), -1) == 8192);
        CHECK(lg_json_int(lg_json_at(up, STATS_BUCKETS_WEEK - 7), -1) == 0);
        CHECK(lg_json_int(lg_json_at(up, STATS_BUCKETS_WEEK - 5), -1) == 0);
        lg_json_free(doc);
    }

    /* The month range is the same arithmetic folded four hours to a bucket:
     * 720 hours of store, 180 points in the answer (a chart cannot carry 720,
     * and twelve devices of hourly JSON is past the transport's 128 KiB). */
    doc = query(dir, STATS_RANGE_MONTH, STATS_BY_EGRESS, 0, k_hour, "eth1", NULL, err,
                sizeof(err));
    CHECK(doc != NULL);
    if (doc != NULL) {
        const struct lg_json *buckets = lg_json_obj_get(doc, "buckets");
        const struct lg_json *series = lg_json_obj_get(doc, "series");
        const struct lg_json *s0 = lg_json_at(series, 0);

        CHECK_STR(lg_json_get_str(doc, "range", ""), "month");
        CHECK(lg_json_len(buckets) ==
              STATS_BUCKETS_MONTH / STATS_HOURS_PER_BUCKET_MONTH);
        CHECK(lg_json_len(lg_json_obj_get(s0, "up")) ==
              STATS_BUCKETS_MONTH / STATS_HOURS_PER_BUCKET_MONTH);
        CHECK(lg_json_len(lg_json_obj_get(s0, "down")) ==
              STATS_BUCKETS_MONTH / STATS_HOURS_PER_BUCKET_MONTH);
        CHECK(lg_json_get_int(doc, "bucket_s", 0) ==
              STATS_HOURS_PER_BUCKET_MONTH * STATS_HOUR_S);
        lg_json_free(doc);
    }

    /* No store at all is an answerable state: a full week of zeros and a note,
     * because a reader that fails on an empty disk cannot report a fresh box. */
    {
        char empty[640];

        venue(empty, sizeof(empty), "empty");
        doc = query(empty, STATS_RANGE_WEEK, STATS_BY_EGRESS, 0, k_hour, "eth1", NULL, err,
                    sizeof(err));
    }
    CHECK(doc != NULL);
    if (doc != NULL) {
        const struct lg_json *series = lg_json_obj_get(doc, "series");

        CHECK(lg_json_len(series) == 0);
        CHECK(lg_json_int(lg_json_obj_get(lg_json_obj_get(doc, "totals"), "up"), -1) == 0);
        CHECK(strstr(lg_json_get_str(doc, "note", ""), "no store files") != NULL);
        lg_json_free(doc);
    }
}

/* The box's nft is built without JSON support: the text rendering is the
 * source, and this is that rendering verbatim (2026-11-22, the traffic plane's
 * first boot). Wrapped lists, a second address, and the closing brace. */
static void test_nft_text(void)
{
    static const char *text =
        "table inet v5 {\n"
        "\tset clients4_up {\n"
        "\t\ttype ipv4_addr\n"
        "\t\tsize 256\t# count 2\n"
        "\t\tflags dynamic,timeout\n"
        "\t\tcounter\n"
        "\t\ttimeout 1h\n"
        "\t\telements = { 192.168.9.156 counter packets 7 bytes 442 expires 59m47s690ms,\n"
        "\t\t             10.0.0.5 counter packets 3 bytes 1200 expires 12m1s }\n"
        "\t}\n"
        "\tset clients4_down {\n"
        "\t\ttype ipv4_addr\n"
        "\t\telements = { 192.168.9.156 counter packets 5 bytes 520 expires 1m }\n"
        "\t}\n"
        "\tchain forward {\n"
        "\t}\n"
        "}\n";
    struct stats_sample s;
    char err[128] = "";

    memset(&s, 0, sizeof(s));
    CHECK(stats_parse_nft_text(text, &s, err, sizeof(err)) == 0);
    CHECK(s.n_device == 2);
    for (size_t i = 0; i < s.n_device; i++) {
        if (strcmp(s.device[i].key, "192.168.9.156") == 0) {
            CHECK(s.device[i].up == 442);
            CHECK(s.device[i].down == 520);
        } else if (strcmp(s.device[i].key, "10.0.0.5") == 0) {
            CHECK(s.device[i].up == 1200);
            CHECK(s.device[i].down == 0);
        } else {
            CHECK(0);
        }
    }
}

static void test_shape(void)
{
    char dir[640];

    venue(dir, sizeof(dir), "shape");
    struct stats_accum a;
    struct stats_sample d;
    struct lg_json *doc;
    char err[160] = "";

    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    d.n_device = 1;
    count(&d.device[0], "10.0.0.5", 1234, 5678);
    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &flushed, err, sizeof(err)) == 0);

    doc = query(dir, STATS_RANGE_WEEK, STATS_BY_DEVICE, 12, k_hour, "eth1,wwan0", NULL, err,
                sizeof(err));
    CHECK(doc != NULL);
    if (doc != NULL) {
        const struct lg_json *series = lg_json_obj_get(doc, "series");
        const struct lg_json *s0 = lg_json_at(series, 0);
        const struct lg_json *up = lg_json_obj_get(s0, "up");
        const struct lg_json *down = lg_json_obj_get(s0, "down");

        CHECK_STR(lg_json_get_str(doc, "schema", ""), "v5.stats.query.v1");
        CHECK_STR(lg_json_get_str(doc, "range", ""), "week");
        CHECK_STR(lg_json_get_str(doc, "by", ""), "device");
        CHECK(lg_json_get_int(doc, "bucket_s", 0) == 3600);
        CHECK(lg_json_get_int(doc, "as_of_ms", 0) == 1700000000123LL);
        CHECK_STR(lg_json_get_str(doc, "from", ""), "2023-11-07T23:00:00Z");
        CHECK_STR(lg_json_get_str(doc, "to", ""), "2023-11-14T22:00:00Z");
        CHECK(lg_json_len(series) == 1);
        CHECK_STR(lg_json_get_str(s0, "id", ""), "10.0.0.5");
        /* No lease for this address: the address is the label, because an
         * unnamed device still carried the bytes. */
        CHECK_STR(lg_json_get_str(s0, "label", ""), "10.0.0.5");
        CHECK(lg_json_len(up) == lg_json_len(lg_json_obj_get(doc, "buckets")));
        CHECK(lg_json_len(down) == lg_json_len(lg_json_obj_get(doc, "buckets")));
        CHECK(lg_json_int(lg_json_at(up, STATS_BUCKETS_WEEK - 1), -1) == 1234);
        CHECK(lg_json_int(lg_json_at(down, STATS_BUCKETS_WEEK - 1), -1) == 5678);
        lg_json_free(doc);
    }

    /* A cap smaller than the answer refuses instead of truncating: half a JSON
     * line is not a smaller answer. */
    {
        struct stats_query q;
        char small[96];
        char reason[160] = "";

        memset(&q, 0, sizeof(q));
        q.stats_dir = dir;
        q.range = STATS_RANGE_WEEK;
        q.by = STATS_BY_DEVICE;
        q.top = 12;
        q.now_hour = k_hour;
        CHECK(stats_query_json(&q, small, sizeof(small), reason, sizeof(reason)) != 0);
        CHECK(reason[0] != '\0');
    }
}

static void test_top_n(void)
{
    char dir[640];

    venue(dir, sizeof(dir), "topn");
    struct stats_accum a;
    struct stats_sample d;
    struct stats_labels labels;
    struct lg_json *doc;
    char lease_text[512];
    char m1[24];
    char m2[24];
    char m3[24];
    char m4[24];
    char err[160] = "";
    unsigned long long expected_other = 0;

    (void)snprintf(lease_text, sizeof(lease_text),
                   "1699990000 %s 10.0.0.1 alpha *\n"
                   "1699990000 %s 10.0.0.2 beta *\n"
                   "1699990000 %s 10.0.0.3 * *\n"
                   "1699990000 %s 10.0.0.4\n", dummy_mac(m1, sizeof(m1), 1),
                   dummy_mac(m2, sizeof(m2), 2), dummy_mac(m3, sizeof(m3), 3),
                   dummy_mac(m4, sizeof(m4), 4));

    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    /* 20 devices, each with a distinct total; the 13th..20th are the
     * remainder. Device i (1-based) gets i bytes up and 0 down. */
    for (size_t i = 1; i <= 20; i++) {
        char key[STATS_KEY_MAX];
        unsigned long long v = 20 - i + 1;

        (void)snprintf(key, sizeof(key), "10.0.0.%zu", i);
        count(&d.device[i - 1], key, v, 0);
    }
    d.n_device = 20;
    /* Two flushes of the same hour: the ranking sums the duplicate rows, it
     * does not take the last one it saw. */
    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &flushed, err, sizeof(err)) == 0);
    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &flushed, err, sizeof(err)) == 0);

    for (size_t i = 13; i <= 20; i++) {
        expected_other += 2 * (20 - i + 1);
    }
    stats_labels_reset(&labels);
    stats_leases_parse(&labels, lease_text, strlen(lease_text));
    doc = query(dir, STATS_RANGE_WEEK, STATS_BY_DEVICE, 12, k_hour, NULL, &labels, err,
                sizeof(err));
    CHECK(doc != NULL);
    if (doc != NULL) {
        const struct lg_json *series = lg_json_obj_get(doc, "series");
        const struct lg_json *last = lg_json_at(series, 12);
        const struct lg_json *up = lg_json_obj_get(last, "up");
        unsigned long long other = 0;

        CHECK(lg_json_len(series) == 13); /* 12 + "other" */
        CHECK_STR(lg_json_get_str(lg_json_at(series, 0), "id", ""), "10.0.0.1");
        CHECK_STR(lg_json_get_str(lg_json_at(series, 0), "label", ""), "alpha");
        CHECK_STR(lg_json_get_str(last, "id", ""), "other");
        CHECK_STR(lg_json_get_str(last, "label", ""), "other");
        for (size_t i = 0; i < lg_json_len(up); i++) {
            other += (unsigned long long)lg_json_int(lg_json_at(up, i), 0);
        }
        CHECK(other == expected_other);
        CHECK(strstr(lg_json_get_str(doc, "note", ""), "top 12") != NULL);
        CHECK(strstr(lg_json_get_str(doc, "note", ""), "other") != NULL);
        lg_json_free(doc);
    }

    /* All 20 fit under a 24 cap: no "other" series, and no note about one. */
    doc = query(dir, STATS_RANGE_WEEK, STATS_BY_DEVICE, 24, k_hour, NULL, &labels, err,
                sizeof(err));
    CHECK(doc != NULL);
    if (doc != NULL) {
        CHECK(lg_json_len(lg_json_obj_get(doc, "series")) == 20);
        CHECK(lg_json_get_str(doc, "note", NULL) == NULL);
        lg_json_free(doc);
    }
}

static void test_order_and_labels(void)
{
    char dir[640];

    venue(dir, sizeof(dir), "order");
    struct stats_accum a;
    struct stats_sample d;
    struct stats_labels labels;
    struct lg_json *doc;
    char lease_text[512];
    char m1[24];
    char m2[24];
    char m3[24];
    char err[160] = "";

    (void)snprintf(lease_text, sizeof(lease_text),
                   "1 %s 10.0.0.1 phone *\n"
                   "1 %s 10.0.0.2 * *\n"
                   "1 %s 10.0.0.3\n", dummy_mac(m1, sizeof(m1), 11),
                   dummy_mac(m2, sizeof(m2), 12), dummy_mac(m3, sizeof(m3), 13));
    stats_labels_reset(&labels);
    stats_leases_parse(&labels, lease_text, strlen(lease_text));
    /* Two rows: the third line is not a lease (it has no hostname field at
     * all), and a row that cannot carry a name cannot change the answer. */
    CHECK(labels.n_leases == 2);
    CHECK_STR(stats_label(&labels, "10.0.0.1"), "phone");
    /* "*" is dnsmasq's "no name": the address is the label. */
    CHECK_STR(stats_label(&labels, "10.0.0.2"), "10.0.0.2");
    CHECK_STR(stats_label(&labels, "10.0.0.3"), "10.0.0.3");
    CHECK_STR(stats_label(&labels, "10.0.0.99"), "10.0.0.99");
    stats_labels_reset(&labels);
    CHECK(labels.n_leases == 0);

    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    count(&d.egress[0], "wwan0", 10, 1);
    count(&d.egress[1], "eth1", 20, 2);
    count(&d.egress[2], "ap0", 5, 3);
    count(&d.egress[3], "eth0", 7, 4);
    d.n_egress = 4;
    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &flushed, err, sizeof(err)) == 0);

    /* The configured order first, then anything else alphabetically: a page
     * whose rows move when an interface appears is a page nobody can compare
     * against yesterday's. */
    doc = query(dir, STATS_RANGE_WEEK, STATS_BY_EGRESS, 0, k_hour, "eth1,wwan0", NULL, err,
                sizeof(err));
    CHECK(doc != NULL);
    if (doc != NULL) {
        const struct lg_json *series = lg_json_obj_get(doc, "series");

        CHECK(lg_json_len(series) == 4);
        CHECK_STR(lg_json_get_str(lg_json_at(series, 0), "id", ""), "eth1");
        CHECK_STR(lg_json_get_str(lg_json_at(series, 1), "id", ""), "wwan0");
        CHECK_STR(lg_json_get_str(lg_json_at(series, 2), "id", ""), "ap0");
        CHECK_STR(lg_json_get_str(lg_json_at(series, 3), "id", ""), "eth0");
        lg_json_free(doc);
    }
}

/* The cap the contract fixes (262144) against the shape a page asks for: a
 * month, 12 devices plus "other", every value ten digits (one nonzero hour in
 * this fixture - all 720 hours nonzero at ten digits computes to about 206 KiB,
 * still inside the cap). If this were refused, a month view would be an ERR on
 * a box that is merely busy. */
/* A multicast group is not a client. The ruleset stopped counting them on
 * 2026-11-22; a store row recorded before that must not keep 224.0.0.251 on the
 * page for a month, and its bytes must not reach the totals either. */
static void test_multicast(void)
{
    char dir[640];
    struct stats_accum a;
    struct stats_sample d;
    struct lg_json *doc;
    char err[160] = "";

    venue(dir, sizeof(dir), "multicast");
    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    count(&d.device[0], "10.0.0.1", 100, 200);
    count(&d.device[1], "224.0.0.251", 0, 900);
    count(&d.device[2], "239.255.255.250", 0, 700);
    count(&d.device[3], "255.255.255.255", 0, 50);
    count(&d.device[4], "10.0.0.2", 10, 0);
    d.n_device = 5;
    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &flushed, err, sizeof(err)) == 0);

    doc = query(dir, STATS_RANGE_WEEK, STATS_BY_DEVICE, 12, k_hour, NULL, NULL, err,
                sizeof(err));
    CHECK(doc != NULL);
    if (doc != NULL) {
        const struct lg_json *series = lg_json_obj_get(doc, "series");
        const struct lg_json *totals = lg_json_obj_get(doc, "totals");

        CHECK(lg_json_len(series) == 2);
        CHECK_STR(lg_json_get_str(lg_json_at(series, 0), "id", ""), "10.0.0.1");
        CHECK_STR(lg_json_get_str(lg_json_at(series, 1), "id", ""), "10.0.0.2");
        CHECK(lg_json_int(lg_json_obj_get(totals, "down"), -1) == 200);
        CHECK(lg_json_int(lg_json_obj_get(totals, "up"), -1) == 110);
        lg_json_free(doc);
    }
}

/* The chain: three files, one device. A static dhcp-host names a device by
 * hardware address, and the neighbour table is the only thing that ties that
 * to the address the counters keyed - so neither file names the device alone,
 * and a box whose clients all hold static addresses has no lease at all. */
static void test_hosts_and_arp(void)
{
    struct stats_labels labels;
    char conf[1024];
    char arp[512];
    char lease[256];
    char m1[24];
    char m2[24];
    char m3[24];
    char m4[24];
    char m5[24];

    dummy_mac(m1, sizeof(m1), 21);
    dummy_mac(m2, sizeof(m2), 22);
    dummy_mac(m3, sizeof(m3), 23);
    dummy_mac(m4, sizeof(m4), 24);
    dummy_mac(m5, sizeof(m5), 25);

    stats_labels_reset(&labels);
    (void)snprintf(conf, sizeof(conf),
                   "# a comment is not a host\n"
                   "dhcp-host=%s,set:lan,10.0.0.10,pc-lab\n"
                   "dhcp-host=%s,10.0.0.11,nas.lan\n"
                   "dhcp-host=%s,ignore\n"
                   "dhcp-host=%s,set:guest,10.0.0.12,12h\n"
                   "dhcp-host=%s,tablet\n"
                   "dhcp-range=set:lan,10.0.0.100,10.0.0.200,255.255.255.0,12h\n",
                   m1, m2, m3, m4, m5);
    stats_hosts_parse(&labels, conf, strlen(conf));

    /* Four rows carry a name: the third is "ignore" (no name), the fourth's
     * only candidate is a lease time, and the fifth is a device the config
     * named without giving it an address. */
    CHECK(labels.n_hosts == 3);
    CHECK_STR(stats_label(&labels, "10.0.0.10"), "pc-lab");
    CHECK_STR(stats_label(&labels, "10.0.0.11"), "nas.lan");
    /* A lease time is not a name: the address is the label. */
    CHECK_STR(stats_label(&labels, "10.0.0.12"), "10.0.0.12");
    /* A static name keyed by MAC only is not reachable until the neighbour
     * table says which address that MAC holds. */
    CHECK_STR(stats_label(&labels, "10.0.0.30"), "10.0.0.30");

    (void)snprintf(arp, sizeof(arp),
                   "IP address       HW type     Flags       HW address            Mask     "
                   "Device\n"
                   "10.0.0.30        0x1         0x2         %s     *        br-lan\n"
                   "10.0.0.31        0x1         0x0         %s     *        br-lan\n"
                   "fd00:9::5        0x1         0x2         %s     *        br-lan\n",
                   m5, m1, m2);
    stats_arp_parse(&labels, arp, strlen(arp));

    /* Two rows: the unresolved one (flags 0x0) holds no MAC, and the v6 line
     * is not an address this plane can key. */
    CHECK(labels.n_arps == 1);
    CHECK_STR(stats_label(&labels, "10.0.0.30"), "tablet");
    CHECK_STR(stats_label(&labels, "10.0.0.31"), "10.0.0.31");

    /* A client that named itself outranks the config: its name is newer than
     * the reservation it holds. */
    (void)snprintf(lease, sizeof(lease), "1795320000 %s 10.0.0.10 laptop *\n", m1);
    stats_leases_parse(&labels, lease, strlen(lease));
    CHECK_STR(stats_label(&labels, "10.0.0.10"), "laptop");

    /* Reset is the reader's, once, before all three: a parser that cleared
     * would drop the halves the other two files contributed. */
    stats_labels_reset(&labels);
    CHECK(labels.n_leases == 0 && labels.n_hosts == 0 && labels.n_arps == 0);
    CHECK_STR(stats_label(&labels, "10.0.0.10"), "10.0.0.10");
}

static void test_answer_size(void)
{
    char dir[640];
    struct stats_accum a;
    struct stats_sample d;
    struct lg_json *doc;
    char err[160] = "";
    size_t len;

    venue(dir, sizeof(dir), "size");
    memset(&a, 0, sizeof(a));
    a.hour = k_hour;
    memset(&d, 0, sizeof(d));
    for (size_t i = 0; i < 13; i++) {
        char key[STATS_KEY_MAX];

        (void)snprintf(key, sizeof(key), "10.0.1.%zu", i + 1);
        count(&d.device[i], key, 9999999999ULL, 9999999999ULL);
    }
    d.n_device = 13;
    stats_accum_add(&a, &d);
    CHECK(stats_tsv_flush(dir, &a, &flushed, err, sizeof(err)) == 0);
    doc = query(dir, STATS_RANGE_MONTH, STATS_BY_DEVICE, 12, k_hour, NULL, NULL, err,
                sizeof(err));
    CHECK(doc != NULL);
    len = strlen(answer);
    printf("note: month answer, 12 devices + other, 10-digit values = %zu bytes "
           "(cap %d)\n", len, STATS_ANSWER_MAX);
    CHECK(len < STATS_ANSWER_MAX);
    if (doc != NULL) {
        CHECK(lg_json_len(lg_json_obj_get(doc, "series")) == 13);
        lg_json_free(doc);
    }
}

static void test_nft(void)
{
    struct stats_sample s;
    char err[160] = "";
    /* nft -j list table inet v5, the shape the box prints. */
    static const char *doc_a =
        "{\"nftables\":[{\"metainfo\":{}},"
        "{\"set\":{\"family\":\"inet\",\"name\":\"clients4_up\",\"table\":\"v5\","
        "\"handle\":2,\"elem\":[{\"elem\":{\"val\":\"10.0.0.5\","
        "\"counter\":{\"packets\":3,\"bytes\":1234}}}]}},"
        "{\"set\":{\"family\":\"inet\",\"name\":\"clients4_down\",\"table\":\"v5\","
        "\"elem\":[{\"elem\":{\"val\":\"10.0.0.5\",\"counter\":{\"bytes\":7777}}}]}}]}";
    /* The direct element form, and a set named in "table" rather than "name". */
    static const char *doc_b =
        "{\"nftables\":[{\"set\":{\"name\":\"v5\",\"table\":\"clients4_up\","
        "\"elem\":[{\"val\":\"10.0.0.9\",\"counter\":{\"bytes\":42}}]}}]}";
    static const char *doc_c =
        "{\"nftables\":[{\"set\":{\"name\":\"clients6_up\","
        "\"elem\":[{\"elem\":{\"val\":\"fe80::1\",\"counter\":{\"bytes\":9}}}]}},"
        "{\"set\":{\"name\":\"clients4_up\",\"elem\":[{\"elem\":{\"val\":\"10.0.0.7\","
        "\"counter\":{\"bytes\":5}}},{\"elem\":{\"val\":\"10.0.0.8\"}}]}}]}";

    /* The parser owns the device dimension only; a sample handed to it may
     * already carry egress keys, and clearing them would lose a reading. */
    memset(&s, 0, sizeof(s));
    count(&s.egress[0], "eth1", 1, 2);
    s.n_egress = 1;
    CHECK(stats_parse_nft_counters(doc_a, &s, err, sizeof(err)) == 0);
    CHECK(s.n_egress == 1);
    CHECK_STR(s.egress[0].key, "eth1");
    CHECK(s.n_device == 1);
    CHECK_STR(s.device[0].key, "10.0.0.5");
    CHECK(s.device[0].up == 1234);
    CHECK(s.device[0].down == 7777);

    CHECK(stats_parse_nft_counters(doc_b, &s, err, sizeof(err)) == 0);
    CHECK(s.n_device == 1);
    CHECK_STR(s.device[0].key, "10.0.0.9");
    CHECK(s.device[0].up == 42);
    CHECK(s.device[0].down == 0);

    /* An IPv6 set is not this plane's counter, and an element without a
     * counter is a set member that never matched: it contributes nothing
     * rather than a zero row that would look like traffic. */
    CHECK(stats_parse_nft_counters(doc_c, &s, err, sizeof(err)) == 0);
    CHECK(s.n_device == 1);
    CHECK_STR(s.device[0].key, "10.0.0.7");
    CHECK(s.device[0].up == 5);

    /* Zero sets is a successful read of a box whose ruleset has not landed. */
    CHECK(stats_parse_nft_counters("{\"nftables\":[{\"metainfo\":{}}]}", &s, err,
                                   sizeof(err)) == 0);
    CHECK(s.n_device == 0);

    /* A document that is not JSON is refused, never read as zero. */
    err[0] = '\0';
    CHECK(stats_parse_nft_counters("not json", &s, err, sizeof(err)) != 0);
    CHECK(err[0] != '\0');
}

static void test_query_large_mixed(void)
{
    char dir[600];
    char file[768];
    char *out = malloc(STATS_ANSWER_MAX);
    char err[128];
    FILE *f;
    struct stats_query q;
    long long h0 = 1796558400LL; /* 2026-12-06T12:00:00Z approx UTC hour */
    int rc;

    CHECK(out != NULL);
    snprintf(dir, sizeof(dir), "%.500s/large", root);
    mkdir(dir, 0755);
    {
        time_t t = (time_t)h0;
        struct tm tm;
        gmtime_r(&t, &tm);
        snprintf(file, sizeof(file), "%.600s/%04u-%02u.tsv", dir,
                 (unsigned)(tm.tm_year + 1900) % 10000u, (unsigned)(tm.tm_mon + 1) % 100u);
    }
    f = fopen(file, "w");
    CHECK(f != NULL);
    fprintf(f, "# %s hour_epoch\tdim\tkey\tup\tdown\n", STATS_TSV_VERSION);
    for (int i = 0; i < 200; i++) {
        fprintf(f, "%lld\tegress\teth1\t100\t200\n", h0 - 3600);
        fprintf(f, "%lld\tegress\twwan0\t10\t20\n", h0);
        for (int k = 1; k <= 10; k++) {
            fprintf(f, "%lld\tdevice\t192.168.9.%d\t%d\t%d\n", h0, 100 + k, k * 10, k * 20);
        }
        /* out-of-window row */
        fprintf(f, "%lld\tdevice\t192.168.9.250\t9999\t9999\n", h0 - 900LL * 3600);
    }
    fprintf(f, "corrupt_line_no_tabs\n");
    fclose(f);

    memset(&q, 0, sizeof(q));
    q.stats_dir = dir;
    q.range = STATS_RANGE_WEEK;
    q.by = STATS_BY_EGRESS;
    q.now_hour = h0;
    q.egress_order = "eth1,wwan0";
    q.top = 12;
    rc = stats_query_json(&q, out, STATS_ANSWER_MAX, err, sizeof(err));
    CHECK(rc == 0);
    CHECK(strstr(out, "\"totals\":{\"up\":22000,\"down\":44000}") != NULL);
    CHECK(strstr(out, "1 rows skipped") != NULL);
    CHECK(strstr(out, "192.168.9.250") == NULL);

    q.by = STATS_BY_DEVICE;
    q.top = 4;
    rc = stats_query_json(&q, out, STATS_ANSWER_MAX, err, sizeof(err));
    CHECK(rc == 0);
    /* 10 devices * 200 iterations: sum(1..10)=55, up=55*10*200=110000, down=220000 */
    CHECK(strstr(out, "\"totals\":{\"up\":110000,\"down\":220000}") != NULL);
    CHECK(strstr(out, "\"id\":\"other\"") != NULL);
    CHECK(strstr(out, "1 rows skipped") != NULL);
    free(out);
}

static uint32_t ip4(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | (uint32_t)d;
}

static size_t put_nlattr(uint8_t *buf, size_t off, uint16_t type, const void *data, size_t len)
{
    struct nlattr na;

    memset(&na, 0, sizeof(na));
    na.nla_len = (uint16_t)(NLA_HDRLEN + len);
    na.nla_type = type;
    memcpy(buf + off, &na, sizeof(na));
    if (len > 0 && data != NULL) {
        memcpy(buf + off + NLA_HDRLEN, data, len);
    }
    return off + (size_t)NLA_ALIGN(na.nla_len);
}

static size_t put_be32(uint8_t *buf, size_t off, uint16_t type, uint32_t v)
{
    uint8_t b[4];

    b[0] = (uint8_t)(v >> 24);
    b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);
    b[3] = (uint8_t)v;
    return put_nlattr(buf, off, type, b, 4);
}

static size_t put_be64(uint8_t *buf, size_t off, uint16_t type, uint64_t v)
{
    uint8_t b[8];

    b[0] = (uint8_t)(v >> 56);
    b[1] = (uint8_t)(v >> 48);
    b[2] = (uint8_t)(v >> 40);
    b[3] = (uint8_t)(v >> 32);
    b[4] = (uint8_t)(v >> 24);
    b[5] = (uint8_t)(v >> 16);
    b[6] = (uint8_t)(v >> 8);
    b[7] = (uint8_t)v;
    return put_nlattr(buf, off, type, b, 8);
}

static size_t build_ct_tuple(uint8_t *buf, uint32_t src, uint32_t dst)
{
    uint8_t inner[64];
    size_t ioff = 0;

    memset(inner, 0, sizeof(inner));
    ioff = put_be32(inner, ioff, CTA_IP_V4_SRC, src);
    ioff = put_be32(inner, ioff, CTA_IP_V4_DST, dst);
    return put_nlattr(buf, 0, (uint16_t)(CTA_TUPLE_IP | NLA_F_NESTED), inner, ioff);
}

static size_t build_ct_msg(uint8_t *buf, uint8_t family, uint8_t msg_type,
                           uint32_t id, uint32_t os, uint32_t od,
                           uint32_t rs, uint32_t rd, uint64_t ob, uint64_t rb)
{
    struct nlmsghdr nlh;
    struct nfgenmsg nfg;
    uint8_t tbuf[96];
    uint8_t cbuf[64];
    size_t off = NLMSG_HDRLEN;
    size_t len;

    memset(buf, 0, 512);
    memset(&nfg, 0, sizeof(nfg));
    nfg.nfgen_family = family;
    nfg.version = NFNETLINK_V0;
    memcpy(buf + off, &nfg, sizeof(nfg));
    off += NLMSG_ALIGN(sizeof(nfg));

    len = build_ct_tuple(tbuf, os, od);
    off = put_nlattr(buf, off, (uint16_t)(CTA_TUPLE_ORIG | NLA_F_NESTED), tbuf, len);
    len = build_ct_tuple(tbuf, rs, rd);
    off = put_nlattr(buf, off, (uint16_t)(CTA_TUPLE_REPLY | NLA_F_NESTED), tbuf, len);

    len = put_be64(cbuf, 0, CTA_COUNTERS_BYTES, ob);
    off = put_nlattr(buf, off, (uint16_t)(CTA_COUNTERS_ORIG | NLA_F_NESTED), cbuf, len);
    len = put_be64(cbuf, 0, CTA_COUNTERS_BYTES, rb);
    off = put_nlattr(buf, off, (uint16_t)(CTA_COUNTERS_REPLY | NLA_F_NESTED), cbuf, len);

    off = put_be32(buf, off, CTA_ID, id);

    memset(&nlh, 0, sizeof(nlh));
    nlh.nlmsg_len = (uint32_t)off;
    nlh.nlmsg_type = (uint16_t)((NFNL_SUBSYS_CTNETLINK << 8) | msg_type);
    memcpy(buf, &nlh, sizeof(nlh));
    return off;
}

static void test_conntrack(void)
{
    struct stats_ct_subnet subs[STATS_CT_MAX_SUBNETS];
    struct stats_ct_tracker *t;
    struct stats_sample s;
    struct stats_sample delta;
    size_t nsubs = 0;
    uint32_t client = 0;
    uint64_t up = 0, down = 0;
    uint32_t c1 = ip4(192, 168, 9, 120);
    uint32_t c2 = ip4(192, 168, 9, 150);
    uint32_t g1 = ip4(192, 168, 10, 42);
    uint32_t rtr_lan = ip4(192, 168, 9, 1);
    uint32_t rtr_wan = ip4(110, 65, 40, 28);
    uint32_t wan = ip4(202, 38, 95, 110);

    CHECK(stats_ct_parse_subnets("192.168.9.0/24@192.168.9.1,192.168.10.0/24@192.168.10.1",
                                 subs, STATS_CT_MAX_SUBNETS, &nsubs) == 0);
    CHECK(nsubs == 2);
    CHECK(subs[0].net == ip4(192, 168, 9, 0) && subs[0].router == rtr_lan);
    CHECK(subs[1].net == ip4(192, 168, 10, 0) && subs[1].router == ip4(192, 168, 10, 1));
    CHECK(stats_ct_parse_subnets("not-a-cidr", subs, STATS_CT_MAX_SUBNETS, &nsubs) != 0);
    CHECK(stats_ct_parse_subnets("", subs, STATS_CT_MAX_SUBNETS, &nsubs) != 0);

    /* LAN -> WAN outbound flow */
    CHECK(stats_ct_classify(subs, 2, c1, wan, wan, rtr_wan, 1234, 56789,
                            &client, &up, &down) == 1);
    CHECK(client == c1 && up == 1234 && down == 56789);

    /* DNAT WAN -> LAN inbound flow */
    CHECK(stats_ct_classify(subs, 2, wan, rtr_wan, c1, wan, 8888, 999,
                            &client, &up, &down) == 1);
    CHECK(client == c1 && down == 8888 && up == 999);

    /* Guest -> WAN */
    CHECK(stats_ct_classify(subs, 2, g1, wan, wan, rtr_wan, 500, 1500,
                            &client, &up, &down) == 1);
    CHECK(client == g1 && up == 500 && down == 1500);

    /* LAN -> router SSH / GUI, LAN -> LAN, LAN -> Guest, multicast ignored */
    CHECK(stats_ct_classify(subs, 2, c1, rtr_lan, rtr_lan, c1, 100, 200,
                            &client, &up, &down) == 0);
    CHECK(stats_ct_classify(subs, 2, c1, c2, c2, c1, 100, 200,
                            &client, &up, &down) == 0);
    CHECK(stats_ct_classify(subs, 2, c1, g1, g1, c1, 100, 200,
                            &client, &up, &down) == 0);
    CHECK(stats_ct_classify(subs, 2, c1, ip4(224, 0, 0, 251), ip4(224, 0, 0, 251), c1, 100, 0,
                            &client, &up, &down) == 0);
    CHECK(stats_ct_classify(subs, 2, ip4(127, 0, 0, 1), wan, wan, ip4(127, 0, 0, 1), 100, 200,
                            &client, &up, &down) == 0);

    t = calloc(1, sizeof(*t));
    CHECK(t != NULL);
    stats_ct_tracker_init(t, subs, 2);

    /* First dump primes active flows with 0 traffic credited. */
    stats_ct_begin_dump(t);
    stats_ct_on_dump(t, 101, c1, 10000, 20000);
    stats_ct_end_dump(t);
    memset(&s, 0, sizeof(s));
    count(&s.egress[0], "eth1", 111, 222);
    s.n_egress = 1;
    stats_ct_export(t, &s);
    CHECK(s.n_egress == 1 && s.n_device == 0);
    memset(&delta, 0, sizeof(delta));
    stats_ct_consume_delta(t, &delta);
    CHECK(delta.n_device == 0);

    /* Next tick: flow 101 grows, short flow 102 dies between ticks, new client c2
     * arrives on flow 103 (must keep full first-sample bytes!). */
    stats_ct_on_destroy(t, 102, c1, 300, 700);
    stats_ct_begin_dump(t);
    stats_ct_on_dump(t, 101, c1, 15000, 35000);
    stats_ct_on_dump(t, 103, c2, 4000, 80000);
    stats_ct_end_dump(t);

    stats_ct_export(t, &s);
    CHECK(s.n_egress == 1 && s.n_device == 2);
    stats_ct_consume_delta(t, &delta);
    CHECK(delta.n_device == 2);
    CHECK_STR(delta.device[0].key, "192.168.9.120");
    CHECK(delta.device[0].up == 5300 && delta.device[0].down == 15700);
    CHECK_STR(delta.device[1].key, "192.168.9.150");
    CHECK(delta.device[1].up == 4000 && delta.device[1].down == 80000);

    /* Flow 101 closes cleanly: only the remaining delta after last dump is added. */
    stats_ct_on_destroy(t, 101, c1, 15500, 36000);
    /* Flow 103 ID reused after missed destroy (smaller counters -> treated as new flow). */
    stats_ct_begin_dump(t);
    stats_ct_on_dump(t, 103, c2, 1000, 2000);
    stats_ct_end_dump(t);
    stats_ct_consume_delta(t, &delta);
    CHECK(delta.n_device == 2);
    CHECK(delta.device[0].up == 500 && delta.device[0].down == 1000);
    CHECK(delta.device[1].up == 1000 && delta.device[1].down == 2000);

    /* Netlink parser tests. */
    {
        uint8_t msg[512];
        size_t mlen;
        struct stats_ct_event ev;
        struct nlmsghdr nlh;
        struct {
            struct nlmsghdr h;
            struct nlmsgerr e;
        } err_msg;

        mlen = build_ct_msg(msg, AF_INET, IPCTNL_MSG_CT_NEW, 0x12345678u,
                            c1, wan, wan, rtr_wan, 11111ULL, 222222ULL);
        CHECK(stats_ct_parse_nlmsg(msg, mlen, &ev) == 1);
        CHECK(ev.id == 0x12345678u && ev.is_delete == 0);
        CHECK(ev.orig_src == c1 && ev.orig_dst == wan);
        CHECK(ev.reply_src == wan && ev.reply_dst == rtr_wan);
        CHECK(ev.orig_bytes == 11111ULL && ev.reply_bytes == 222222ULL);

        mlen = build_ct_msg(msg, AF_INET, IPCTNL_MSG_CT_DELETE, 0xabcdef01u,
                            c1, wan, wan, rtr_wan, 50ULL, 60ULL);
        CHECK(stats_ct_parse_nlmsg(msg, mlen, &ev) == 1);
        CHECK(ev.id == 0xabcdef01u && ev.is_delete == 1);

        mlen = build_ct_msg(msg, AF_INET6, IPCTNL_MSG_CT_NEW, 1u,
                            c1, wan, wan, rtr_wan, 1ULL, 2ULL);
        CHECK(stats_ct_parse_nlmsg(msg, mlen, &ev) == 0);

        memset(&nlh, 0, sizeof(nlh));
        nlh.nlmsg_len = NLMSG_HDRLEN;
        nlh.nlmsg_type = NLMSG_DONE;
        CHECK(stats_ct_parse_nlmsg(&nlh, sizeof(nlh), &ev) == 0);

        memset(&err_msg, 0, sizeof(err_msg));
        err_msg.h.nlmsg_len = sizeof(err_msg);
        err_msg.h.nlmsg_type = NLMSG_ERROR;
        err_msg.e.error = -12;
        CHECK(stats_ct_parse_nlmsg(&err_msg, sizeof(err_msg), &ev) == -1);
    }

    free(t);
}

int main(void)
{
    char tmpl[] = "/tmp/v5stats-test-XXXXXX";
    char *made;

    made = mkdtemp(tmpl);
    if (made == NULL) {
        printf("FAIL: mkdtemp\n");
        return 1;
    }
    (void)snprintf(root, sizeof(root), "%s", made);

    test_delta();
    test_hours();
    test_store();
    test_rollover();
    test_window();
    test_shape();
    test_nft_text();
    test_top_n();
    test_order_and_labels();
    test_hosts_and_arp();
    test_multicast();
    test_answer_size();
    test_nft();
    test_query_large_mixed();
    test_conntrack();

    {
        char cmd[600];

        (void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
        /* A venue under /tmp that would not go is not a verdict about the
         * code under test; it is said, not failed. */
        if (system(cmd) != 0) {
            printf("note: could not remove %s\n", root);
        }
    }
    if (failures != 0) {
        printf("test_stats_core: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("test_stats_core: %d checks, 0 failures\n", checks);
    return 0;
}
