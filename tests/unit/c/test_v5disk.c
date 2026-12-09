/* Host test for storage_core: the budget policy, with no filesystem. */
#include "storage_core.h"

#include <stdio.h>
#include <string.h>

static int checks, failures;

#define CHECK(cond, ...) do {                       \
        checks++;                                   \
        if (!(cond)) {                              \
            failures++;                             \
            printf("FAIL line %d: ", __LINE__);     \
            printf(__VA_ARGS__);                    \
            printf("\n");                           \
        }                                           \
    } while (0)

static void add_class(struct v5_store_class *c, const char *name, const char *path,
                      const char *glob, unsigned long long cap, unsigned keep,
                      unsigned order)
{
    memset(c, 0, sizeof(*c));
    snprintf(c->name, sizeof(c->name), "%s", name);
    snprintf(c->path, sizeof(c->path), "%s", path);
    snprintf(c->glob, sizeof(c->glob), "%s", glob);
    c->cap_bytes = cap;
    c->keep_newest = keep;
    c->evict_order = order;
    snprintf(c->owner, sizeof(c->owner), "test");
}

static void add_entry(struct v5_store_entry *e, const char *path, unsigned long long bytes,
                      long mtime, int cls, int pinned)
{
    memset(e, 0, sizeof(*e));
    snprintf(e->path, sizeof(e->path), "%s", path);
    e->bytes = bytes;
    e->mtime = mtime;
    e->cls = cls;
    e->pinned = pinned;
}

static int plan_contains(const struct v5_store_plan *p, const char *path)
{
    unsigned i;

    for (i = 0; i < p->n; i++) {
        (void)path;
    }
    return 0;
}

static void test_parse(void)
{
    struct v5_store_class c;
    char err[256] = "";

    CHECK(v5_store_parse_class(
              "rollback\t/data/v5/rollback\t*\t268435456\t2\t1\tflash tools", &c, err,
              sizeof(err)) == 0, "a valid row parses: %s", err);
    CHECK(strcmp(c.name, "rollback") == 0, "name %s", c.name);
    CHECK(c.cap_bytes == 268435456ULL, "cap %llu", c.cap_bytes);
    CHECK(c.keep_newest == 2 && c.evict_order == 1, "keep/order %u/%u", c.keep_newest,
          c.evict_order);

    CHECK(v5_store_parse_class("class\tpath\tglob\tcap\tkeep\torder\towner", &c, err,
                               sizeof(err)) == 1, "the header row is recognised");
    CHECK(v5_store_parse_class("too\tfew", &c, err, sizeof(err)) == -1,
          "a short row is refused");
    CHECK(v5_store_parse_class("x\trelative/path\t*\t1\t0\t1\tme", &c, err,
                               sizeof(err)) == -1, "a relative path is refused");
    CHECK(v5_store_parse_class("x\t/data/x\t*\t0\t0\t1\tme", &c, err, sizeof(err)) == -1,
          "a zero cap is refused");
}

static void test_parse_pin(void)
{
    char out[V5_STORE_PIN_PATH];
    char exact[15];

    snprintf(out, sizeof(out), "sentinel");
    CHECK(v5_store_parse_pin("/data/v5/a.img\n", out, sizeof(out)) == 1, "a pin parses");
    CHECK(strcmp(out, "/data/v5/a.img") == 0, "the newline is trimmed: '%s'", out);
    CHECK(v5_store_parse_pin("/data/v5/a.img\r\n", out, sizeof(out)) == 1, "CRLF parses");
    CHECK(strcmp(out, "/data/v5/a.img") == 0, "the CR is trimmed too: '%s'", out);

    snprintf(out, sizeof(out), "sentinel");
    CHECK(v5_store_parse_pin("\n", out, sizeof(out)) == 0, "a blank line is not a pin");
    CHECK(v5_store_parse_pin("# a comment\n", out, sizeof(out)) == 0,
          "a comment is not a pin");
    CHECK(v5_store_parse_pin("relative/path\n", out, sizeof(out)) == 0,
          "a relative path is not a pin");
    CHECK(strcmp(out, "sentinel") == 0, "and a rejected line leaves the output alone: '%s'",
          out);

    CHECK(v5_store_parse_pin("/data/v5/a.img", exact, sizeof(exact)) == 1,
          "a path that fits exactly is accepted");
    CHECK(strcmp(exact, "/data/v5/a.img") == 0, "exact: '%s'", exact);
    CHECK(v5_store_parse_pin("/data/v5/a.img", exact, sizeof(exact) - 1) == -1,
          "one byte short is refused, not truncated");
    CHECK(v5_store_parse_pin(NULL, out, sizeof(out)) == -1, "no line is an error");
}

static void test_header(void)
{
    unsigned long long reserve = 0, total = 0;

    CHECK(v5_store_parse_header("#reserve_bytes\t83886080\n", &reserve, &total) == 1,
          "reserve line parsed");
    CHECK(reserve == 83886080ULL, "reserve %llu", reserve);
    CHECK(v5_store_parse_header("#total_cap_bytes\t1610612736\n", &reserve, &total) == 1,
          "total line parsed");
    CHECK(total == 1610612736ULL, "total %llu", total);
    CHECK(v5_store_parse_header("# just a comment\n", &reserve, &total) == 0,
          "an ordinary comment is not a header");
    CHECK(v5_store_parse_header("class\tpath\n", &reserve, &total) == 0,
          "a data row is not a header");
}

static void test_config_ok(void)
{
    struct v5_store_class c[3];
    char err[256] = "";

    add_class(&c[0], "a", "/data/a", "*", 100, 1, 1);
    add_class(&c[1], "b", "/data/b", "*", 100, 1, 2);
    CHECK(v5_store_config_ok(c, 2, 200, err, sizeof(err)) == 0, "sum equals the total: %s", err);
    CHECK(v5_store_config_ok(c, 2, 199, err, sizeof(err)) == -1, "sum past the total is refused");
    add_class(&c[1], "a", "/data/b", "*", 100, 1, 2);
    CHECK(v5_store_config_ok(c, 2, 400, err, sizeof(err)) == -1, "duplicate names are refused");
}

static void test_cap_eviction(void)
{
    struct v5_store_class c[1];
    struct v5_store_entry e[4];
    struct v5_store_plan p;

    add_class(&c[0], "rollback", "/data/v5/rollback", "*", 100, 0, 1);
    add_entry(&e[0], "/data/v5/rollback/old", 60, 100, 0, 0);
    add_entry(&e[1], "/data/v5/rollback/new", 60, 200, 0, 0);
    add_entry(&e[2], "/data/v5/rollback/newer", 40, 300, 0, 0);
    CHECK(v5_store_plan(c, 1, e, 3, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 1, "one deletion, got %u", p.n);
    CHECK(p.del[0] == 0, "the oldest entry goes first, got index %d", p.del[0]);
    CHECK(p.freed == 60, "freed %llu", p.freed);
    CHECK(p.admit == 1, "no request means admit");
}

static void test_keep_newest(void)
{
    struct v5_store_class c[1];
    struct v5_store_entry e[3];
    struct v5_store_plan p;

    add_class(&c[0], "bootimg", "/data/v5", "boot-*.img", 1000, 2, 1);
    add_entry(&e[0], "/data/v5/boot-1.img", 10, 100, 0, 0);
    add_entry(&e[1], "/data/v5/boot-2.img", 10, 200, 0, 0);
    add_entry(&e[2], "/data/v5/boot-3.img", 10, 300, 0, 0);
    CHECK(v5_store_plan(c, 1, e, 3, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 1 && p.del[0] == 0, "keep_newest 2 drops the oldest, n=%u", p.n);
}

/* The measured defect of 2026-11-16: two pinned rootfs images filled a
 * keep_newest 2, so the boot pass deleted the freshly staged image it had never
 * seen - the class held 27 MB of its 256 MiB cap at the time. A retained entry
 * is retained by someone else's decision, so it must not spend the count that
 * protects a new arrival. */
static void test_keep_newest_ignores_retained(void)
{
    struct v5_store_class c[1];
    struct v5_store_entry e[4];
    struct v5_store_plan p;

    add_class(&c[0], "rootfsimg", "/data/v5", "rootfs-*", 1000, 2, 1);

    /* two pinned + one new: nothing may be deleted */
    add_entry(&e[0], "/data/v5/rootfs-alpha.22.sq", 10, 100, 0, 1);
    add_entry(&e[1], "/data/v5/rootfs-alpha.23.sq", 10, 200, 0, 1);
    add_entry(&e[2], "/data/v5/rootfs-alpha.24.dev.1.sq", 10, 300, 0, 0);
    CHECK(v5_store_plan(c, 1, e, 3, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 0, "two pinned entries do not fill a keep_newest 2, n=%u", p.n);
    CHECK(p.reason[0] == '\0', "and nothing is reported as over budget: %s", p.reason);

    /* one pinned + three droppable: the count applies to the droppable ones */
    add_entry(&e[0], "/data/v5/rootfs-pinned.sq", 10, 100, 0, 1);
    add_entry(&e[1], "/data/v5/rootfs-a.sq", 10, 200, 0, 0);
    add_entry(&e[2], "/data/v5/rootfs-b.sq", 10, 300, 0, 0);
    add_entry(&e[3], "/data/v5/rootfs-c.sq", 10, 400, 0, 0);
    CHECK(v5_store_plan(c, 1, e, 4, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 1, "three droppable entries with keep_newest 2 drop one, n=%u", p.n);
    CHECK(p.n == 1 && p.del[0] == 1, "and it is the oldest droppable one, not the pinned");
    CHECK(p.freed == 10, "freed %llu", p.freed);

    /* an open entry is retained as well: it is not the pass's to count */
    add_entry(&e[0], "/data/v5/rootfs-a.sq", 10, 100, 0, 0);
    e[0].held = 1;
    add_entry(&e[1], "/data/v5/rootfs-b.sq", 10, 200, 0, 0);
    add_entry(&e[2], "/data/v5/rootfs-c.sq", 10, 300, 0, 0);
    CHECK(v5_store_plan(c, 1, e, 3, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 0, "an open entry does not spend the count either, n=%u", p.n);
}

static void test_pinned_is_never_dropped(void)
{
    struct v5_store_class c[1];
    struct v5_store_entry e[2];
    struct v5_store_plan p;

    add_class(&c[0], "rollback", "/data/v5/rollback", "*", 100, 0, 1);
    add_entry(&e[0], "/data/v5/rollback/floor", 90, 100, 0, 1);   /* pinned */
    add_entry(&e[1], "/data/v5/rollback/junk", 40, 200, 0, 0);
    CHECK(v5_store_plan(c, 1, e, 2, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 1 && p.del[0] == 1, "only the unpinned entry goes, n=%u", p.n);
    CHECK(p.freed == 40, "freed %llu", p.freed);
    CHECK(p.reason[0] == '\0' || strstr(p.reason, "nothing deletable") == NULL,
          "a class that fits after one drop says nothing: %s", p.reason);

    /* both pinned: nothing may be deleted, and the plan says why */
    add_entry(&e[1], "/data/v5/rollback/floor2", 40, 200, 0, 1);
    CHECK(v5_store_plan(c, 1, e, 2, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 0, "a class of pinned entries is untouchable, n=%u", p.n);
    CHECK(strstr(p.reason, "nothing deletable") != NULL,
          "an unsatisfiable class says why: %s", p.reason);
}

static void test_reserve_order(void)
{
    struct v5_store_class c[3];
    struct v5_store_entry e[3];
    struct v5_store_plan p;

    /* order 0 never yields; 9 is the weakest */
    add_class(&c[0], "keepme", "/data/v5/keep", "*", 1000, 0, 0);
    add_class(&c[1], "middle", "/data/v5/mid", "*", 1000, 0, 2);
    add_class(&c[2], "weak", "/data/v5/weak", "*", 1000, 0, 9);
    add_entry(&e[0], "/data/v5/keep/a", 50, 100, 0, 0);
    add_entry(&e[1], "/data/v5/mid/b", 50, 100, 1, 0);
    add_entry(&e[2], "/data/v5/weak/c", 50, 100, 2, 0);

    CHECK(v5_store_plan(c, 3, e, 3, 90, 0, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n >= 1, "the reserve forces a deletion, n=%u", p.n);
    CHECK(p.del[0] == 2, "the weakest class goes first, got %d", p.del[0]);
    CHECK(p.freed >= 90, "enough freed to reach the reserve: %llu", p.freed);
    CHECK(p.del[0] != 0, "a class with evict_order 0 is never touched");
}

static void test_claim(void)
{
    struct v5_store_class c[1];
    struct v5_store_entry e[2];
    struct v5_store_plan p;

    add_class(&c[0], "bootimg", "/data/v5", "boot-*.img", 100, 3, 1);
    add_entry(&e[0], "/data/v5/boot-1.img", 40, 100, 0, 0);
    add_entry(&e[1], "/data/v5/boot-2.img", 40, 200, 0, 0);

    /* 40 more fits (120 > cap) only after dropping one */
    CHECK(v5_store_plan(c, 1, e, 2, 10, 0, 0, 40, &p) == 0, "plan runs");
    CHECK(p.n >= 1 && p.admit == 1, "claim admitted after making room (n=%u)", p.n);
    CHECK(p.del[0] == 0, "it dropped the oldest");

    /* 120 can never fit in a 100 cap */
    CHECK(v5_store_plan(c, 1, e, 2, 10, 0, 0, 120, &p) == 0, "plan runs");
    CHECK(p.admit == 0, "an oversized claim is refused");
    CHECK(strstr(p.reason, "bootimg") != NULL, "the refusal names the class: %s", p.reason);

    /* the reserve can refuse a claim that the cap would allow */
    add_class(&c[0], "bootimg", "/data/v5", "boot-*.img", 1000, 0, 1);
    CHECK(v5_store_plan(c, 1, e, 2, 100, 0, 0, 60, &p) == 0, "plan runs");
    CHECK(p.admit == 0, "the reserve refuses it");
    CHECK(strstr(p.reason, "reserve") != NULL, "the refusal names the reserve: %s", p.reason);
}


/* A file a process still has open is never deleted: the bytes stay on the
 * partition until the holder exits and the content disappears from the tree
 * (measured on the device 2026-11-16). */
static void test_held_is_never_dropped(void)
{
    struct v5_store_class c[1];
    struct v5_store_entry e[2];
    struct v5_store_plan p;

    add_class(&c[0], "logs", "/data/v5/logs", "*", 100, 0, 4);
    add_entry(&e[0], "/data/v5/logs/a.log", 60, 100, 0, 0);
    add_entry(&e[1], "/data/v5/logs/b.log", 50, 200, 0, 0);
    e[0].held = 1;                       /* the oldest one is the open one */

    CHECK(v5_store_plan(c, 1, e, 2, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 1 && p.del[0] == 1, "the open entry is skipped, n=%u", p.n);
    CHECK(p.freed == 50, "freed %llu", p.freed);
}

static void test_held_blocks_the_cap(void)
{
    struct v5_store_class c[1];
    struct v5_store_entry e[2];
    struct v5_store_plan p;

    add_class(&c[0], "logs", "/data/v5/logs", "*", 100, 0, 4);
    add_entry(&e[0], "/data/v5/logs/a.log", 120, 100, 0, 0);
    add_entry(&e[1], "/data/v5/logs/b.log", 90, 200, 0, 0);
    e[0].held = 1;
    e[1].held = 1;

    CHECK(v5_store_plan(c, 1, e, 2, 0, 1000, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 0, "nothing is deletable, n=%u", p.n);
    CHECK(strstr(p.reason, "nothing deletable") != NULL, "reason: %s", p.reason);
    CHECK(strstr(p.reason, "(2 open, 210 B)") != NULL, "reason counts the open entries: %s",
          p.reason);
}

/* The reserve may not reach an open file either, and the class that can still
 * yield must be the one that does. */
static void test_held_never_yields_to_the_reserve(void)
{
    struct v5_store_class c[2];
    struct v5_store_entry e[2];
    struct v5_store_plan p;

    add_class(&c[0], "logs", "/data/v5/logs", "*", 1000, 0, 4);
    add_class(&c[1], "probe", "/data/v5/probe", "*", 1000, 0, 3);
    add_entry(&e[0], "/data/v5/logs/a.log", 60, 100, 0, 0);
    add_entry(&e[1], "/data/v5/probe/x.bin", 40, 200, 1, 0);
    e[0].held = 1;

    CHECK(v5_store_plan(c, 2, e, 2, 90, 0, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 1 && p.del[0] == 1, "only the probe entry yields, n=%u", p.n);
    CHECK(p.freed == 40, "freed %llu", p.freed);
    CHECK(strstr(p.reason, "reserve short") != NULL, "reason: %s", p.reason);
}

static int class_index(const struct v5_store_class *c, unsigned n, const char *name)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if (strcmp(c[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int plan_position(const struct v5_store_plan *p, int idx)
{
    unsigned i;

    for (i = 0; i < p->n; i++) {
        if (p->del[i] == idx) {
            return (int)i;
        }
    }
    return -1;
}

static unsigned load_table(const char *path, struct v5_store_class *c,
                           unsigned long long *reserve, unsigned long long *total)
{
    FILE *fh = fopen(path, "r");
    char line[512];
    unsigned n = 0;

    if (fh == NULL) {
        return 0;
    }
    while (fgets(line, sizeof(line), fh) != NULL && n < V5_STORE_MAX_CLASSES) {
        char err[256] = "";
        int rc;

        if (line[0] == '#') {
            v5_store_parse_header(line, reserve, total);
            continue;
        }
        if (line[0] == '\n' || line[0] == '\r' || line[0] == '\0') {
            continue;
        }
        rc = v5_store_parse_class(line, &c[n], err, sizeof(err));
        CHECK(rc == 0 || rc == 1, "the table's own row parses: %s", err);
        if (rc == 0) {
            n++;
        }
    }
    fclose(fh);
    /* A table with more rows than the parser's array is a table the box
     * refuses - v5disk exits 2 and nothing is ever trimmed, which is how the
     * 2026-12-06 round reached the box with three rows too many. The cap must
     * cover the table with room to spare, not cut it in silence. */
    CHECK(n < V5_STORE_MAX_CLASSES, "the table has at least %u rows and the parser holds %d",
          n, V5_STORE_MAX_CLASSES);
    return n;
}

/* The real table under the real rule. Measured on the box 2026-12-02: the
 * boot pass deleted the early dmesg rings, the saved panic records and the
 * panic counter while 50 MB of modem logs stayed - a file written before
 * the clock is stepped has an epoch mtime, so inside the logs class it is
 * the oldest entry and the first to go. The table now gives those files
 * rows of their own ahead of the logs row; this holds both the rows and the
 * rule that reads them. */
static void test_forensic_rows(const char *table_path)
{
    struct v5_store_class c[V5_STORE_MAX_CLASSES];
    struct v5_store_entry e[9];
    struct v5_store_plan p;
    unsigned long long reserve = 0, total = 0;
    const unsigned long long MIB = 1024ULL * 1024ULL;
    unsigned n = load_table(table_path, c, &reserve, &total);
    int logs, dmesg, bootlog, streak, crash;
    int i;

    CHECK(n > 0, "the table %s loads", table_path);
    if (n == 0) {
        return;
    }
    logs = class_index(c, n, "logs");
    dmesg = class_index(c, n, "dmesg");
    bootlog = class_index(c, n, "bootlog");
    streak = class_index(c, n, "streak");
    crash = class_index(c, n, "crash");
    CHECK(logs >= 0 && dmesg >= 0 && bootlog >= 0 && streak >= 0 && crash >= 0,
          "the forensic rows are in the table");
    if (logs < 0 || dmesg < 0 || bootlog < 0 || streak < 0 || crash < 0) {
        return;
    }
    CHECK(v5_store_config_ok(c, n, total, NULL, 0) == 0, "the table sums inside its total");

    /* what a boot writes before the clock is stepped */
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "dmesg.log") == dmesg, "the early ring");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "dmesg.late.log.2") == dmesg, "the late ring");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "boot.log") == bootlog, "the boot log");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "boot.log.1") == bootlog, "its rotation");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "panic-streak") == streak, "the counter");
    CHECK(v5_store_class_of(c, n, "/data/v5/crash", "1796141391-dmesg-ramoops-0") == crash,
          "a saved record");
    CHECK(v5_store_class_of(c, n, "/data/v5/crash", "abc-console-ramoops-0") == crash,
          "a console tail");
    /* and what stays in the logs class */
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "v5mdfs.log") == logs, "a modem log");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "usb.log") == logs, "an early log of the class");
    /* the sink files are classes of their own since 2026-12-05 */
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "messages.log.1") != logs,
          "a sink file is no longer the logs class's to trim");
    /* the counter never yields */
    CHECK(c[streak].evict_order == 0, "the counter never yields to the reserve");
    CHECK(c[dmesg].evict_order > 0 && c[dmesg].evict_order < c[logs].evict_order,
          "the rings yield after the logs class");

    /* The box on 2026-12-02: the logs class past its cap, every forensic file
     * older than every log. The pass trims the logs and touches no record. */
    add_entry(&e[0], "/data/v5/logs/v5mdfs.log", 21 * MIB, 1796213115L, logs, 0);
    add_entry(&e[1], "/data/v5/logs/v5mdfs.prev2.log", 21 * MIB, 1796213114L, logs, 0);
    add_entry(&e[2], "/data/v5/logs/v5mdfs.prevboot.log", 21 * MIB, 1796213113L, logs, 0);
    add_entry(&e[3], "/data/v5/logs/dmesg.late.log", 64 * 1024, 29, dmesg, 0);
    add_entry(&e[4], "/data/v5/logs/boot.log", 105 * 1024, 30, bootlog, 0);
    add_entry(&e[5], "/data/v5/logs/panic-streak", 2, 5, streak, 0);
    add_entry(&e[6], "/data/v5/crash/1796141391-dmesg-ramoops-0", 405000, 4, crash, 0);
    add_entry(&e[7], "/data/v5/crash/50e251a6-console-ramoops-0", 1640, 4, crash, 0);
    add_entry(&e[8], "/data/v5/logs/usb.log", 2 * MIB, 5, logs, 0);
    CHECK(v5_store_plan(c, n, e, 9, reserve, 300 * MIB, -1, 0, &p) == 0, "plan runs");
    for (i = 3; i < 8; i++) {
        CHECK(plan_position(&p, i) < 0, "%s is not trim fodder (position %d)",
              e[i].path, plan_position(&p, i));
    }
    /* What the class does give up is its own oldest - here the one log of
     * the class that was written before the clock stepped. */
    CHECK(p.n == 1 && p.del[0] == 8, "65 MiB of logs over a 64 MiB cap lose one, n=%u", p.n);

    /* The reserve short of space: the logs class gives first, then the
     * records and the rings - and the counter never, even with nothing else
     * left to give. */
    for (i = 0; i < 9; i++) {
        e[i].bytes = MIB;
    }
    e[5].bytes = 2;
    CHECK(v5_store_plan(c, n, e, 9, reserve, 0, -1, 0, &p) == 0, "plan runs");
    CHECK(plan_position(&p, 0) >= 0 && plan_position(&p, 8) >= 0, "the logs class yields");
    for (i = 3; i < 8; i++) {
        if (i == 5) {
            continue;
        }
        CHECK(plan_position(&p, i) > plan_position(&p, 0) && plan_position(&p, i) > plan_position(&p, 8),
              "%s yields only after the logs class", e[i].path);
    }
    CHECK(plan_position(&p, 5) < 0, "the panic counter is never deleted for space");
}

/* The live ledger was trim fodder in its own class (measured on the box,
 * 2026-12-02: the pass deleted incidents.tsv, 165,748 B, at the boot after
 * a trial return). The glob incidents.tsv* named the ledger and its six
 * evidence snapshots alike, keep_newest 2 counted seven, and the ledger -
 * rewritten before the clock is stepped, so the oldest by mtime - went
 * first. The snapshots are a class of their own now; the real table under
 * the real plan keeps the ledger whatever the snapshots do. */
static void test_ledger_keeps_its_snapshots_out(const char *table_path)
{
    struct v5_store_class c[V5_STORE_MAX_CLASSES];
    struct v5_store_entry e[8];
    struct v5_store_plan p;
    unsigned long long reserve = 0, total = 0;
    const unsigned long long MIB = 1024ULL * 1024ULL;
    unsigned n = load_table(table_path, c, &reserve, &total);
    int ledger, snapshots, i;

    CHECK(n > 0, "the table %s loads", table_path);
    if (n == 0) {
        return;
    }
    ledger = class_index(c, n, "incidents");
    snapshots = class_index(c, n, "snapshots");
    CHECK(ledger >= 0 && snapshots >= 0, "the ledger and the snapshots have rows");
    if (ledger < 0 || snapshots < 0) {
        return;
    }
    CHECK(snapshots < ledger, "the snapshots' row is read before the ledger's glob");
    CHECK(v5_store_class_of(c, n, "/data/v5", "incidents.tsv") == ledger, "the ledger");
    CHECK(v5_store_class_of(c, n, "/data/v5", "incidents.tsv.1") == ledger, "its rotation");
    CHECK(v5_store_class_of(c, n, "/data/v5", "incidents.tsv.snapshot-0000000035054") == snapshots,
          "a snapshot");
    CHECK(c[ledger].evict_order == 0 && c[snapshots].evict_order == 0,
          "neither yields to the reserve");

    /* The box: the ledger written at boot (mtime 30), six snapshots from real
     * time, the reserve satisfied. Nothing is deleted. */
    add_entry(&e[0], "/data/v5/incidents.tsv", 165748, 30, ledger, 0);
    for (i = 1; i < 7; i++) {
        char path[64];

        snprintf(path, sizeof(path), "/data/v5/incidents.tsv.snapshot-%010d", 35054 + i);
        add_entry(&e[i], path, 8579, 1796200000L + i, snapshots, 0);
    }
    CHECK(v5_store_plan(c, n, e, 7, reserve, 300 * MIB, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 0, "a ledger and six snapshots delete nothing, n=%u", p.n);

    /* A writer that left more than it keeps: the oldest snapshot goes, the
     * newest and the ledger stay. */
    add_entry(&e[7], "/data/v5/incidents.tsv.snapshot-9999999999", 8579, 1796299999L, snapshots, 0);
    CHECK(v5_store_plan(c, n, e, 8, reserve, 300 * MIB, -1, 0, &p) == 0, "plan runs");
    CHECK(p.n == 1 && p.del[0] == 1, "seven snapshots keep the newest six, n=%u", p.n);
    CHECK(plan_position(&p, 0) < 0, "the ledger is not one of them");
}

/* The three sinks, a class each (2026-12-05). A sink file written before the
 * clock is stepped carries a 1970 mtime: inside the logs class it was older
 * than every real-time entry, and the class sat at its cap with 42 MiB of
 * modem logs in it (measured on the box: important.log's mtime was
 * 1970-01-01, and it was next in line for the boot pass's oldest-first trim).
 * The logs class holds the modem logs again; the sinks are out of its race. */
static void test_sink_rows(const char *table_path)
{
    struct v5_store_class c[V5_STORE_MAX_CLASSES];
    struct v5_store_entry e[9];
    struct v5_store_plan p;
    unsigned long long reserve = 0, total = 0;
    const unsigned long long MIB = 1024ULL * 1024ULL;
    unsigned n = load_table(table_path, c, &reserve, &total);
    int logs, messages, important, critical, i;

    CHECK(n > 0, "the table %s loads", table_path);
    if (n == 0) {
        return;
    }
    logs = class_index(c, n, "logs");
    messages = class_index(c, n, "messages");
    important = class_index(c, n, "important");
    critical = class_index(c, n, "critical");
    CHECK(logs >= 0 && messages >= 0 && important >= 0 && critical >= 0,
          "the three sinks have rows");
    if (logs < 0 || messages < 0 || important < 0 || critical < 0) {
        return;
    }
    CHECK(v5_store_config_ok(c, n, total, NULL, 0) == 0, "the table sums inside its total");

    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "messages.log") == messages, "the window");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "messages.log.5") == messages, "its rotation");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "important.log") == important,
          "warn and error");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "important.log.31") == important,
          "a generation two weeks back");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "critical.log") == critical,
          "the crash sink");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "critical.log.7") == critical,
          "its rotation");
    CHECK(v5_store_class_of(c, n, "/data/v5/logs", "v5mdfs.log") == logs,
          "a modem log is the logs class's own");
    CHECK(messages < logs && important < logs && critical < logs,
          "each sink row is read before the logs glob");
    CHECK(c[critical].evict_order == 0, "a crash record never yields to the reserve");
    CHECK(c[messages].evict_order >= c[logs].evict_order,
          "the window yields no later than the modem logs");
    CHECK(c[important].evict_order > 0 && c[important].evict_order < c[logs].evict_order,
          "warn and error yield only after the logs class");

    /* The box: the logs class past its cap with modem logs, every sink file
     * stamped 1970. The pass trims the logs class and touches no sink. */
    add_entry(&e[0], "/data/v5/logs/v5mdfs.log", 21 * MIB, 1796213115L, logs, 0);
    add_entry(&e[1], "/data/v5/logs/v5mdfs.prev2.log", 21 * MIB, 1796213114L, logs, 0);
    add_entry(&e[2], "/data/v5/logs/v5mdfs.prevboot.log", 21 * MIB, 1796213113L, logs, 0);
    add_entry(&e[3], "/data/v5/logs/messages.log", 2 * MIB, 40, messages, 0);
    add_entry(&e[4], "/data/v5/logs/messages.log.1", 2 * MIB, 39, messages, 0);
    add_entry(&e[5], "/data/v5/logs/important.log", 90000, 4, important, 0);
    add_entry(&e[6], "/data/v5/logs/important.log.1", 2 * MIB, 3, important, 0);
    add_entry(&e[7], "/data/v5/logs/critical.log", 12000, 6, critical, 0);
    add_entry(&e[8], "/data/v5/logs/usb.log", 2 * MIB, 5, logs, 0);
    CHECK(v5_store_plan(c, n, e, 9, reserve, 300 * MIB, -1, 0, &p) == 0, "plan runs");
    for (i = 3; i < 8; i++) {
        CHECK(plan_position(&p, i) < 0, "%s is not trim fodder (position %d)",
              e[i].path, plan_position(&p, i));
    }
    CHECK(p.n == 1 && p.del[0] == 8, "65 MiB of logs over a 64 MiB cap lose one, n=%u", p.n);

    /* The reserve short of space: the window and the modem logs go first,
     * warn and error after them - and a crash record never, with nothing
     * else left to give. */
    for (i = 0; i < 9; i++) {
        e[i].bytes = MIB;
    }
    CHECK(v5_store_plan(c, n, e, 9, reserve, 0, -1, 0, &p) == 0, "plan runs");
    CHECK(plan_position(&p, 0) >= 0 && plan_position(&p, 3) >= 0 && plan_position(&p, 5) >= 0,
          "the modem logs, the window and warn/error all yield");
    CHECK(plan_position(&p, 5) > plan_position(&p, 0) && plan_position(&p, 6) > plan_position(&p, 0),
          "warn and error yield only after the logs class");
    CHECK(plan_position(&p, 7) < 0, "the crash sink is never deleted for space");
}

int main(int argc, char **argv)
{
    (void)plan_contains;
    test_forensic_rows(argc > 1 ? argv[1] : "configs/storage/classes.tsv");
    test_ledger_keeps_its_snapshots_out(argc > 1 ? argv[1] : "configs/storage/classes.tsv");
    test_sink_rows(argc > 1 ? argv[1] : "configs/storage/classes.tsv");
    test_parse();
    test_header();
    test_config_ok();
    test_cap_eviction();
    test_parse_pin();
    test_keep_newest();
    test_keep_newest_ignores_retained();
    test_pinned_is_never_dropped();
    test_held_is_never_dropped();
    test_held_blocks_the_cap();
    test_held_never_yields_to_the_reserve();
    test_parse_pin();
    test_reserve_order();
    test_claim();
    printf("test_v5disk: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
