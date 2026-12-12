/* v5health - pure judgment: the four values, the registry parser, and the
 * ledger/rate/retention decisions (ADR-0018). No I/O here; the daemon owns
 * the sockets, the files and the schedule, and everything in this file is
 * unit-tested on the host. */
#define _GNU_SOURCE
#include "v5health.h"
#include "lg_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *v5_health_value_name(enum v5_health_value v)
{
    switch (v) {
    case V5_HV_DEGRADED: return "degraded";
    case V5_HV_DOWN: return "down";
    case V5_HV_UNKNOWN: return "unknown";
    case V5_HV_OK:
    default: return "ok";
    }
}

enum v5_health_value v5_health_value_from_name(const char *name)
{
    if (name == NULL) {
        return V5_HV_UNKNOWN;
    }
    if (strcmp(name, "ok") == 0) {
        return V5_HV_OK;
    }
    if (strcmp(name, "degraded") == 0) {
        return V5_HV_DEGRADED;
    }
    if (strcmp(name, "down") == 0) {
        return V5_HV_DOWN;
    }
    return V5_HV_UNKNOWN;
}

/* The fold is fixed (ADR-0018 rule 3): down beats degraded beats unknown
 * beats ok - one unknown check can neither redden nor green the box. */
enum v5_health_value v5_health_value_worst(enum v5_health_value a, enum v5_health_value b)
{
    if (a == V5_HV_DOWN || b == V5_HV_DOWN) {
        return V5_HV_DOWN;
    }
    if (a == V5_HV_DEGRADED || b == V5_HV_DEGRADED) {
        return V5_HV_DEGRADED;
    }
    if (a == V5_HV_UNKNOWN || b == V5_HV_UNKNOWN) {
        return V5_HV_UNKNOWN;
    }
    return V5_HV_OK;
}

/* ADR-0018 amendment 2026-11-21 (audit A15). The fold above is the value
 * lattice; the top signal uses this to decide what a row contributes. An L3
 * "unknown" is the plane saying "nothing was asked" - it must not hold a
 * healthy box at unknown for ever (bearer.path on an idle standby bearer did
 * exactly that: device 2026-11-21, 34 ok / 0 down / 1 unknown). Down and
 * degraded still count at every level; so does an L1/L2 unknown. */
enum v5_health_value v5_health_overall_contribution(enum v5_health_value v, int level3)
{
    return (level3 && v == V5_HV_UNKNOWN) ? V5_HV_OK : v;
}

enum v5_health_value v5_health_mask_assembly(enum v5_health_value v, int ever_real,
                                             int in_assembly_window)
{
    if (!ever_real && in_assembly_window && v == V5_HV_DOWN) {
        return V5_HV_UNKNOWN;
    }
    return v;
}

unsigned long long v5_health_sample_gap_ms(int ever_real, unsigned long long started_ms,
                                           unsigned long long now,
                                           unsigned long long cadence_ms,
                                           unsigned long long dwell_ms)
{
    if (ever_real || started_ms == 0 || now < started_ms) {
        return cadence_ms;
    }
    /* Inside the assembly window, a row that has never been real is still
     * coming up: sample it at the plane's tick so a fact that landed a moment
     * ago is not masked by the cadence. A row that stays unknown all the way
     * through its window falls back to the cadence, so an absent fact costs
     * one read per cadence, not one per tick. */
    if (now - started_ms < dwell_ms && cadence_ms > V5_HEALTH_ASSEMBLY_TICK_MS) {
        return V5_HEALTH_ASSEMBLY_TICK_MS;
    }
    return cadence_ms;
}

static int starts_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

/* --- registry parsing ------------------------------------------------- */

struct table_defaults {
    char expect[V5_HEALTH_FIELD_MAX];
    char producer[40];
    char cadence[16];
    char dwell_ms[16];
    char coalesce_ms[16];
    char verb[V5_HEALTH_FIELD_MAX];
    char verb_budget[24];
    char excludes[24];
};

static void defaults_init(struct table_defaults *d)
{
    snprintf(d->expect, sizeof(d->expect), "ok");
    snprintf(d->producer, sizeof(d->producer), "-");
    snprintf(d->cadence, sizeof(d->cadence), "1000");
    snprintf(d->dwell_ms, sizeof(d->dwell_ms), "2000");
    snprintf(d->coalesce_ms, sizeof(d->coalesce_ms), "60000");
    snprintf(d->verb, sizeof(d->verb), "none");
    snprintf(d->verb_budget, sizeof(d->verb_budget), "2/3600");
    snprintf(d->excludes, sizeof(d->excludes), "-");
}

static int is_default_name(const char *name)
{
    static const char *const names[] = { "expect", "producer", "cadence", "dwell_ms",
                                         "coalesce_ms", "verb", "verb_budget", "excludes" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(name, names[i]) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int defaults_set(struct table_defaults *d, int which, const char *value)
{
    char *dst = NULL;
    size_t cap = 0;
    size_t need = strlen(value) + 1;

    switch (which) {
    case 0: dst = d->expect; cap = sizeof(d->expect); break;
    case 1: dst = d->producer; cap = sizeof(d->producer); break;
    case 2: dst = d->cadence; cap = sizeof(d->cadence); break;
    case 3: dst = d->dwell_ms; cap = sizeof(d->dwell_ms); break;
    case 4: dst = d->coalesce_ms; cap = sizeof(d->coalesce_ms); break;
    case 5: dst = d->verb; cap = sizeof(d->verb); break;
    case 6: dst = d->verb_budget; cap = sizeof(d->verb_budget); break;
    case 7: dst = d->excludes; cap = sizeof(d->excludes); break;
    default: return -1;
    }
    if (need > cap) {
        return -1; /* a default that does not fit its column is malformed */
    }
    memcpy(dst, value, need);
    return 0;
}

static int parse_u64_str(const char *s, unsigned long long *out)
{
    char *end = NULL;
    unsigned long long v;

    if (s == NULL || *s == '\0') {
        return -1;
    }
    v = strtoull(s, &end, 10);
    if (end == s || *end != '\0') {
        return -1;
    }
    *out = v;
    return 0;
}

static int valid_observe(const char *observe)
{
    return starts_with(observe, "fact:") || starts_with(observe, "proc:") ||
           starts_with(observe, "argv0:") ||
           starts_with(observe, "statvfs:") || starts_with(observe, "age:") ||
           starts_with(observe, "delta:") || starts_with(observe, "event:") ||
           starts_with(observe, "stats:");
}

static int valid_expect(const char *expect)
{
    return strcmp(expect, "present") == 0 || strcmp(expect, "absent") == 0 ||
           strcmp(expect, "ok") == 0 || starts_with(expect, "eq:") ||
           starts_with(expect, "lt:");
}

int v5_health_table_parse(struct v5_health_table *t, const char *text, char *err, size_t errsz)
{
    struct table_defaults defs;
    char *copy;
    char *save = NULL;
    char *line;
    int number = 0;

    if (t == NULL || text == NULL) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "null argument");
        }
        return -1;
    }
    memset(t, 0, sizeof(*t));
    t->rate_rows_per_min = 12;
    defaults_init(&defs);

    copy = strdup(text);
    if (copy == NULL) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "out of memory");
        }
        return -1;
    }
    for (line = strtok_r(copy, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
        char *fields[16];
        int nfields = 0;
        char *tabsave = NULL;
        char *tok;
        struct v5_health_check *row;
        const char *cadence_s;
        const char *dwell_s;
        const char *coalesce_s;
        const char *maxdet_s;
        const char *stale_s;

        number++;
        if (line[0] == '#' || line[0] == '\0') {
            char name[32];
            char value[64];

            if (sscanf(line, "#default %31s %63s", name, value) == 2) {
                int which = is_default_name(name);
                if (which < 0) {
                    if (err != NULL) {
                        snprintf(err, errsz, "line %d: #default %s is not a column", number, name);
                    }
                    free(copy);
                    return -1;
                }
                if (defaults_set(&defs, which, value) != 0) {
                    if (err != NULL) {
                        snprintf(err, errsz, "line %d: #default %s is too long", number, name);
                    }
                    free(copy);
                    return -1;
                }
            } else if (sscanf(line, "#rate_rows_per_min %63s", value) == 1) {
                unsigned long long r;
                if (parse_u64_str(value, &r) != 0 || r == 0) {
                    if (err != NULL) {
                        snprintf(err, errsz, "line %d: bad #rate_rows_per_min", number);
                    }
                    free(copy);
                    return -1;
                }
                t->rate_rows_per_min = r;
            }
            continue;
        }
        for (tok = strtok_r(line, "\t", &tabsave); tok != NULL && nfields < 16;
             tok = strtok_r(NULL, "\t", &tabsave)) {
            fields[nfields++] = tok;
        }
        if (nfields == 0) {
            continue;
        }
        if (strcmp(fields[0], "id") == 0) {
            continue; /* header row */
        }
        if (nfields > 15) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: more than 15 columns", number);
            }
            free(copy);
            return -1;
        }
        while (nfields < 15) {
            fields[nfields++] = (char *)"";
        }
        for (int i = 0; i < 15; i++) {
            if (fields[i][0] == '\0' || strcmp(fields[i], "-") == 0) {
                /* "-" is the explicit "leave the default" marker for the
                 * optional columns; required ones are re-checked below. */
                if (i == 0 || i == 1 || i == 2 || i == 4 || i == 11) {
                    continue;
                }
                switch (i) {
                case 3: fields[i] = defs.expect; break;
                case 5: fields[i] = defs.producer; break;
                case 6: fields[i] = defs.cadence; break;
                case 9: fields[i] = defs.dwell_ms; break;
                case 10: fields[i] = defs.coalesce_ms; break;
                case 12: fields[i] = defs.verb; break;
                case 13: fields[i] = defs.verb_budget; break;
                case 14: fields[i] = defs.excludes; break;
                default: break;
                }
            }
        }
        for (int i = 0; i < 15; i++) {
            size_t len = strlen(fields[i]);
            /* caps mirror the struct fields, so no column is silently truncated */
            size_t cap = V5_HEALTH_FIELD_MAX;
            if (i == 0) {
                cap = V5_HEALTH_ID_MAX;
            } else if (i == 1 || i == 11) {
                cap = 12;
            } else if (i == 2) {
                cap = 4;
            } else if (i == 5) {
                cap = 40;
            } else if (i == 14) {
                cap = 24;
            }
            if (len >= cap) {
                if (err != NULL) {
                    snprintf(err, errsz, "line %d: column %d too long", number, i + 1);
                }
                free(copy);
                return -1;
            }
        }
        if (t->count >= V5_HEALTH_MAX_CHECKS) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: more than %d checks", number, V5_HEALTH_MAX_CHECKS);
            }
            free(copy);
            return -1;
        }
        row = &t->rows[t->count++];
        snprintf(row->id, sizeof(row->id), "%s", fields[0]);
        snprintf(row->kind, sizeof(row->kind), "%s", fields[1]);
        snprintf(row->level, sizeof(row->level), "%s", fields[2]);
        snprintf(row->expect, sizeof(row->expect), "%s", fields[3]);
        snprintf(row->observe, sizeof(row->observe), "%s", fields[4]);
        snprintf(row->producer, sizeof(row->producer), "%s", fields[5]);
        cadence_s = fields[6];
        maxdet_s = fields[7];
        stale_s = fields[8];
        dwell_s = fields[9];
        coalesce_s = fields[10];
        snprintf(row->sev, sizeof(row->sev), "%s", fields[11]);
        snprintf(row->verb, sizeof(row->verb), "%s", fields[12]);

        if (strcmp(row->kind, "process") != 0 && strcmp(row->kind, "resource") != 0 &&
            strcmp(row->kind, "claim") != 0) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: kind %s is not process|resource|claim",
                         number, row->kind);
            }
            free(copy);
            return -1;
        }
        if (strcmp(row->level, "L1") != 0 && strcmp(row->level, "L2") != 0 &&
            strcmp(row->level, "L3") != 0) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: level %s is not L1|L2|L3", number, row->level);
            }
            free(copy);
            return -1;
        }
        if (!valid_expect(row->expect)) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: expect %s is not a known form", number, row->expect);
            }
            free(copy);
            return -1;
        }
        if (!valid_observe(row->observe)) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: observe %s is not a known form", number,
                         row->observe);
            }
            free(copy);
            return -1;
        }
        if ((starts_with(row->observe, "fact:") || starts_with(row->observe, "delta:")) &&
            (strcmp(row->producer, "-") == 0 || row->producer[0] == '\0')) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: a fact with no producer is not a check", number);
            }
            free(copy);
            return -1;
        }
        if (strcmp(row->sev, "SEV1") != 0 && strcmp(row->sev, "SEV2") != 0 &&
            strcmp(row->sev, "SEV3") != 0) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: sev %s is not SEV1|SEV2|SEV3", number, row->sev);
            }
            free(copy);
            return -1;
        }
        if (strcmp(cadence_s, "event") == 0) {
            row->cadence_ms = 0;
        } else if (parse_u64_str(cadence_s, &row->cadence_ms) != 0 || row->cadence_ms < 50) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: cadence %s is not event or >= 50 ms", number,
                         cadence_s);
            }
            free(copy);
            return -1;
        }
        if (parse_u64_str(dwell_s, &row->dwell_ms) != 0) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: bad dwell_ms", number);
            }
            free(copy);
            return -1;
        }
        /* The default promise covers what a display may quote: the polling
         * period plus the dwell a committed value must hold. A promise that
         * ignored the dwell would quote a latency the plane never shows. An
         * event check has no period to lean on, so it must declare one. */
        if (maxdet_s[0] == '\0' || strcmp(maxdet_s, "-") == 0) {
            if (row->cadence_ms == 0) {
                if (err != NULL) {
                    snprintf(err, errsz, "line %d: an event check must declare max_detect_ms",
                             number);
                }
                free(copy);
                return -1;
            }
            row->max_detect_ms = row->cadence_ms + row->dwell_ms;
        } else if (parse_u64_str(maxdet_s, &row->max_detect_ms) != 0) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: bad max_detect_ms", number);
            }
            free(copy);
            return -1;
        }
        if (row->cadence_ms > 0 && row->max_detect_ms < row->cadence_ms + row->dwell_ms) {
            if (err != NULL) {
                snprintf(err, errsz,
                         "line %d: max_detect_ms is under cadence+dwell; that is not a promise "
                         "the plane can keep",
                         number);
            }
            free(copy);
            return -1;
        }
        if (stale_s[0] == '\0' || strcmp(stale_s, "-") == 0) {
            row->staleness_ms = 3 * row->cadence_ms;
        } else if (parse_u64_str(stale_s, &row->staleness_ms) != 0) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: bad staleness_ms", number);
            }
            free(copy);
            return -1;
        }
        if (parse_u64_str(coalesce_s, &row->coalesce_ms) != 0) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: bad coalesce_ms", number);
            }
            free(copy);
            return -1;
        }
        {
            unsigned bmax = 0;
            unsigned bwin = 0;

            if (strcmp(row->verb, "none") != 0 &&
                !starts_with(row->verb, "restart:") && !starts_with(row->verb, "withdraw:")) {
                if (err != NULL) {
                    snprintf(err, errsz, "line %d: verb %s is not none|restart:|withdraw:",
                             number, row->verb);
                }
                free(copy);
                return -1;
            }
            if (sscanf(fields[13], "%u/%u", &bmax, &bwin) != 2 || bmax == 0 || bwin == 0) {
                if (err != NULL) {
                    snprintf(err, errsz, "line %d: verb_budget %s is not <n>/<window_s>", number,
                             fields[13]);
                }
                free(copy);
                return -1;
            }
            row->verb_budget_max = bmax;
            row->verb_budget_window_s = bwin;
        }
        snprintf(row->excludes, sizeof(row->excludes), "%s", fields[14]);
        if (strcmp(row->excludes, "-") != 0 && strcmp(row->excludes, "upstream") != 0) {
            if (err != NULL) {
                snprintf(err, errsz, "line %d: excludes %s is not -|upstream", number,
                         row->excludes);
            }
            free(copy);
            return -1;
        }
    }
    free(copy);
    /* A required column left at the default marker is a malformed row. */
    for (size_t i = 0; i < t->count; i++) {
        if (t->rows[i].id[0] == '\0' || t->rows[i].observe[0] == '\0' ||
            strcmp(t->rows[i].observe, "-") == 0) {
            if (err != NULL) {
                snprintf(err, errsz, "row %zu: id and observe are required", i + 1);
            }
            return -1;
        }
    }
    for (size_t i = 0; i < t->count; i++) {
        for (size_t j = i + 1; j < t->count; j++) {
            if (strcmp(t->rows[i].id, t->rows[j].id) == 0) {
                if (err != NULL) {
                    snprintf(err, errsz, "duplicate id %s", t->rows[i].id);
                }
                return -1;
            }
        }
    }
    if (t->count == 0) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "no check rows");
        }
        return -1;
    }
    return 0;
}

/* --- expectation judges ----------------------------------------------- */

enum v5_health_value v5_health_judge_proc(int matches, const char *expect)
{
    if (strcmp(expect, "present") == 0) {
        /* Exactly one instance is healthy; zero is down; more than one is a
         * duplicate instance, which is a fault, not a healthy state. */
        return matches == 1 ? V5_HV_OK : V5_HV_DOWN;
    }
    if (strcmp(expect, "absent") == 0) {
        return matches == 0 ? V5_HV_OK : V5_HV_DOWN;
    }
    return V5_HV_UNKNOWN;
}

/* The plane's own four words are RESERVED: a producer that publishes
 * "unknown" means "I have no claim" - not "the string differs from up, so
 * fail". Producers say it because a path can be unmeasurable (no address to
 * probe, no operator file to run), and before this rule the judge turned that
 * honest silence into a red row: network.wire_probe=unknown read down while
 * the row's own registry comment promised unknown, and the soak of
 * 2026-11-17 shows the pair alternating on the box
 * (docs/investigations/health-verdict-flap.md).
 * Any other value is compared with the row's expectation as before. */
enum v5_health_value v5_health_judge_eq(const char *observed, const char *expect)
{
    const char *want = expect != NULL && starts_with(expect, "eq:") ? expect + 3 : NULL;

    if (want == NULL) {
        return V5_HV_UNKNOWN;
    }
    if (observed == NULL || observed[0] == '\0') {
        return V5_HV_UNKNOWN;
    }
    {
        /* A producer that speaks the plane's four words is taken at its word:
         * the expectation is about meaning, not spelling. No registry row may
         * expect one of these four literally (healthcheck.py's closed set keeps
         * eq: to 0|1|numbers|true|false|up|home|ok), so nothing is shadowed. */
        enum v5_health_value spoken = v5_health_value_from_name(observed);

        if (spoken != V5_HV_UNKNOWN || strcmp(observed, "unknown") == 0) {
            return spoken;
        }
    }
    return strcmp(observed, want) == 0 ? V5_HV_OK : V5_HV_DOWN;
}

enum v5_health_value v5_health_judge_lt(unsigned long long observed, unsigned long long bound)
{
    return observed < bound ? V5_HV_OK : V5_HV_DOWN;
}

int v5_health_age_of(struct v5_health_age *a, unsigned long long mtime_ms,
                     unsigned long long now_ms, long long wall_off_ms,
                     unsigned long long *age_ms)
{
    if (a == NULL || age_ms == NULL) {
        return 0;
    }
    if (!a->seen || a->mtime_ms != mtime_ms) {
        int first = !a->seen;

        a->placed = 0;
        if (first || llabs(a->obs_off_ms - wall_off_ms) <= V5_HEALTH_AGE_STEP_MS) {
            /* The clock that stamped this touch is the one in hand: the
             * touch happened at mtime minus its offset from the monotonic
             * clock. A first sighting may be any age up to this boot; a
             * later one must have happened since this row was last looked
             * at. */
            long long c = (long long)mtime_ms - wall_off_ms;

            if (first ? (c >= 0 && c <= (long long)now_ms)
                      : (c > (long long)a->obs_mono_ms - V5_HEALTH_AGE_STEP_MS &&
                         c <= (long long)now_ms)) {
                a->touch_mono_ms = (unsigned long long)c;
                a->placed = 1;
            }
        } else {
            /* A step since this row was last looked at: the touch may have
             * been stamped by either clock. Dated at this observation -
             * younger than the truth by less than one observation interval,
             * never older. */
            a->touch_mono_ms = now_ms;
            a->placed = 1;
        }
        a->mtime_ms = mtime_ms;
        a->seen = 1;
    }
    a->obs_mono_ms = now_ms;
    a->obs_off_ms = wall_off_ms;
    if (!a->placed) {
        return 0;
    }
    *age_ms = now_ms > a->touch_mono_ms ? now_ms - a->touch_mono_ms : 0;
    return 1;
}

void v5_health_age_forget(struct v5_health_age *a)
{
    if (a != NULL) {
        memset(a, 0, sizeof(*a));
    }
}

enum v5_health_value v5_health_judge_delta(int have_prev, unsigned long long rx_since_ms,
                                           unsigned long long tx_since_ms,
                                           unsigned long long window_ms)
{
    if (!have_prev) {
        return V5_HV_OK; /* first sighting counts as movement */
    }
    if (rx_since_ms < window_ms) {
        return V5_HV_OK; /* traffic returns */
    }
    if (tx_since_ms < window_ms) {
        return V5_HV_DOWN; /* traffic was offered, nothing came back */
    }
    return V5_HV_UNKNOWN; /* idle: nothing was asked of the path */
}

const char *v5_health_severity_for(const struct v5_health_check *row,
                                   enum v5_health_value entered)
{
    if (entered == V5_HV_DOWN && row != NULL) {
        return row->sev;
    }
    return "SEV3";
}

/* --- ledger rows ------------------------------------------------------- */

static void scrub(char *s)
{
    for (; *s != '\0'; s++) {
        if (*s == '\t' || *s == '\n' || *s == '\r') {
            *s = ' ';
        }
    }
}

static void put_scrubbed(char *out, size_t outsz, size_t *len, const char *src)
{
    char tmp[V5_HEALTH_FIELD_MAX * 2];

    if (src == NULL) {
        src = "";
    }
    snprintf(tmp, sizeof(tmp), "%s", src);
    scrub(tmp);
    *len += (size_t)snprintf(out + *len, outsz > *len ? outsz - *len : 0, "%s", tmp);
}

int v5_health_row_line(char *out, size_t outsz, const struct v5_health_row_input *in)
{
    size_t len = 0;
    int n;

    if (out == NULL || in == NULL || outsz == 0) {
        return -1;
    }
    n = snprintf(out + len, outsz - len, "%s\t%s\t%llu\t%s\t",
                 in->ts != NULL ? in->ts : "", in->boot_id != NULL ? in->boot_id : "",
                 in->uptime_ms, in->severity != NULL ? in->severity : "SEV3");
    if (n < 0 || (size_t)n >= outsz - len) {
        return -1;
    }
    len += (size_t)n;
    put_scrubbed(out, outsz, &len, in->category);
    n = snprintf(out + len, outsz - len, "\t");
    if (n < 0 || (size_t)n >= outsz - len) {
        return -1;
    }
    len += 1;
    put_scrubbed(out, outsz, &len, in->component);
    n = snprintf(out + len, outsz - len, "\t%llu\t", in->duration_ms);
    if (n < 0 || (size_t)n >= outsz - len) {
        return -1;
    }
    len += (size_t)n;
    put_scrubbed(out, outsz, &len, in->evidence_ref);
    n = snprintf(out + len, outsz - len, "\t");
    if (n < 0 || (size_t)n >= outsz - len) {
        return -1;
    }
    len += 1;
    put_scrubbed(out, outsz, &len, in->detail);
    if (len + 1 >= outsz) {
        return -1;
    }
    out[len++] = '\n';
    out[len] = '\0';
    return (int)len;
}

/* --- per-source rate limit --------------------------------------------- */

int v5_health_rate_allow(struct v5_health_rate *r, unsigned long long now_ms,
                         unsigned max_per_min)
{
    if (r == NULL || max_per_min == 0) {
        return 0;
    }
    if (r->window_start_ms == 0 || now_ms - r->window_start_ms >= 60000ULL) {
        r->window_start_ms = now_ms;
        r->rows = 0;
    }
    if (r->rows >= max_per_min) {
        r->suppressed++;
        return 0;
    }
    r->rows++;
    return 1;
}

/* --- the ledger's intake -------------------------------------------------- */

static const char *const ledger_categories[] = {
    "process", "resource", "claim", "system", "verb", "snapshot", NULL
};

static int ledger_severity(const char *s)
{
    return s != NULL && strncmp(s, "SEV", 3) == 0 && s[3] >= '1' && s[3] <= '3' && s[4] == '\0';
}

static int ledger_category(const char *s)
{
    if (s == NULL) {
        return 0;
    }
    for (int i = 0; ledger_categories[i] != NULL; i++) {
        if (strcmp(s, ledger_categories[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

int v5_health_intake_parse(char *line, struct v5_health_intake_row *out)
{
    char *p = line;
    char *fields[5];
    unsigned long long duration = 0;

    if (line == NULL || out == NULL || line[0] == '\0') {
        return -1;
    }
    /* Five tabs end five fields; what follows is the detail, empty or not -
     * its own tabs are the row builder's to replace, not a seventh field. */
    for (int i = 0; i < 5; i++) {
        char *tab = strchr(p, '\t');

        if (tab == NULL) {
            return -1;
        }
        *tab = '\0';
        fields[i] = p;
        p = tab + 1;
    }
    if (!ledger_severity(fields[0]) || !ledger_category(fields[1]) || fields[2][0] == '\0') {
        return -1;
    }
    (void)lg_parse_u64(fields[3], &duration); /* not a number: none */
    out->severity = fields[0];
    out->category = fields[1];
    out->component = fields[2];
    out->duration_ms = duration;
    out->evidence_ref = fields[4];
    out->detail = p;
    return 0;
}

/* --- retention ---------------------------------------------------------- */

int v5_health_retention_days(const char *severity)
{
    if (severity != NULL && strcmp(severity, "SEV1") == 0) {
        return 90;
    }
    if (severity != NULL && strcmp(severity, "SEV2") == 0) {
        return 30;
    }
    return 7;
}

/* The date parser and the clock's sanity threshold live in lg_util now, where
 * the log plane's retention bands read the same two facts. */
long long v5_health_ts_epoch(const char *ts)
{
    return lg_iso8601_epoch(ts);
}

int v5_health_clock_sane(long long epoch_s)
{
    return lg_clock_sane(epoch_s);
}

/* The inverse of days_from_civil (same algorithm, same era arithmetic). */
static void civil_from_days(long long z, long long *y, unsigned *m, unsigned *d)
{
    long long era;
    unsigned doe, yoe, doy, mp, dd, mm;

    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    dd = doy - (153 * mp + 2) / 5 + 1;
    mm = mp + (mp < 10 ? 3 : -9);
    *y = (long long)yoe + era * 400 + (mm <= 2);
    *m = mm;
    *d = dd;
}

int v5_health_ledger_ts(char *out, size_t outsz, long long epoch_s,
                        unsigned long long uptime_ms)
{
    int n;

    if (out == NULL || outsz == 0) {
        return -1;
    }
    if (!v5_health_clock_sane(epoch_s)) {
        n = snprintf(out, outsz, "boot+%llus", uptime_ms / 1000ULL);
    } else {
        long long days = epoch_s / 86400;
        long long rem = epoch_s % 86400;
        long long y;
        unsigned m, d;

        civil_from_days(days, &y, &m, &d);
        n = snprintf(out, outsz, "%04lld-%02u-%02uT%02lld:%02lld:%02lldZ", y, m, d,
                     rem / 3600, (rem % 3600) / 60, rem % 60);
    }
    return (n > 0 && (size_t)n < outsz) ? n : -1;
}

/* --- verb budget -------------------------------------------------------- */

void v5_health_budget_init(struct v5_restart_budget *b, unsigned max, unsigned window_s,
                           unsigned long long now_ms)
{
    if (b == NULL) {
        return;
    }
    b->max = max;
    b->window_s = window_s;
    b->used = 0;
    b->window_start_ms = now_ms;
    b->exhausted = 0;
}

int v5_health_budget_may_restart(struct v5_restart_budget *b, unsigned long long now_ms)
{
    if (b == NULL) {
        return 0;
    }
    if (b->window_s > 0 && now_ms - b->window_start_ms >= (unsigned long long)b->window_s * 1000ULL) {
        b->used = 0;
        b->window_start_ms = now_ms;
        b->exhausted = 0;
    }
    if (b->used >= b->max) {
        b->exhausted = 1;
        return 0;
    }
    b->used++;
    return 1;
}

void v5_health_budget_json(const struct v5_restart_budget *b, char *out, size_t outsz)
{
    if (b == NULL) {
        snprintf(out, outsz, "{}");
        return;
    }
    snprintf(out, outsz,
             "{\"used\":%u,\"max\":%u,\"window_s\":%u,\"exhausted\":%s}",
             b->used, b->max, b->window_s, b->exhausted ? "true" : "false");
}
