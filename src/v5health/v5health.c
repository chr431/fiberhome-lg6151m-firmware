/* v5health - the judge of the health plane (ADR-0018).
 *
 * Three roles stay and there is no fourth process: v5super keeps lifecycle,
 * v5state keeps the fact bus, and this daemon reads a registry of checks,
 * observes, folds, records and - rarely - asks. The shape is the ADR's ten
 * rules, mapped one to one:
 *
 *   rule 2  the registry is data: configs/health/checks.tsv, installed to
 *           /etc/v5/health/checks.tsv the way the storage classes are;
 *   rule 3  four values (ok/degraded/down/unknown) and one fixed fold;
 *   rule 4  facts come from producers: this file opens no device node, only
 *           the state snapshot, /proc and the two sockets it already used;
 *   rule 6  verbs are bounded: restart:<svc> through the supervisor socket
 *           inside a per-row budget, withdraw:<set> as a render on the bus,
 *           and no dial - ever;
 *   rule 7  the ledger is edge-triggered with dwell, coalescing, a per-source
 *           rate limit and severity-banded retention;
 *   rule 8  this daemon never judges itself: its own row is a process
 *           observation like any other, and its neighbours (the supervisor's
 *           restart budget, the age of state.json) are what say whether it
 *           stays up and keeps publishing;
 *   rule 10 a restart seeds every check's current value and writes one
 *           plane.started row, so recovery does not replay the flood.
 */
#define _GNU_SOURCE
#include "v5health.h"
#include "snapshot.h"
#include "lg_ipc.h"
#include "lg_manifest.h"
#include "lg_proc.h"
#include "lg_util.h"
#include "lg_json.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define HEALTH_SCHEMA "v5.health.v2"
#define LEDGER_ROTATE_BYTES (4ULL * 1024ULL * 1024ULL)
#define LEDGER_READ_CAP (8ULL * 1024ULL * 1024ULL)
#define STATE_READ_CAP (128ULL * 1024ULL)
/* ADR-0033: the snapshot is generation-gated. One DUMP round-trip per refresh
 * answers both questions the full read used to answer by weight - is the
 * plane alive, and has the content moved - and the 128 KB re-parse runs only
 * when the live generation differs from the generation of the parsed cache. */
#define STATE_QUERY_TIMEOUT_MS 300
/* "the plane has never answered in this life": past every staleness_ms in the
 * registry, and a bounded number to publish. */
#define STATE_UNANSWERED_MS (3600ULL * 1000ULL)
/* observation caches: one /proc walk serves every process row due in the same
 * cycle; the age cap is the latency the cache may add to a row's declared
 * max_detect_ms, and the walk itself runs only when such a row is due
 * (ADR-0033; registry cadences are 5 s on the box, the old cap sat under the
 * 250 ms tick and made every tick walk) */
#define ROSTER_MAX_AGE_MS 250
/* A manifest changes only when a unit is re-declared, and v5super restarts that
 * unit within its own reload period; the roster reads the tree far less often
 * than it walks /proc, because the walk is the cost and the exec is not. */
#define MANIFEST_MAX_AGE_MS 5000
#define PUBLISH_PERIOD_MS 1000

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

struct options {
    const char *checks_path;
    const char *state_dir;
    const char *state_socket;
    const char *super_socket;
    const char *services_dir;
    const char *health_file;
    const char *incident_file;
    /* The kernel ring the judge may read for an evidence snapshot: given by
     * the manifest, never assumed (ADR-0018 rule 4, amended 2026-11-23). */
    const char *kernel_ring;
    /* The ledger's intake, given the same way: without the option nothing is
     * read from it. */
    const char *intake;
    unsigned long long tick_ms;
    int once;
    int no_restart;
    int verbose;
    int retention_audit;
};

/* Observation kinds, pre-parsed once per row so the hot path never parses. */
enum ob_kind {
    OB_FACT,
    OB_PROC,  /* proc:<unit>: the unit's manifest is the exact cmdline */
    OB_ARGV0, /* argv0:<token>: a launcher that builds its own cmdline */
    OB_STATVFS,
    OB_AGE,
    OB_DELTA,
    OB_STATS, /* stats:<field>: the bus's own telemetry in state.json */
    OB_EVENT
};

struct check_rt {
    /* committed state */
    enum v5_health_value value;
    unsigned long long since_ms;
    /* dwell candidate */
    enum v5_health_value pending;
    int has_pending;
    unsigned long long pending_since_ms;
    /* observation */
    char detail[96];
    unsigned long long observed_num; /* statvfs used bytes / age ms / delta still-ms */
    unsigned long long observed_aux; /* statvfs free bytes */
    /* pre-parsed observation */
    enum ob_kind kind;
    int proc_slot;                   /* roster slot, -1 = no identity to judge */
    char ob_arg1[128];               /* fact key / argv0 / path / delta rx key */
    char ob_arg2[128];               /* delta tx key */
    unsigned long long ob_arg3;      /* delta window ms */
    unsigned long long expect_bound; /* lt:<n> */
    /* delta bookkeeping (an rx/tx pair: offered traffic with no return is
     * down, an idle path is unknown) */
    int delta_have_prev;
    char delta_last[96];
    unsigned long long delta_changed_ms;
    char delta_tx_last[96];
    unsigned long long delta_tx_changed_ms;
    /* an age: row's one reading of the wall clock (v5health.h, ADR-0018
     * amendment 2026-11-23) */
    struct v5_health_age age;
    /* ledger */
    struct v5_health_rate rate;
    int last_row_have;
    char last_from[16], last_to[16];
    unsigned long long last_row_ms;
    unsigned long long last_row_offset;
    unsigned last_repeat;
    char last_line[512]; /* the row as written, without the newline */
    size_t last_line_len;
    /* verbs */
    struct v5_restart_budget budget;
    int verb_exhausted;
    int ever_real;       /* has held ok or degraded since the start */
    int withdraw_active; /* the render marker is currently on the bus */
    int exempt_active;
    int render_pending; /* seed reconciliation not yet confirmed */
    int verb_set_have;
    char verb_set[64]; /* restart target or withdraw set */
    int is_data_free;
};

/* The ledger's intake (the section of that name below): one read of the
 * claimed file, the components it keeps a rate for, and the rate a check has
 * when the registry names none. */
#define INTAKE_READ_CAP (256ULL * 1024ULL)
#define INTAKE_SOURCES_MAX 16
#define INTAKE_ROWS_PER_MIN 12

struct intake_source {
    char component[V5_HEALTH_FIELD_MAX];
    struct v5_health_rate rate;
};

struct ctx {
    struct options opt;
    struct v5_health_table table;
    struct check_rt rt[V5_HEALTH_MAX_CHECKS];
    unsigned long long next_due[V5_HEALTH_MAX_CHECKS];
    /* the state snapshot: the bus as a file, re-parsed only when the plane's
     * live generation moves (ADR-0033) */
    struct lg_json *state_root;
    int snapshot_valid;
    unsigned long long state_generation;
    char state_boot_id[40];
    int state_alive;
    unsigned long long state_alive_ms;
    /* ops telemetry: the counters this class of question gets answered with */
    unsigned long long snapshot_parses;
    unsigned long long roster_scans;
    /* one /proc walk for every process row, and the manifests it judges */
    struct lg_proc_roster roster;
    struct lg_manifest man;
    unsigned long long man_ms;
    unsigned long long roster_ms;
    int roster_valid;
    /* identity and misc */
    char boot_short[16];
    struct lg_buf last_written;
    unsigned long long last_write_ms;
    unsigned long long last_publish_ms;
    unsigned long long next_retention_ms;
    unsigned long long cycles;
    /* The plane's own start, the anchor of the bounded assembly window
     * (v5_health_mask_assembly). Monotonic: a wall-clock step must not open or
     * close the window. */
    unsigned long long started_ms;
    int seeded;
    int publish_ok;
    /* the evidence snapshot: when the last one was written this boot */
    int have_snapshot;
    unsigned long long last_snapshot_ms;
    /* the intake's per-component rates */
    struct intake_source intake[INTAKE_SOURCES_MAX];
    unsigned intake_n;
};

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--checks PATH] [--state-dir DIR] [--state-socket PATH]\n"
            "          [--super-socket PATH] [--services-dir DIR] [--health-file PATH]\n"
            "          [--incident-file PATH] [--kernel-ring PATH] [--intake PATH]\n"
            "          [--tick-ms N] [--once] [--no-restart] [--retention-audit]\n"
            "          [--verbose]\n",
            argv0);
}

static unsigned long long uptime_ms(void)
{
    char buf[64];
    double up = 0.0;

    if (lg_read_file("/proc/uptime", buf, sizeof(buf), NULL) != 0) {
        return 0;
    }
    if (sscanf(buf, "%lf", &up) != 1) {
        return 0;
    }
    return (unsigned long long)(up * 1000.0);
}

static void read_boot_id(struct ctx *c)
{
    char buf[64];
    const char *src = NULL;

    if (c->snapshot_valid && c->state_boot_id[0] != '\0') {
        src = c->state_boot_id;
    } else if (lg_read_file("/proc/sys/kernel/random/boot_id", buf, sizeof(buf), NULL) == 0) {
        src = buf;
    }
    c->boot_short[0] = '\0';
    if (src != NULL) {
        size_t n = 0;
        for (const char *p = src; *p != '\0' && n < sizeof(c->boot_short) - 1; p++) {
            if (*p != '-') {
                c->boot_short[n++] = *p;
            }
        }
        c->boot_short[n] = '\0';
    }
}

/* --- the incident ledger ------------------------------------------------ */

static unsigned long long ledger_size(const char *path)
{
    struct stat st;

    if (path == NULL || stat(path, &st) != 0) {
        return 0;
    }
    return (unsigned long long)st.st_size;
}

/* Append one row; returns the byte offset the row starts at, or -1. When
 * line_out is not NULL it receives the exact bytes written (newline
 * included), so a later coalesce can splice that row in place. */
static long long ledger_append(struct ctx *c, const struct v5_health_row_input *in,
                               char *line_out, size_t line_outsz)
{
    static const char header[] =
        "# v5.health.ledger.v1"
        "\tts\tboot_id\tuptime_ms\tseverity\tcategory\tcomponent\t"
        "duration_ms\tevidence_ref\tdetail\n";
    char line[512];
    struct v5_health_row_input copy = *in;
    char stamp[32];
    int len;
    int fd;
    long long offset;

    if (c->opt.incident_file == NULL || c->opt.incident_file[0] == '\0') {
        return -1;
    }
    if (copy.ts == NULL) {
        /* R2: dating a clockless row 1970 makes the retention audit read a
         * fabricated epoch. Name the condition instead. */
        if (v5_health_ledger_ts(stamp, sizeof(stamp), (long long)time(NULL),
                                uptime_ms()) <= 0) {
            copy.ts = "-";
        } else {
            copy.ts = stamp;
        }
    }
    if (copy.boot_id == NULL || copy.boot_id[0] == '\0') {
        copy.boot_id = c->boot_short[0] != '\0' ? c->boot_short : "-";
    }
    if (copy.uptime_ms == 0) {
        copy.uptime_ms = uptime_ms();
    }
    len = v5_health_row_line(line, sizeof(line), &copy);
    if (len <= 0) {
        return -1;
    }
    fd = open(c->opt.incident_file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        return -1;
    }
    if (ledger_size(c->opt.incident_file) == 0) {
        (void)lg_write_all(fd, header, sizeof(header) - 1);
    }
    offset = (long long)ledger_size(c->opt.incident_file);
    if (lg_write_all(fd, line, (size_t)len) != 0) {
        offset = -1;
    } else if (line_out != NULL && (size_t)len < line_outsz) {
        memcpy(line_out, line, (size_t)len);
        line_out[len] = '\0';
    }
    (void)close(fd);
    return offset;
}

/* Coalescing (rule 7): an identical transition inside coalesce_ms bumps the
 * repeat counter on the previous row instead of appending another one. The
 * previous row is re-written in place (atomic tmp+rename), with "repeat=N"
 * as a trailing eleventh field; the offset is only trusted while this
 * process has been the appender since that row. */
static int ledger_bump_repeat(struct ctx *c, struct check_rt *rt)
{
    char *body;
    size_t len;
    char new_line[560];
    int new_len;
    char tmp[512];
    int fd;
    int ok;

    if (!rt->last_row_have || rt->last_line_len == 0 ||
        rt->last_row_offset >= LEDGER_READ_CAP) {
        return -1;
    }
    body = malloc(LEDGER_READ_CAP);
    if (body == NULL) {
        return -1;
    }
    if (lg_read_file(c->opt.incident_file, body, LEDGER_READ_CAP, &len) != 0 ||
        len <= rt->last_row_offset + rt->last_line_len + 1) {
        free(body);
        return -1;
    }
    rt->last_repeat++;
    new_len = snprintf(new_line, sizeof(new_line), "%.*s\trepeat=%u\n",
                       (int)rt->last_line_len, rt->last_line, rt->last_repeat);
    if (new_len <= 0 || (size_t)new_len >= sizeof(new_line)) {
        free(body);
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s.new", c->opt.incident_file);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
    if (fd < 0) {
        free(body);
        return -1;
    }
    ok = lg_write_all(fd, body, (size_t)rt->last_row_offset) == 0;
    ok = ok && lg_write_all(fd, new_line, (size_t)new_len) == 0;
    ok = ok && lg_write_all(fd, body + rt->last_row_offset + rt->last_line_len + 1,
                            len - rt->last_row_offset - rt->last_line_len - 1) == 0;
    (void)close(fd);
    if (!ok || rename(tmp, c->opt.incident_file) != 0) {
        (void)unlink(tmp);
        free(body);
        return -1;
    }
    free(body);
    /* the row on disk is now the longer line; a further bump splices that */
    if ((size_t)new_len - 1 < sizeof(rt->last_line)) {
        memcpy(rt->last_line, new_line, (size_t)new_len - 1);
        rt->last_line[new_len - 1] = '\0';
        rt->last_line_len = (size_t)new_len - 1;
    }
    return 0;
}

static void ledger_forget_rows(struct ctx *c)
{
    for (size_t i = 0; i < c->table.count; i++) {
        c->rt[i].last_row_have = 0;
        c->rt[i].last_line_len = 0;
    }
}

/* --- observations -------------------------------------------------------- */

static void snapshot_refresh(struct ctx *c)
{
    char path[512];
    char *body;
    char err[96];
    struct lg_json *root;
    unsigned long long now = lg_mono_ms();
    unsigned long long gen = 0;
    char reply[64];
    int alive = 0;

    if (lg_request(c->opt.state_socket, "DUMP", reply, sizeof(reply),
                   STATE_QUERY_TIMEOUT_MS) == 0 &&
        sscanf(reply, "OK %llu", &gen) == 1) {
        c->state_alive = 1;
        c->state_alive_ms = now;
        alive = 1;
    } else {
        c->state_alive = 0;
    }
    if (alive && c->snapshot_valid && gen == c->state_generation) {
        return; /* content unchanged: the cache is the truth */
    }
    if (!alive && c->snapshot_valid) {
        /* The plane is not answering; the last parsed content stays the
         * known truth and staleness does the honest thing with it. */
        return;
    }
    c->snapshot_valid = 0;
    if (c->state_root != NULL) {
        lg_json_free(c->state_root);
        c->state_root = NULL;
    }
    if (lg_path_join(path, sizeof(path), c->opt.state_dir, "state.json") != 0) {
        return;
    }
    body = malloc(STATE_READ_CAP);
    if (body == NULL) {
        return;
    }
    if (lg_read_file(path, body, STATE_READ_CAP, NULL) != 0) {
        free(body);
        return;
    }
    root = lg_json_parse(body, err, sizeof(err));
    free(body);
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        return;
    }
    c->state_root = root;
    c->snapshot_valid = 1;
    c->snapshot_parses++;
    /* The cache adopts the generation embedded in the file: if a debounced
     * publish is still in flight the live counter stays ahead, and the next
     * tick re-reads - the gate converges instead of skipping. */
    c->state_generation = (unsigned long long)lg_json_get_int(root, "generation", 0);
    {
        const char *bid = lg_json_get_str(root, "boot_id", "");
        snprintf(c->state_boot_id, sizeof(c->state_boot_id), "%s", bid != NULL ? bid : "");
    }
}

static const char *snapshot_fact(const struct ctx *c, const char *key)
{
    const struct lg_json *facts;

    if (!c->snapshot_valid || c->state_root == NULL) {
        return NULL;
    }
    facts = lg_json_obj_get(c->state_root, "facts");
    if (facts == NULL || facts->type != LG_JSON_OBJ) {
        return NULL;
    }
    return lg_json_str(lg_json_obj_get(facts, key));
}

/* Freshness is the plane answering, not the file's birth time: a state that
 * has not changed is not stale (ADR-0033). This is what a row's staleness_ms
 * bounds - the time since the last successful DUMP answer. */
static unsigned long long snapshot_age_ms(const struct ctx *c)
{
    unsigned long long now = lg_mono_ms();

    if (!c->state_alive || c->state_alive_ms == 0 || now < c->state_alive_ms) {
        return STATE_UNANSWERED_MS;
    }
    return now - c->state_alive_ms;
}

/* The published surfaces carry whole seconds: a live plane answers 0 and a
 * dead one 3600000, and a value that changed every cycle would re-dirty the
 * bus (and re-write health.json) forever - the self-churn ADR-0033 removes. */
static unsigned long long snapshot_age_published_ms(const struct ctx *c)
{
    return snapshot_age_ms(c) / 1000ULL * 1000ULL;
}

/* The roster is the manifest, read: a proc: row names a unit, the unit's .svc
 * file carries the exec and the args, and the roster judges that exact cmdline
 * against /proc. A row whose unit has no manifest reads unknown - the plane
 * cannot know what the unit was started as, and the weaker guess (argv[0]) is
 * what let one status client read as a second instance (measured 2026-11-17).
 * argv0: rows stay for the three CCCI helpers, whose launcher builds the
 * cmdline itself; the registry says so per row. */
static int roster_row_due(const struct ctx *c, unsigned long long now)
{
    for (size_t i = 0; i < c->table.count; i++) {
        if ((c->rt[i].kind == OB_PROC || c->rt[i].kind == OB_ARGV0) &&
            c->table.rows[i].cadence_ms != 0 && now >= c->next_due[i]) {
            return 1;
        }
    }
    return 0;
}

static void roster_refresh(struct ctx *c)
{
    unsigned long long now = lg_mono_ms();
    char err[96];
    int need_manifest = 0;

    if (c->roster_ms != 0 && now - c->roster_ms < ROSTER_MAX_AGE_MS) {
        return;
    }
    /* A walk only when a process row is actually judged this cycle: rows
     * come due at their registry cadence (5 s on the box), and the old
     * shape walked all of /proc every tick to serve them (ADR-0033). The
     * first pass has no roster yet, so the seed walk always runs; a failed
     * scan retries the same way. */
    if (c->roster_valid && !roster_row_due(c, now)) {
        return;
    }
    lg_proc_roster_init(&c->roster);
    for (size_t i = 0; i < c->table.count; i++) {
        if (c->rt[i].kind == OB_PROC) {
            need_manifest = 1;
            break;
        }
    }
    if (need_manifest && (c->man_ms == 0 || now - c->man_ms >= MANIFEST_MAX_AGE_MS)) {
        lg_manifest_init(&c->man);
        if (lg_manifest_load_dir(c->opt.services_dir, &c->man, err, sizeof(err)) != 0 &&
            c->man.count == 0 && c->opt.verbose) {
            fprintf(stderr, "v5health: manifests %s: %s\n", c->opt.services_dir, err);
        }
        c->man_ms = now;
    }
    for (size_t i = 0; i < c->table.count; i++) {
        struct check_rt *rt = &c->rt[i];
        struct lg_cmdline want;
        const struct lg_service_spec *spec;

        rt->proc_slot = -1;
        if (rt->kind == OB_PROC) {
            spec = lg_manifest_find(&c->man, rt->ob_arg1);
            if (spec == NULL || spec->exec[0] == '\0') {
                continue;
            }
            lg_service_cmdline(spec, &want);
            rt->proc_slot = lg_proc_roster_add(&c->roster, &want, LG_PROC_MATCH_EXACT);
        } else if (rt->kind == OB_ARGV0) {
            memset(&want, 0, sizeof(want));
            snprintf(want.argv[0], sizeof(want.argv[0]), "%s", rt->ob_arg1);
            want.argc = 1;
            rt->proc_slot = lg_proc_roster_add(&c->roster, &want, LG_PROC_MATCH_ARGV0);
        }
    }
    if (lg_proc_roster_scan(&c->roster, err, sizeof(err)) == 0) {
        c->roster_ms = now;
        c->roster_valid = 1;
        c->roster_scans++;
    } else {
        c->roster_valid = 0;
        if (c->opt.verbose) {
            fprintf(stderr, "v5health: roster: %s\n", err);
        }
    }
}

static enum v5_health_value observe(struct ctx *c, size_t i, unsigned long long now)
{
    struct check_rt *rt = &c->rt[i];
    const struct v5_health_check *row = &c->table.rows[i];
    enum v5_health_value v = V5_HV_UNKNOWN;
    /* built in a local, copied out once: gcc's overlap analysis cannot
     * prove rt->detail and the row fields it quotes are distinct after
     * inlining, and a judged detail is never worth a -Wrestrict fight */
    char detail[96];

    detail[0] = '\0';
    switch (rt->kind) {
    case OB_PROC:
    case OB_ARGV0: {
        int n;
        int workers;

        if (rt->proc_slot < 0) {
            /* No manifest, no identity: the plane cannot know what the unit
             * was started as, and falling back to argv[0] is the defect this
             * row retired (a status client read as an instance). */
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "%s %.40s: no identity",
                     rt->kind == OB_PROC ? "unit" : "argv0", rt->ob_arg1);
            break;
        }
        if (!c->roster_valid) {
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "roster unreadable");
            break;
        }
        n = lg_proc_roster_count(&c->roster, rt->proc_slot);
        v = v5_health_judge_proc(n, row->expect);
        /* matches counts instances. A worker an instance forked carries the
         * same argv, so it is named when there is one, and never counted
         * (lg_proc.h, lg_proc_classify): "matches=3" for one dnsmasq with two
         * TCP queries in flight was the 2026-11-25 false down. */
        workers = lg_proc_roster_workers(&c->roster, rt->proc_slot);
        if (workers > 0) {
            snprintf(detail, sizeof(detail), "%s %.40s matches=%d workers=%d",
                     rt->kind == OB_PROC ? "unit" : "argv0", rt->ob_arg1, n, workers);
        } else {
            snprintf(detail, sizeof(detail), "%s %.40s matches=%d",
                     rt->kind == OB_PROC ? "unit" : "argv0", rt->ob_arg1, n);
        }
        break;
    }
    case OB_STATVFS: {
        struct statvfs st;

        if (statvfs(rt->ob_arg1, &st) != 0) {
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "statvfs %s: %s", rt->ob_arg1, strerror(errno));
        } else {
            rt->observed_num = ((unsigned long long)st.f_blocks - st.f_bavail) * st.f_frsize;
            rt->observed_aux = (unsigned long long)st.f_bavail * st.f_frsize;
            v = v5_health_judge_lt(rt->observed_num, rt->expect_bound);
            snprintf(detail, sizeof(detail), "used=%llu free=%llu", rt->observed_num,
                     rt->observed_aux);
        }
        break;
    }
    case OB_AGE: {
        struct stat st;
        unsigned long long mtime_ms;
        unsigned long long seen_ms;
        long long wall_off_ms;
        unsigned long long age;

        if (stat(rt->ob_arg1, &st) != 0) {
            v5_health_age_forget(&rt->age);
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "stat %s: %s", rt->ob_arg1, strerror(errno));
            break;
        }
        mtime_ms = (unsigned long long)st.st_mtim.tv_sec * 1000ULL +
                   (unsigned long long)st.st_mtim.tv_nsec / 1000000ULL;
        /* Both clocks are read after the look, never before: a rewrite of the
         * marker between a clock read and this stat() carries an mtime newer
         * than that read, and the look could not place it (v5health.h,
         * measured on the box 2026-11-23). */
        seen_ms = lg_mono_ms();
        wall_off_ms = (long long)lg_now_ms() - (long long)seen_ms;
        if (!v5_health_age_of(&rt->age, mtime_ms, seen_ms, wall_off_ms, &age)) {
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "age %s: stamped by a clock this plane never saw",
                     rt->ob_arg1);
            break;
        }
        rt->observed_num = age;
        v = v5_health_judge_lt(rt->observed_num, rt->expect_bound);
        snprintf(detail, sizeof(detail), "age_ms=%llu", rt->observed_num);
        break;
    }
    case OB_FACT: {
        if (!c->state_alive) {
            /* ADR-0033: freshness is the plane answering. A fact whose bus
             * cannot be reached is unknown the moment the plane goes quiet -
             * the staleness bound below polices a slow plane instead. */
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "state plane not answering");
        } else if (!c->snapshot_valid) {
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "state.json unreadable");
        } else if (row->staleness_ms > 0 && snapshot_age_ms(c) > row->staleness_ms) {
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "snapshot age over staleness %llu",
                     row->staleness_ms);
        } else {
            const char *value = snapshot_fact(c, rt->ob_arg1);

            if (value == NULL) {
                v = V5_HV_UNKNOWN;
                snprintf(detail, sizeof(detail), "fact %s absent", rt->ob_arg1);
            } else {
                v = v5_health_judge_eq(value, row->expect);
                snprintf(detail, sizeof(detail), "%s=%s", rt->ob_arg1, value);
            }
        }
        break;
    }
    case OB_DELTA: {
        const char *rx = c->snapshot_valid ? snapshot_fact(c, rt->ob_arg1) : NULL;
        const char *tx = c->snapshot_valid ? snapshot_fact(c, rt->ob_arg2) : NULL;

        if (rx == NULL || tx == NULL) {
            v = V5_HV_UNKNOWN;
            if (strcmp(row->id, "bearer.path") == 0) {
                const char *pa = c->snapshot_valid ? snapshot_fact(c, "modem.path_active") : NULL;
                if (pa != NULL && strcmp(pa, "0") == 0) {
                    snprintf(detail, sizeof(detail), "standby (not default route; modem.path_active=0)");
                } else {
                    snprintf(detail, sizeof(detail), "fact %s,%s absent", rt->ob_arg1, rt->ob_arg2);
                }
            } else {
                snprintf(detail, sizeof(detail), "fact %s,%s absent", rt->ob_arg1, rt->ob_arg2);
            }
        } else {
            char last[96];
            char txlast[96];

            snprintf(last, sizeof(last), "%s", rx);
            snprintf(txlast, sizeof(txlast), "%s", tx);
            if (!rt->delta_have_prev || strcmp(rt->delta_last, last) != 0) {
                memcpy(rt->delta_last, last, strlen(last) + 1);
                rt->delta_have_prev = 1;
                rt->delta_changed_ms = now;
            }
            if (strcmp(rt->delta_tx_last, txlast) != 0) {
                memcpy(rt->delta_tx_last, txlast, strlen(txlast) + 1);
                rt->delta_tx_changed_ms = now;
            }
            {
                unsigned long long rx_since = now > rt->delta_changed_ms
                                                  ? now - rt->delta_changed_ms
                                                  : 0;
                unsigned long long tx_since = now > rt->delta_tx_changed_ms
                                                  ? now - rt->delta_tx_changed_ms
                                                  : 0;

                rt->observed_num = rx_since;
                v = v5_health_judge_delta(rt->delta_have_prev, rx_since, tx_since, rt->ob_arg3);
                snprintf(detail, sizeof(detail), "%s=%s %s=%s rx_still=%llu tx_still=%llu",
                         rt->ob_arg1, rx, rt->ob_arg2, tx, rx_since, tx_since);
            }
        }
        break;
    }
    case OB_STATS: {
        /* The bus's own telemetry: state.json carries rejected/error at the
         * top level (audit A3). It is not a fact, so it has no staleness
         * bound of its own - bus.snapshot judges the plane's heartbeat and
         * this row judges what the plane refused. */
        if (!c->state_alive) {
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "state plane not answering");
        } else if (!c->snapshot_valid || c->state_root == NULL) {
            v = V5_HV_UNKNOWN;
            snprintf(detail, sizeof(detail), "state.json unreadable");
        } else {
            long long rejected = lg_json_get_int(c->state_root, rt->ob_arg1, -1);

            if (rejected < 0) {
                v = V5_HV_UNKNOWN;
                snprintf(detail, sizeof(detail), "stats.%s absent", rt->ob_arg1);
            } else {
                char value[32];
                const char *err = lg_json_get_str(c->state_root, "error", "");

                rt->observed_num = (unsigned long long)rejected;
                snprintf(value, sizeof(value), "%lld", rejected);
                v = v5_health_judge_eq(value, row->expect);
                snprintf(detail, sizeof(detail), "%s=%lld%s%s",
                         rt->ob_arg1, rejected,
                         (err != NULL && err[0] != '\0') ? " error=" : "",
                         (err != NULL && err[0] != '\0') ? err : "");
            }
        }
        break;
    }
    case OB_EVENT:
    default:
        /* Declared but not listened for in this build: unknown, honestly. */
        v = V5_HV_UNKNOWN;
        snprintf(detail, sizeof(detail), "event source %s has no listener", rt->ob_arg1);
        break;
    }
    memcpy(rt->detail, detail, strlen(detail) + 1);
    return v;
}

/* --- verbs (rule 6) ------------------------------------------------------ */

static int state_set(struct ctx *c, const char *key, const char *value)
{
    const char *keys[1];
    const char *values[1];

    keys[0] = key;
    values[0] = value;
    return lg_state_push_many(c->opt.state_socket, keys, values, 1, 300);
}

static int state_del(struct ctx *c, const char *key)
{
    char cmd[160];
    char reply[64];

    snprintf(cmd, sizeof(cmd), "DEL %s", key);
    if (lg_request(c->opt.state_socket, cmd, reply, sizeof(reply), 300) != 0 ||
        strncmp(reply, "OK", 2) != 0) {
        return -1;
    }
    return 0;
}

static void fire_verb(struct ctx *c, size_t i, int render_only)
{
    struct check_rt *rt = &c->rt[i];
    const struct v5_health_check *row = &c->table.rows[i];
    unsigned long long now = lg_mono_ms();
    struct v5_health_row_input in;

    if (strncmp(row->verb, "restart:", 8) == 0 && !render_only) {
        char cmd[96];
        char reply[128];

        if (c->opt.no_restart) {
            return;
        }
        if (!v5_health_budget_may_restart(&rt->budget, now)) {
            rt->verb_exhausted = 1;
            memset(&in, 0, sizeof(in));
            in.severity = "SEV3";
            in.category = "verb";
            in.component = row->id;
            in.evidence_ref = "health.json";
            in.detail = "verb_exhausted: the plane keeps reporting without acting";
            (void)ledger_append(c, &in, NULL, 0);
            return;
        }
        snprintf(cmd, sizeof(cmd), "RESTART %s", rt->verb_set);
        memset(&in, 0, sizeof(in));
        in.severity = "SEV3";
        in.category = "verb";
        in.component = row->id;
        in.evidence_ref = "health.json";
        if (lg_request(c->opt.super_socket, cmd, reply, sizeof(reply), 400) == 0 &&
            strncmp(reply, "OK", 2) == 0) {
            in.detail = "restart requested";
        } else {
            in.detail = "restart refused";
        }
        (void)ledger_append(c, &in, NULL, 0);
    }
    if (strncmp(row->verb, "withdraw:", 9) == 0 && rt->verb_set_have) {
        char key[128];

        snprintf(key, sizeof(key), "health.withdraw.%s", rt->verb_set);
        if (state_set(c, key, row->id) == 0) {
            rt->withdraw_active = 1;
        }
    }
    if (strcmp(row->excludes, "upstream") == 0) {
        if (state_set(c, "health.exempt.upstream", row->id) == 0) {
            rt->exempt_active = 1;
        }
    }
}

static void clear_verb_renders(struct ctx *c, size_t i)
{
    struct check_rt *rt = &c->rt[i];
    const struct v5_health_check *row = &c->table.rows[i];

    if (strncmp(row->verb, "withdraw:", 9) == 0 && rt->verb_set_have) {
        char key[128];

        snprintf(key, sizeof(key), "health.withdraw.%s", rt->verb_set);
        if (state_del(c, key) == 0) {
            rt->withdraw_active = 0;
        }
    }
    if (strcmp(row->excludes, "upstream") == 0) {
        if (state_del(c, "health.exempt.upstream") == 0) {
            rt->exempt_active = 0;
        }
    }
}

/* A previous life may have left render markers on the bus. Until the first
 * successful publish proves the socket answers, reconcile them to the seeded
 * values; afterwards the transition engine owns them. */
static void reconcile_renders(struct ctx *c)
{
    if (c->publish_ok) {
        return;
    }
    for (size_t i = 0; i < c->table.count; i++) {
        struct check_rt *rt = &c->rt[i];

        if (!rt->render_pending) {
            continue;
        }
        if (rt->value == V5_HV_DOWN) {
            fire_verb(c, i, 1);
        } else {
            clear_verb_renders(c, i);
        }
        rt->render_pending = 0;
    }
}

/* --- transitions ---------------------------------------------------------- */

static void ledger_transition(struct ctx *c, size_t i, enum v5_health_value oldv,
                              enum v5_health_value newv, unsigned long long now)
{
    const struct v5_health_check *row = &c->table.rows[i];
    struct check_rt *rt = &c->rt[i];
    struct v5_health_row_input in;
    char detail[192];
    char evidence[96];
    const char *from = v5_health_value_name(oldv);
    const char *to = v5_health_value_name(newv);
    long long offset;
    char written[512];

    /* Coalescing: the same transition for the same check inside the window
     * bumps the previous row's repeat counter instead of adding a row. */
    if (rt->last_row_have && strcmp(rt->last_from, from) == 0 && strcmp(rt->last_to, to) == 0 &&
        now - rt->last_row_ms <= row->coalesce_ms) {
        if (ledger_bump_repeat(c, rt) == 0) {
            return;
        }
        /* the splice is no longer safe (retention ran, say): fall through
         * and append; the rate limit still bounds the file */
    }

    if (!v5_health_rate_allow(&rt->rate, now, (unsigned)c->table.rate_rows_per_min)) {
        return; /* suppressed; the count reports on the next allowed row */
    }
    snprintf(detail, sizeof(detail), "value=%s->%s %s", from, to, rt->detail);
    if (rt->rate.suppressed > 0) {
        size_t len = strlen(detail);

        snprintf(detail + len, sizeof(detail) - len, " suppressed=%u", rt->rate.suppressed);
        rt->rate.suppressed = 0;
    }
    snprintf(evidence, sizeof(evidence), "health.json#%s", row->id);

    memset(&in, 0, sizeof(in));
    in.severity = v5_health_severity_for(row, newv);
    in.category = row->kind;
    in.component = row->id;
    in.duration_ms = now - rt->since_ms;
    in.evidence_ref = evidence;
    in.detail = detail;
    offset = ledger_append(c, &in, written, sizeof(written));
    if (offset >= 0) {
        size_t written_len = strlen(written);

        if (written_len > 0 && written[written_len - 1] == '\n') {
            written_len--; /* the newline is re-added by the splice */
        }
        if (written_len < sizeof(rt->last_line)) {
            memcpy(rt->last_line, written, written_len);
            rt->last_line[written_len] = '\0';
            rt->last_line_len = written_len;
            rt->last_row_have = 1;
        }
        snprintf(rt->last_from, sizeof(rt->last_from), "%s", from);
        snprintf(rt->last_to, sizeof(rt->last_to), "%s", to);
        rt->last_row_ms = now;
        rt->last_row_offset = (unsigned long long)offset;
        rt->last_repeat = 0;
    }
}

/* --- the evidence snapshot ---------------------------------------------- *
 *
 * A row that enters down at SEV1 or SEV2 is the plane saying the box is
 * broken somewhere. On 2026-11-23 that was all it said: the GUI's loop had
 * stopped, the row was right, and the reboot left behind the timeline without
 * the stacks - which kernel wait held which task, and in what order they
 * stopped (docs/investigations/wedge-2026-11-23.md). So the first serious
 * row of an incident takes one file of the box as it is: every task in an
 * uninterruptible wait with its stack, and the tail of the kernel ring
 * (snapshot.h). One per gap, only the newest few kept, beside the ledger;
 * taken before the row's verb runs, so it shows the box still broken. */
static void take_snapshot(struct ctx *c, size_t i, unsigned long long now)
{
    const struct v5_health_check *row = &c->table.rows[i];
    const struct check_rt *rt = &c->rt[i];
    const char *sev = v5_health_severity_for(row, V5_HV_DOWN);
    struct v5_health_row_input in;
    char header[320];
    char detail[160];
    long long bytes;

    if (strncmp(sev, "SEV", 3) != 0 || sev[3] < '1' || sev[3] > '3' || sev[4] != '\0') {
        return;
    }
    if (!v5_snapshot_due(sev[3] - '0', now, c->have_snapshot, c->last_snapshot_ms)) {
        return;
    }
    snprintf(header, sizeof header, "check=%s sev=%s detail=%s\n", row->id, sev, rt->detail);
    bytes = v5_snapshot_write(c->opt.incident_file, "/proc", c->opt.kernel_ring, header, now);
    c->have_snapshot = 1;
    c->last_snapshot_ms = now;

    memset(&in, 0, sizeof in);
    in.severity = "SEV3";
    in.category = "snapshot";
    in.component = row->id;
    in.evidence_ref = "incidents.tsv.snapshot";
    snprintf(detail, sizeof detail, "snapshot %s: %lld bytes",
             bytes > 0 ? "written" : "not written", bytes);
    in.detail = detail;
    (void)ledger_append(c, &in, NULL, 0);
}

static void commit(struct ctx *c, size_t i, enum v5_health_value newv, unsigned long long now)
{
    struct check_rt *rt = &c->rt[i];
    enum v5_health_value oldv = rt->value;

    if (oldv != newv) {
        /* A first real value after an unknown start is the plane assembling
         * (a late producer, a sibling that finally spawned), not an
         * incident: it settles silently. Landing straight in down is real
         * and is recorded. */
        int silent = !rt->ever_real && oldv == V5_HV_UNKNOWN && newv != V5_HV_DOWN;
        if (!silent) {
            ledger_transition(c, i, oldv, newv, now);
            if (newv == V5_HV_DOWN && oldv != V5_HV_DOWN) {
                take_snapshot(c, i, now);
            }
        }
    }
    if (newv == V5_HV_OK || newv == V5_HV_DEGRADED) {
        rt->ever_real = 1;
    }
    if (newv == V5_HV_DOWN && oldv != V5_HV_DOWN) {
        fire_verb(c, i, 0);
    } else if (newv != V5_HV_DOWN && oldv == V5_HV_DOWN) {
        clear_verb_renders(c, i);
    }
    rt->value = newv;
    rt->since_ms = now;
    rt->has_pending = 0;
}

/* The dwell machine (rule 7): a transition is recorded only after the new
 * value has held for dwell_ms; anything shorter is a bounce, not a row. */
static void evaluate_row(struct ctx *c, size_t i, unsigned long long now)
{
    struct check_rt *rt = &c->rt[i];
    const struct v5_health_check *row = &c->table.rows[i];
    /* The assembly window is the row's own dwell, counted from the plane's
     * start (2026-11-18: it used to be unbounded, which turned a restart during
     * an already-failing producer into a permanent, unrecorded unknown). */
    int assembling = c->started_ms != 0 && now - c->started_ms < row->dwell_ms;
    enum v5_health_value v =
        v5_health_mask_assembly(observe(c, i, now), rt->ever_real, assembling);

    if (!c->seeded) {
        /* rule 10: a start seeds; it does not announce. */
        rt->value = v;
        rt->since_ms = now;
        if (v == V5_HV_OK || v == V5_HV_DEGRADED) {
            rt->ever_real = 1;
        }
        return;
    }
    if (v == rt->value) {
        rt->has_pending = 0;
        return;
    }
    if (!rt->has_pending || rt->pending != v) {
        rt->pending = v;
        rt->pending_since_ms = now;
        rt->has_pending = 1;
    }
    if (now - rt->pending_since_ms >= row->dwell_ms) {
        commit(c, i, v, now);
    }
}

/* --- the ledger's intake --------------------------------------------------
 *
 * The ledger is the one file an unattended box is read from, and until
 * 2026-12-05 it never heard of a daemon's crash, a kernel panic or an
 * unclean boot: each component that saw one wrote it in its own window. They
 * leave a row at the intake instead, and the judge reads it here - at its
 * start (what a boot left before it) and once a cycle while it runs.
 *
 * The file is claimed by a rename and then read, so a producer appending
 * meanwhile starts a new file and no row is read twice. A producer that
 * opened the file before the rename and wrote after the read loses that one
 * line; its open and its write are adjacent, and the window is the read. */

static struct intake_source *intake_source_for(struct ctx *c, const char *component)
{
    for (unsigned i = 0; i < c->intake_n; i++) {
        if (strcmp(c->intake[i].component, component) == 0) {
            return &c->intake[i];
        }
    }
    if (c->intake_n >= INTAKE_SOURCES_MAX || strlen(component) >= sizeof(c->intake[0].component)) {
        return NULL;
    }
    memset(&c->intake[c->intake_n], 0, sizeof(c->intake[c->intake_n]));
    snprintf(c->intake[c->intake_n].component, sizeof(c->intake[0].component), "%s", component);
    return &c->intake[c->intake_n++];
}

/* What one claimed file holds, to the ledger. A line that is not a row is
 * not swallowed in silence: the count is one row of its own. So is a file
 * larger than one read - what did not fit is gone with the file, because a
 * file nothing can drain would hold every row after it. */
static void intake_ingest(struct ctx *c, char *body, size_t len, unsigned long long now)
{
    struct v5_health_row_input in;
    char *p = body;
    char *end = body + len;
    unsigned not_rows = 0;
    unsigned long long max_per_min = c->table.rate_rows_per_min > 0 ? c->table.rate_rows_per_min
                                                                    : INTAKE_ROWS_PER_MIN;

    while (p < end) {
        struct v5_health_intake_row row;
        struct intake_source *src;
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl != NULL ? (size_t)(nl - p) : (size_t)(end - p);
        char detail[192];
        size_t used;

        used = line_len + (nl != NULL ? 1 : 0);
        p[line_len] = '\0';
        if (p[0] == '\0') {
            p += used;
            continue;
        }
        if (v5_health_intake_parse(p, &row) != 0 || (src = intake_source_for(c, row.component)) == NULL) {
            not_rows++;
            p += used;
            continue;
        }
        /* Each component has the rate a check has; what the rate holds back
         * is said on the next row it lets through. */
        if (!v5_health_rate_allow(&src->rate, now, (unsigned)max_per_min)) {
            p += used;
            continue;
        }
        snprintf(detail, sizeof(detail), "%s", row.detail);
        if (src->rate.suppressed > 0) {
            size_t at = strlen(detail);

            snprintf(detail + at, sizeof(detail) - at, " suppressed=%u", src->rate.suppressed);
            src->rate.suppressed = 0;
        }
        memset(&in, 0, sizeof(in));
        in.severity = row.severity;
        in.category = row.category;
        in.component = row.component;
        in.duration_ms = row.duration_ms;
        in.evidence_ref = row.evidence_ref;
        in.detail = detail;
        (void)ledger_append(c, &in, NULL, 0);
        p += used;
    }
    if (not_rows > 0) {
        char detail[96];

        memset(&in, 0, sizeof(in));
        in.severity = "SEV3";
        in.category = "system";
        in.component = "intake";
        in.evidence_ref = "incidents.intake";
        snprintf(detail, sizeof(detail), "%u lines at the intake were not rows", not_rows);
        in.detail = detail;
        (void)ledger_append(c, &in, NULL, 0);
    }
}

static void intake_file(struct ctx *c, const char *path, unsigned long long now)
{
    struct stat st;
    char *body;
    size_t len = 0;
    int fd;

    if (stat(path, &st) != 0 || st.st_size <= 0) {
        (void)unlink(path);
        return;
    }
    body = malloc(INTAKE_READ_CAP);
    fd = body != NULL ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) {
        free(body);
        return; /* left where it is: the next cycle tries again */
    }
    for (;;) {
        ssize_t n = read(fd, body + len, INTAKE_READ_CAP - len - 1);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
        if (len + 1 >= INTAKE_READ_CAP) {
            break;
        }
    }
    /* Read to the end before the file goes: that is the whole window a
     * producer that opened before the rename still has. */
    body[len] = '\0';
    if ((unsigned long long)st.st_size > len) {
        /* Larger than one read: whole lines only - a cut line is no row. */
        while (len > 0 && body[len - 1] != '\n') {
            len--;
        }
    }
    intake_ingest(c, body, len, now);
    if ((unsigned long long)st.st_size > len) {
        struct v5_health_row_input in;
        char detail[96];

        memset(&in, 0, sizeof(in));
        in.severity = "SEV3";
        in.category = "system";
        in.component = "intake";
        in.evidence_ref = "incidents.intake";
        snprintf(detail, sizeof(detail), "the intake was %llu B, past one read of %llu: the rest is lost",
                 (unsigned long long)st.st_size, INTAKE_READ_CAP - 1);
        in.detail = detail;
        (void)ledger_append(c, &in, NULL, 0);
    }
    (void)close(fd);
    free(body);
    (void)unlink(path);
}

static void intake_drain(struct ctx *c, unsigned long long now)
{
    char reading[512];
    struct stat st;

    if (c->opt.intake == NULL || c->opt.intake[0] == '\0') {
        return;
    }
    if (snprintf(reading, sizeof(reading), "%s.reading", c->opt.intake) >= (int)sizeof(reading)) {
        return;
    }
    /* A judge that died between its rename and its read left the claimed
     * file behind: that one first, it holds the older rows. */
    if (stat(reading, &st) == 0) {
        intake_file(c, reading, now);
    }
    if (stat(c->opt.intake, &st) != 0 || st.st_size == 0) {
        return;
    }
    if (rename(c->opt.intake, reading) != 0) {
        return;
    }
    intake_file(c, reading, now);
}

/* --- retention (rule 7, R1.3) -------------------------------------------- */

static void retention_pass(struct ctx *c)
{
    char *body;
    char *kept;
    size_t len;
    long long now_epoch = (long long)(lg_now_ms() / 1000ULL);
    int sane = v5_health_clock_sane(now_epoch);
    size_t kept_len = 0;
    int dropped = 0;

    c->next_retention_ms = lg_mono_ms() + 3600ULL * 1000ULL;
    if (c->opt.incident_file == NULL || c->opt.incident_file[0] == '\0') {
        return;
    }
    if (ledger_size(c->opt.incident_file) == 0) {
        return;
    }
    /* Rotation is the bound that holds even without a wall clock; the
     * severity bands need a sane clock, and a board that boots at the epoch
     * has none (that is why rows carry boot_id and uptime_ms). */
    if (ledger_size(c->opt.incident_file) > LEDGER_ROTATE_BYTES) {
        char old[512];

        snprintf(old, sizeof(old), "%s.1", c->opt.incident_file);
        (void)unlink(old);
        if (rename(c->opt.incident_file, old) == 0) {
            ledger_forget_rows(c);
        }
        return;
    }
    if (!sane) {
        return;
    }
    body = malloc(LEDGER_READ_CAP);
    kept = malloc(LEDGER_READ_CAP);
    if (body == NULL || kept == NULL) {
        free(body);
        free(kept);
        return;
    }
    if (lg_read_file(c->opt.incident_file, body, LEDGER_READ_CAP, &len) != 0) {
        free(body);
        free(kept);
        return;
    }
    {
        char *p = body;
        char *end = body + len;

        while (p < end) {
            char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t line_len = nl != NULL ? (size_t)(nl - p) + 1 : (size_t)(end - p);
            /* parse a copy: strtok_r would destroy the tabs of a row that
             * is then copied to the kept buffer verbatim */
            char linebuf[512];
            size_t cpy = line_len < sizeof(linebuf) ? line_len : sizeof(linebuf) - 1;
            char *fields[10];
            int n = 0;
            char *tok;
            char *tabsave = NULL;
            long long ts_epoch;
            int band;
            int drop = 0;

            memcpy(linebuf, p, cpy);
            linebuf[cpy] = '\0';
            if (linebuf[0] != '#') {
                for (tok = strtok_r(linebuf, "\t", &tabsave); tok != NULL && n < 10;
                     tok = strtok_r(NULL, "\t", &tabsave)) {
                    fields[n++] = tok;
                }
                ts_epoch = n > 0 ? v5_health_ts_epoch(fields[0]) : -1;
                band = n > 3 ? v5_health_retention_days(fields[3]) : 7;
                if (n >= 5 && ts_epoch > 0 && now_epoch - ts_epoch > (long long)band * 86400LL) {
                    drop = 1;
                }
            }
            if (drop) {
                dropped++;
            } else if (kept_len + line_len <= LEDGER_READ_CAP) {
                memcpy(kept + kept_len, p, line_len);
                kept_len += line_len;
            }
            p += line_len;
        }
    }
    if (dropped > 0 && kept_len > 0) {
        char tmp[512];
        int fd;

        snprintf(tmp, sizeof(tmp), "%s.new", c->opt.incident_file);
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
        if (fd >= 0) {
            if (lg_write_all(fd, kept, kept_len) == 0 && rename(tmp, c->opt.incident_file) == 0) {
                ledger_forget_rows(c);
            } else {
                (void)unlink(tmp);
            }
            (void)close(fd);
        }
    }
    free(body);
    free(kept);
}

static int retention_audit(struct ctx *c)
{
    char *body;
    size_t len;
    long long now_epoch = (long long)(lg_now_ms() / 1000ULL);
    int sane = v5_health_clock_sane(now_epoch);
    long long oldest[3] = {-1, -1, -1};
    unsigned long long rows[3] = {0, 0, 0};
    unsigned long long bytes[3] = {0, 0, 0};
    static const char *const tiers[] = {"SEV1", "SEV2", "SEV3"};
    int verdict = 0;

    if (c->opt.incident_file == NULL || ledger_size(c->opt.incident_file) == 0) {
        printf("retention_audit: no ledger at %s\n",
               c->opt.incident_file != NULL ? c->opt.incident_file : "-");
        return 0;
    }
    body = malloc(LEDGER_READ_CAP);
    if (body == NULL) {
        return 1;
    }
    if (lg_read_file(c->opt.incident_file, body, LEDGER_READ_CAP, &len) != 0) {
        free(body);
        return 1;
    }
    {
        char *p = body;
        char *end = body + len;

        while (p < end) {
            char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t line_len = nl != NULL ? (size_t)(nl - p) + 1 : (size_t)(end - p);
            char save = p[line_len - 1];
            char *fields[10];
            int n = 0;
            char *tok;
            char *tabsave = NULL;
            int tier = -1;
            long long ts_epoch;

            p[line_len - 1] = '\0';
            for (tok = strtok_r(p, "\t", &tabsave); tok != NULL && n < 10;
                 tok = strtok_r(NULL, "\t", &tabsave)) {
                fields[n++] = tok;
            }
            for (int t = 0; t < 3; t++) {
                if (n > 3 && strcmp(fields[3], tiers[t]) == 0) {
                    tier = t;
                }
            }
            if (tier >= 0) {
                rows[tier]++;
                bytes[tier] += (unsigned long long)line_len;
                ts_epoch = v5_health_ts_epoch(fields[0]);
                if (ts_epoch > 0 && (oldest[tier] < 0 || ts_epoch < oldest[tier])) {
                    oldest[tier] = ts_epoch;
                }
            }
            p[line_len - 1] = save;
            p += line_len;
        }
    }
    printf("tier\trows\tbytes\toldest_age_days\tband_days\tverdict\n");
    for (int t = 0; t < 3; t++) {
        int band = v5_health_retention_days(tiers[t]);

        if (rows[t] == 0) {
            printf("%s\t0\t0\t-\t%d\tPASS\n", tiers[t], band);
            continue;
        }
        if (!sane || oldest[t] < 0) {
            printf("%s\t%llu\t%llu\t-\t%d\tUNKNOWN\n", tiers[t], rows[t], bytes[t], band);
            continue;
        }
        {
            long long age_days = (now_epoch - oldest[t]) / 86400;
            const char *verdict_s = age_days > band ? "FAIL" : "PASS";

            if (age_days > band) {
                verdict = 1;
            }
            printf("%s\t%llu\t%llu\t%lld\t%d\t%s\n", tiers[t], rows[t], bytes[t], age_days, band,
                   verdict_s);
        }
    }
    if (!sane) {
        printf("clock\tunsynced\tage bands undecidable; rows and bytes are the measurable bound\n");
    }
    free(body);
    return verdict;
}

/* --- fold, render, publish ----------------------------------------------- */

static enum v5_health_value fold_overall(const struct ctx *c, unsigned counts[4])
{
    enum v5_health_value overall = V5_HV_OK;

    counts[0] = counts[1] = counts[2] = counts[3] = 0;
    for (size_t i = 0; i < c->table.count; i++) {
        int level3 = strcmp(c->table.rows[i].level, "L3") == 0;

        counts[c->rt[i].value]++;
        overall = v5_health_value_worst(
            overall, v5_health_overall_contribution(c->rt[i].value, level3));
    }
    return overall;
}

static void build_health_json(struct ctx *c, struct lg_buf *outbuf,
                              enum v5_health_value overall, const unsigned counts[4])
{
    char stamp[32];
    unsigned long long up = uptime_ms();

    lg_iso8601(stamp, sizeof(stamp));
    (void)lg_buf_putf(outbuf,
                      "{\"schema\":\"%s\",\"ts\":\"%s\",\"ts_ms\":%llu,\"boot_id\":\"%s\","
                      "\"uptime_ms\":%llu,\"overall\":\"%s\",\"cycle\":%llu,"
                      "\"counts\":{\"ok\":%u,\"degraded\":%u,\"down\":%u,\"unknown\":%u},"
                      "\"registry\":{\"path\":\"%s\",\"checks\":%zu},"
                      "\"state\":{\"valid\":%s,\"generation\":%llu,\"age_ms\":%llu,"
                      "\"parses\":%llu},"
                      "\"roster\":{\"scans\":%llu},"
                      "\"checks\":{",
                      HEALTH_SCHEMA, stamp, lg_now_ms(), c->boot_short, up,
                      v5_health_value_name(overall), c->cycles, counts[V5_HV_OK],
                      counts[V5_HV_DEGRADED], counts[V5_HV_DOWN], counts[V5_HV_UNKNOWN],
                      c->opt.checks_path, c->table.count, c->snapshot_valid ? "true" : "false",
                      c->state_generation, snapshot_age_published_ms(c),
                      c->snapshot_parses, c->roster_scans);
    for (size_t i = 0; i < c->table.count; i++) {
        const struct v5_health_check *row = &c->table.rows[i];
        struct check_rt *rt = &c->rt[i];
        char budget[128];
        char detail[160];

        if (i > 0) {
            (void)lg_buf_putc(outbuf, ',');
        }
        v5_health_budget_json(&rt->budget, budget, sizeof(budget));
        snprintf(detail, sizeof(detail), "%s", rt->detail);
        for (char *p = detail; *p != '\0'; p++) {
            if (*p == '"' || (unsigned char)*p < 0x20) {
                *p = ' ';
            }
        }
        (void)lg_buf_put_json_string(outbuf, row->id);
        (void)lg_buf_putf(outbuf,
                          ":{\"kind\":\"%s\",\"level\":\"%s\",\"value\":\"%s\","
                          "\"since_ms\":%llu,\"sev\":\"%s\",\"verb\":\"%s\","
                          "\"verb_exhausted\":%s,\"budget\":%s,\"detail\":\"%s\"}",
                          row->kind, row->level, v5_health_value_name(rt->value), rt->since_ms,
                          row->sev, row->verb, rt->verb_exhausted ? "true" : "false", budget,
                          detail);
    }
    /* one brace closes "checks", the second closes the document */
    (void)lg_buf_puts(outbuf, "}}\n");
}

static void publish_facts(struct ctx *c, enum v5_health_value overall, const unsigned counts[4])
{
    static char keybuf[V5_HEALTH_MAX_CHECKS + 12][96];
    static char valbuf[V5_HEALTH_MAX_CHECKS + 12][32];
    const char *keys[V5_HEALTH_MAX_CHECKS + 12];
    const char *values[V5_HEALTH_MAX_CHECKS + 12];
    size_t n = 0;
    unsigned exhausted = 0;

    snprintf(keybuf[n], sizeof(keybuf[n]), "health.overall");
    snprintf(valbuf[n], sizeof(valbuf[n]), "%s", v5_health_value_name(overall));
    keys[n] = keybuf[n];
    values[n] = valbuf[n];
    n++;
    snprintf(keybuf[n], sizeof(keybuf[n]), "health.count.ok");
    snprintf(valbuf[n], sizeof(valbuf[n]), "%u", counts[V5_HV_OK]);
    keys[n] = keybuf[n];
    values[n] = valbuf[n];
    n++;
    snprintf(keybuf[n], sizeof(keybuf[n]), "health.count.degraded");
    snprintf(valbuf[n], sizeof(valbuf[n]), "%u", counts[V5_HV_DEGRADED]);
    keys[n] = keybuf[n];
    values[n] = valbuf[n];
    n++;
    snprintf(keybuf[n], sizeof(keybuf[n]), "health.count.down");
    snprintf(valbuf[n], sizeof(valbuf[n]), "%u", counts[V5_HV_DOWN]);
    keys[n] = keybuf[n];
    values[n] = valbuf[n];
    n++;
    snprintf(keybuf[n], sizeof(keybuf[n]), "health.count.unknown");
    snprintf(valbuf[n], sizeof(valbuf[n]), "%u", counts[V5_HV_UNKNOWN]);
    keys[n] = keybuf[n];
    values[n] = valbuf[n];
    n++;
    snprintf(keybuf[n], sizeof(keybuf[n]), "health.state_age_ms");
    /* whole seconds (ADR-0033): 0 while the plane answers, 3600000 when it
     * does not - a value that moved every push kept the bus dirty forever */
    snprintf(valbuf[n], sizeof(valbuf[n]), "%llu", snapshot_age_published_ms(c));
    keys[n] = keybuf[n];
    values[n] = valbuf[n];
    n++;
    /* No health.state_generation on the bus: the fact would publish the
     * generation of the parsed snapshot, every change of it would bump the
     * live generation ahead of what it describes, and the gate would never
     * go quiet. health.json's state.generation carries the number. */
    for (size_t i = 0; i < c->table.count && n + 3 < V5_HEALTH_MAX_CHECKS + 12; i++) {
        struct check_rt *rt = &c->rt[i];

        if (rt->is_data_free) {
            /* storage-budget.md names these two keys as the client-facing
             * free-space facts; the data.free row is their one producer. */
            snprintf(keybuf[n], sizeof(keybuf[n]), "health.disk");
            snprintf(valbuf[n], sizeof(valbuf[n]), "%s", rt->value == V5_HV_OK ? "ok" : "low");
            keys[n] = keybuf[n];
            values[n] = valbuf[n];
            n++;
            snprintf(keybuf[n], sizeof(keybuf[n]), "health.free_bytes");
            snprintf(valbuf[n], sizeof(valbuf[n]), "%llu", rt->observed_aux);
            keys[n] = keybuf[n];
            values[n] = valbuf[n];
            n++;
        }
        snprintf(keybuf[n], sizeof(keybuf[n]), "health.check.%s", c->table.rows[i].id);
        snprintf(valbuf[n], sizeof(valbuf[n]), "%s", v5_health_value_name(rt->value));
        keys[n] = keybuf[n];
        values[n] = valbuf[n];
        n++;
        if (rt->verb_exhausted) {
            exhausted++;
        }
    }
    snprintf(keybuf[n], sizeof(keybuf[n]), "health.verb_exhausted");
    snprintf(valbuf[n], sizeof(valbuf[n]), "%u", exhausted);
    keys[n] = keybuf[n];
    values[n] = valbuf[n];
    n++;
    if (lg_state_push_many(c->opt.state_socket, keys, values, n, 300) == 0) {
        c->publish_ok = 1;
    }
}

/* --- setup ---------------------------------------------------------------- */

/* bounded copy: a registry argument that does not fit its runtime field is
 * a malformed row, refused like the parser refuses a bad column */
static int copy_bounded(char *dst, size_t dstsz, const char *src)
{
    size_t len = strlen(src);

    if (len + 1 > dstsz) {
        return -1;
    }
    memcpy(dst, src, len + 1);
    return 0;
}

static int preparse_row(struct ctx *c, size_t i)
{
    struct check_rt *rt = &c->rt[i];
    const struct v5_health_check *row = &c->table.rows[i];
    const char *o = row->observe;

    memset(rt, 0, sizeof(*rt));
    rt->value = V5_HV_UNKNOWN;
    rt->proc_slot = -1;
    if (strncmp(o, "fact:", 5) == 0) {
        rt->kind = OB_FACT;
        if (copy_bounded(rt->ob_arg1, sizeof(rt->ob_arg1), o + 5) != 0) {
            return -1;
        }
    } else if (strncmp(o, "proc:", 5) == 0) {
        rt->kind = OB_PROC;
        if (copy_bounded(rt->ob_arg1, sizeof(rt->ob_arg1), o + 5) != 0) {
            return -1;
        }
    } else if (strncmp(o, "argv0:", 6) == 0) {
        rt->kind = OB_ARGV0;
        if (copy_bounded(rt->ob_arg1, sizeof(rt->ob_arg1), o + 6) != 0) {
            return -1;
        }
    } else if (strncmp(o, "statvfs:", 8) == 0) {
        rt->kind = OB_STATVFS;
        if (copy_bounded(rt->ob_arg1, sizeof(rt->ob_arg1), o + 8) != 0) {
            return -1;
        }
    } else if (strncmp(o, "age:", 4) == 0) {
        rt->kind = OB_AGE;
        if (copy_bounded(rt->ob_arg1, sizeof(rt->ob_arg1), o + 4) != 0) {
            return -1;
        }
    } else if (strncmp(o, "delta:", 6) == 0) {
        /* delta:<rx_fact>:<tx_fact>:<window_ms> - a pair, because offered
         * traffic with no return is down while an idle path is unknown */
        char arg[160];
        char window[32];
        char *c2;
        char *c1;

        rt->kind = OB_DELTA;
        if (copy_bounded(arg, sizeof(arg), o + 6) != 0) {
            return -1;
        }
        c2 = strrchr(arg, ':');
        if (c2 == NULL) {
            return -1;
        }
        *c2 = '\0';
        snprintf(window, sizeof(window), "%s", c2 + 1);
        if (lg_parse_u64(window, &rt->ob_arg3) != 0 || rt->ob_arg3 == 0) {
            return -1;
        }
        c1 = strrchr(arg, ':');
        if (c1 == NULL) {
            return -1;
        }
        *c1 = '\0';
        if (copy_bounded(rt->ob_arg1, sizeof(rt->ob_arg1), arg) != 0 ||
            copy_bounded(rt->ob_arg2, sizeof(rt->ob_arg2), c1 + 1) != 0) {
            return -1;
        }
    } else if (strncmp(o, "stats:", 6) == 0) {
        /* Closed set: only the fields v5state publishes at the top level. */
        rt->kind = OB_STATS;
        if (copy_bounded(rt->ob_arg1, sizeof(rt->ob_arg1), o + 6) != 0 ||
            strcmp(rt->ob_arg1, "rejected") != 0) {
            return -1;
        }
    } else if (strncmp(o, "event:", 6) == 0) {
        rt->kind = OB_EVENT;
        if (copy_bounded(rt->ob_arg1, sizeof(rt->ob_arg1), o + 6) != 0) {
            return -1;
        }
    } else {
        return -1;
    }
    if (strncmp(row->expect, "lt:", 3) == 0) {
        if (lg_parse_u64(row->expect + 3, &rt->expect_bound) != 0) {
            return -1;
        }
    }
    if (strncmp(row->verb, "restart:", 8) == 0) {
        if (copy_bounded(rt->verb_set, sizeof(rt->verb_set), row->verb + 8) != 0) {
            return -1;
        }
        rt->verb_set_have = 1;
    } else if (strncmp(row->verb, "withdraw:", 9) == 0) {
        if (copy_bounded(rt->verb_set, sizeof(rt->verb_set), row->verb + 9) != 0) {
            return -1;
        }
        rt->verb_set_have = 1;
    }
    v5_health_budget_init(&rt->budget, row->verb_budget_max, row->verb_budget_window_s,
                          lg_mono_ms());
    rt->is_data_free = strcmp(row->id, "data.free") == 0;
    return 0;
}

static int load_table(struct ctx *c)
{
    char *body;
    char err[160];

    body = malloc(STATE_READ_CAP);
    if (body == NULL) {
        fprintf(stderr, "v5health: out of memory\n");
        return -1;
    }
    if (lg_read_file(c->opt.checks_path, body, STATE_READ_CAP, NULL) != 0) {
        fprintf(stderr, "v5health: cannot read %s\n", c->opt.checks_path);
        free(body);
        return -1;
    }
    if (v5_health_table_parse(&c->table, body, err, sizeof(err)) != 0) {
        fprintf(stderr, "v5health: %s: %s\n", c->opt.checks_path, err);
        free(body);
        return -1;
    }
    free(body);
    for (size_t i = 0; i < c->table.count; i++) {
        if (preparse_row(c, i) != 0) {
            fprintf(stderr, "v5health: row %s: malformed observe/expect\n",
                    c->table.rows[i].id);
            return -1;
        }
    }
    return 0;
}

/* --- main ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    struct ctx c;
    struct sigaction sa;

    memset(&c, 0, sizeof(c));
    c.opt.checks_path = "/etc/v5/health/checks.tsv";
    c.opt.state_dir = "/run/v5";
    c.opt.state_socket = "/run/v5/state.sock";
    c.opt.super_socket = "/run/v5/super.sock";
    c.opt.services_dir = "/etc/v5/services";
    c.opt.health_file = "/run/v5/health.json";
    c.opt.incident_file = "/run/v5/incidents.tsv";
    c.opt.tick_ms = 250;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--checks") == 0 && i + 1 < argc) {
            c.opt.checks_path = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            c.opt.state_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            c.opt.state_socket = argv[++i];
        } else if (strcmp(argv[i], "--super-socket") == 0 && i + 1 < argc) {
            c.opt.super_socket = argv[++i];
        } else if (strcmp(argv[i], "--services-dir") == 0 && i + 1 < argc) {
            c.opt.services_dir = argv[++i];
        } else if (strcmp(argv[i], "--health-file") == 0 && i + 1 < argc) {
            c.opt.health_file = argv[++i];
        } else if (strcmp(argv[i], "--incident-file") == 0 && i + 1 < argc) {
            c.opt.incident_file = argv[++i];
        } else if (strcmp(argv[i], "--kernel-ring") == 0 && i + 1 < argc) {
            c.opt.kernel_ring = argv[++i];
        } else if (strcmp(argv[i], "--intake") == 0 && i + 1 < argc) {
            c.opt.intake = argv[++i];
        } else if (strcmp(argv[i], "--tick-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &c.opt.tick_ms) != 0 || c.opt.tick_ms < 100) {
                fprintf(stderr, "v5health: invalid --tick-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--once") == 0) {
            c.opt.once = 1;
        } else if (strcmp(argv[i], "--no-restart") == 0) {
            c.opt.no_restart = 1;
        } else if (strcmp(argv[i], "--retention-audit") == 0) {
            c.opt.retention_audit = 1;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            c.opt.verbose = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("v5health 0.4.0 (health plane, ADR-0018; the ledger's intake)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5health: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (load_table(&c) != 0) {
        return 1;
    }
    if (c.opt.retention_audit) {
        return retention_audit(&c);
    }
    read_boot_id(&c);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &sa, NULL);
    lg_buf_init(&c.last_written);

    /* Seed (rule 10): evaluate every check once, take the values, write one
     * plane.started row, and mark the render markers for reconciliation - a
     * start may inherit a fault, and it renders it, but it never restarts
     * anything: only a committed transition spends a verb. */
    {
        unsigned long long now = lg_mono_ms();
        struct v5_health_row_input in;
        char detail[96];

        snapshot_refresh(&c);
        roster_refresh(&c);
        /* A running plane assembles for one dwell per row; a one-shot query
         * (--once) has no assembly to hide behind and reports the truth. */
        c.started_ms = c.opt.once ? 0 : now;
        for (size_t i = 0; i < c.table.count; i++) {
            evaluate_row(&c, i, now);
            /* A row that is still assembling is sampled at the plane's tick:
             * the facts it reads were published before this plane existed, and
             * a cadence-quantised first look charges a whole cadence for
             * arriving a second late (v5_health_sample_gap_ms). */
            c.next_due[i] = now + v5_health_sample_gap_ms(c.rt[i].ever_real, c.started_ms, now,
                                                          c.table.rows[i].cadence_ms,
                                                          c.table.rows[i].dwell_ms);
            c.rt[i].render_pending = c.rt[i].verb_set_have ||
                                     strcmp(c.table.rows[i].excludes, "upstream") == 0;
        }
        c.seeded = 1;
        memset(&in, 0, sizeof(in));
        in.severity = "SEV3";
        in.category = "system";
        in.component = "v5health";
        in.evidence_ref = "state.json";
        snprintf(detail, sizeof(detail), "plane.started seeded=%zu registry=%s", c.table.count,
                 c.opt.checks_path);
        in.detail = detail;
        (void)ledger_append(&c, &in, NULL, 0);
        /* What a boot left at the intake before the judge started: a panic,
         * an unclean boot. Then the ledger's own housekeeping. */
        intake_drain(&c, now);
        retention_pass(&c);
    }

    while (!stop_requested) {
        unsigned long long now = lg_mono_ms();
        unsigned counts[4];
        enum v5_health_value overall;
        struct lg_buf current;

        snapshot_refresh(&c);
        roster_refresh(&c);
        intake_drain(&c, now);
        for (size_t i = 0; i < c.table.count; i++) {
            if (c.table.rows[i].cadence_ms == 0) {
                continue; /* event-declared; no listener in this build */
            }
            if (now >= c.next_due[i]) {
                evaluate_row(&c, i, now);
                c.next_due[i] = now + v5_health_sample_gap_ms(c.rt[i].ever_real, c.started_ms,
                                                              now, c.table.rows[i].cadence_ms,
                                                              c.table.rows[i].dwell_ms);
            }
            /* A pending dwell re-evaluates when it expires, or the committed
             * value lands a whole cadence late - past the max_detect_ms the
             * row promises. */
            if (c.rt[i].has_pending) {
                unsigned long long due = c.rt[i].pending_since_ms + c.table.rows[i].dwell_ms;

                if (due < c.next_due[i]) {
                    c.next_due[i] = due;
                }
            }
            /* a verb budget window that has elapsed un-exhausts the verb */
            if (c.rt[i].verb_exhausted &&
                now - c.rt[i].budget.window_start_ms >=
                    (unsigned long long)c.rt[i].budget.window_s * 1000ULL) {
                c.rt[i].verb_exhausted = 0;
            }
        }
        reconcile_renders(&c);
        c.cycles++;
        overall = fold_overall(&c, counts);

        lg_buf_init(&current);
        build_health_json(&c, &current, overall, counts);
        if (strcmp(lg_buf_cstr(&c.last_written), lg_buf_cstr(&current)) != 0 ||
            now - c.last_write_ms >= 5000) {
            (void)lg_atomic_write_path(c.opt.health_file, lg_buf_cstr(&current), current.len);
            lg_buf_free(&c.last_written);
            c.last_written = current;
            lg_buf_init(&current);
            c.last_write_ms = now;
        }
        lg_buf_free(&current);

        if (now >= c.last_publish_ms + PUBLISH_PERIOD_MS) {
            publish_facts(&c, overall, counts);
            c.last_publish_ms = now;
        }
        if (c.opt.once) {
            printf("%s", lg_buf_cstr(&c.last_written));
            lg_buf_free(&c.last_written);
            return overall == V5_HV_DOWN ? 1 : 0;
        }
        if (now >= c.next_retention_ms) {
            retention_pass(&c);
        }
        {
            unsigned long long deadline = now + c.opt.tick_ms;
            unsigned long long earliest = deadline;

            for (size_t i = 0; i < c.table.count; i++) {
                if (c.table.rows[i].cadence_ms == 0) {
                    continue;
                }
                if (c.next_due[i] < earliest) {
                    earliest = c.next_due[i];
                }
            }
            if (earliest < deadline) {
                deadline = earliest;
            }
            while (!stop_requested) {
                unsigned long long t = lg_mono_ms();

                if (t >= deadline) {
                    break;
                }
                (void)poll(NULL, 0, (int)(deadline - t));
            }
        }
    }
    lg_buf_free(&c.last_written);
    if (c.state_root != NULL) {
        lg_json_free(c.state_root);
    }
    return 0;
}
