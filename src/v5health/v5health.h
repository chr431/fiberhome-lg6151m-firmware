/* v5health - the health plane: a registry of checks, four values, bounded verbs.
 *
 * ADR-0018: a check is a row in configs/health/checks.tsv, its value is one
 * of ok/degraded/down/unknown, and the judge (this daemon) observes, folds,
 * records and - rarely - asks. "unknown" is neither failure nor success: the
 * fact is missing, the observation failed, or the fact is stale.
 *
 * This header exposes the pure pieces (values, fold, registry parsing,
 * ledger/rate/retention decisions) so they are unit-tested on the host; the
 * daemon in v5health.c owns only I/O and scheduling.
 */
#ifndef V5HEALTH_H
#define V5HEALTH_H

#include <stddef.h>

#define V5_HEALTH_MAX_CHECKS 64
#define V5_HEALTH_ID_MAX 64
#define V5_HEALTH_FIELD_MAX 160

/* The four values of the plane (ADR-0018 rule 3). Order matters: it is the
 * fold order for overall (down beats degraded beats unknown beats ok). */
enum v5_health_value {
    V5_HV_OK = 0,
    V5_HV_DEGRADED = 1,
    V5_HV_DOWN = 2,
    V5_HV_UNKNOWN = 3
};

const char *v5_health_value_name(enum v5_health_value v);
enum v5_health_value v5_health_value_from_name(const char *name);
enum v5_health_value v5_health_value_worst(enum v5_health_value a, enum v5_health_value b);
/* ADR-0018 amendment 2026-11-21 (audit A15): an L3 row's unknown is a
 * non-claim about the experience (an idle standby bearer asked for nothing),
 * so it contributes ok to the top signal. L1/L2 silence still folds to
 * unknown - a control-plane row that cannot observe is itself a defect. */
enum v5_health_value v5_health_overall_contribution(enum v5_health_value v, int level3);

/* Assembly masking (rule 10 refined, and bounded since 2026-11-18): a check
 * that has never held a real value (ok or degraded) cannot be down *while the
 * plane is still assembling* - a sibling the supervisor has not spawned yet, a
 * producer whose marker has not landed, a oneshot still running. It reads
 * unknown, and its first real value settles silently: the plane assembling is
 * not an incident.
 *
 * The window is the row's own dwell, counted from the plane's start, and it is
 * the whole point of the parameter: unbounded, a plane that restarted while a
 * producer was already failing read unknown for ever - one fact, two verdicts,
 * and the second one never recorded (measured on the 2026-11-17 soak, see
 * docs/investigations/health-verdict-flap.md). Past the window the honest
 * value commits and the ledger gets its row. */
enum v5_health_value v5_health_mask_assembly(enum v5_health_value v, int ever_real,
                                             int in_assembly_window);

/* The plane's own sampling tick while a row has never held a real value. */
#define V5_HEALTH_ASSEMBLY_TICK_MS 1000ULL

/* How long until this row is sampled again.
 *
 * A row is sampled at its cadence: the interval its producer promises to
 * publish at, and half of the "a change is visible within cadence + dwell"
 * promise. A plane that has just started is *assembling*: its rows have no
 * history, and the facts they read were often published before the plane
 * existed. A fact that lands just after a cadence tick then stays invisible for
 * a whole cadence, on top of the dwell it has yet to serve - on the 2026-11-19
 * boot that put 60 s on each of the two rows that gate the drill's accept
 * (278 s where the floor was 215 s). So a row that has never held a real value
 * is sampled at V5_HEALTH_ASSEMBLY_TICK_MS for as long as its assembly window
 * lasts; past the window, and for any row that has been real, the cadence
 * applies and a change takes the same path as always.
 * started_ms == 0 is a one-shot query: it has no assembly and samples at the
 * cadence. */
unsigned long long v5_health_sample_gap_ms(int ever_real, unsigned long long started_ms,
                                           unsigned long long now,
                                           unsigned long long cadence_ms,
                                           unsigned long long dwell_ms);

/* One registry row. Field widths mirror configs/health/checks.tsv columns. */
struct v5_health_check {
    char id[V5_HEALTH_ID_MAX];
    char kind[12];                /* process | resource | claim */
    char level[4];                /* L1 | L2 | L3 */
    char expect[V5_HEALTH_FIELD_MAX];   /* present|absent|ok|eq:<v>|lt:<n> */
    /* proc:<unit> is the unit manifest's exact cmdline; argv0:<token> is a
     * launcher-built cmdline's first token; see docs/archive/reference/health-plane.md */
    char observe[V5_HEALTH_FIELD_MAX];  /* fact:k|proc:unit|argv0:tok|statvfs:p|age:p|delta:k:ms|event:src */
    char producer[40];            /* component that publishes the fact; "-" = local */
    unsigned long long cadence_ms;      /* 0 = event-declared */
    unsigned long long max_detect_ms;
    unsigned long long staleness_ms;    /* 0 = no staleness bound */
    unsigned long long dwell_ms;
    unsigned long long coalesce_ms;
    char sev[8];                  /* SEV1 | SEV2 | SEV3 (of entering down) */
    char verb[V5_HEALTH_FIELD_MAX];     /* none | restart:<svc> | withdraw:<set> */
    unsigned verb_budget_max;
    unsigned verb_budget_window_s;
    char excludes[24];            /* "-" | upstream (R3.4) */
};

struct v5_health_table {
    struct v5_health_check rows[V5_HEALTH_MAX_CHECKS];
    size_t count;
    unsigned long long rate_rows_per_min; /* per-source ledger rate limit */
};

/* Parse the registry text. "#default <name> <value>" lines carry the column
 * defaults; "#rate_rows_per_min <n>" the ledger rate limit; a header row
 * starting with "id" is skipped. Returns 0 on success, -1 with a reason in
 * err on the first malformed row. */
int v5_health_table_parse(struct v5_health_table *t, const char *text, char *err, size_t errsz);

/* Expectation judges (ADR-0018 rule 2). */
enum v5_health_value v5_health_judge_proc(int matches, const char *expect);
enum v5_health_value v5_health_judge_eq(const char *observed, const char *expect);
enum v5_health_value v5_health_judge_lt(unsigned long long observed, unsigned long long bound);
/* ADR-0018 amendment 2026-11-23: an age: row reads the wall clock once.
 *
 * A marker's age used to be "wall clock now minus the marker's mtime". The box
 * has no RTC: it boots at the epoch, and the first NTP answer steps the clock
 * by fifty-six years (v5timed: "time stepped ... offset=1795433702788ms"). A
 * marker touched before that step read that old. So every boot wrote one
 * false SEV2 for stats.reader (seventeen boots of seventeen in the ledger
 * of 2026-11-22/23), and in two of them the step caught web.serve inside its
 * dwell. With a verb on that row a clock step restarts the GUI, and with the
 * evidence snapshot every boot files one.
 *
 * Now the wall clock is consulted once per touch. When a new mtime is first
 * seen, the touch is placed on the monotonic clock - mtime minus the wall
 * offset of that moment - and the age is monotonic from there. A step then
 * changes nothing until a producer touches again, and a touch is placed in
 * the clock it was made in. The wall clock is allowed to place a touch only
 * while its offset from the monotonic clock is, to within sampling jitter,
 * the same as at this row's previous observation; when a step fell in
 * between, the touch is dated at the observation that saw it, so it reads
 * younger than the truth by less than one observation interval. So a measured
 * age never exceeds the truth (after a first sighting), and a clock step can
 * no longer make a live producer look dead.
 *
 * The clocks are read AFTER the marker is looked at, not before. Sampled
 * before the look, with a state-bus round trip in between, a rewrite of
 * state.json that landed in that window carried an mtime newer than "now"
 * and the look could not place it (measured on the box 2026-11-23: four
 * such looks in seventy-five seconds, every one recovered at the next
 * rewrite; at boot, where publishes come in bursts, one cost four seconds
 * of unknown). Read after the look, a touch the look saw can never be ahead
 * of now.
 *
 * A first sighting is taken from the clock as it stands: a marker already
 * stale when the plane starts still lands straight in down. An mtime outside
 * this boot's range in that clock is a touch under a clock this daemon never
 * saw (the plane started after the step): that is not an age, and the row
 * says unknown until the next touch. A small step the daemon slept through is
 * therefore seen only at the next touch. A later mtime the steady clock did
 * not write since the row's last look - a file copied with its old stamp - is
 * not a touch either: unknown as well, until a real one. */
struct v5_health_age {
    unsigned long long mtime_ms;      /* the mtime last observed */
    unsigned long long obs_mono_ms;   /* when it was last observed */
    long long obs_off_ms;             /* the wall offset at that observation */
    unsigned long long touch_mono_ms; /* when that touch happened */
    int seen;
    int placed;
};

/* Two clocks read one after the other and cut to milliseconds differ in
 * their offset by a millisecond either way from one sample to the next; the
 * steps v5timed makes are hundreds of milliseconds (any offset at its first
 * sync, past 500 ms after it). This far apart is not a step. It is also the
 * slack under a touch dated just before the previous look's own clock
 * sample, which is a look that did not see it. */
#define V5_HEALTH_AGE_STEP_MS 20LL

/* 1 and *age_ms (monotonic ms since the touch) when the marker's age is
 * known; 0 when it is not. now_ms is the monotonic clock and wall_off_ms
 * "wall clock minus monotonic", both sampled AFTER the marker was looked
 * at. */
int v5_health_age_of(struct v5_health_age *a, unsigned long long mtime_ms,
                     unsigned long long now_ms, long long wall_off_ms,
                     unsigned long long *age_ms);
/* The observation failed (no marker): the next one is a first sighting. */
void v5_health_age_forget(struct v5_health_age *a);

/* delta pair (rx,tx): a path is ok while traffic returns, down when traffic
 * was offered and nothing came back inside the window, and unknown when it
 * is idle - nothing was asked of it, so there is no claim either way. This
 * is the ADR's "never one ping" with the idle gateway made honest. have_prev
 * 0 means the first sighting, which counts as movement. */
enum v5_health_value v5_health_judge_delta(int have_prev, unsigned long long rx_since_ms,
                                           unsigned long long tx_since_ms,
                                           unsigned long long window_ms);

/* Severity of a committed transition (R1.2): entering down costs the row's
 * sev; every other entry (degraded, unknown, recovery) is a general event. */
const char *v5_health_severity_for(const struct v5_health_check *row,
                                   enum v5_health_value entered);

/* The incident ledger row: R1.1 fields plus boot_id and uptime_ms (the box
 * has no RTC; absolute epochs do not compare across a reboot). Tabs and
 * newlines in detail are replaced so a row stays one line. */
struct v5_health_row_input {
    const char *ts;          /* ISO-8601 UTC, or "boot+<s>" before NTP */
    const char *boot_id;     /* short boot id */
    unsigned long long uptime_ms;
    const char *severity;    /* SEV1|SEV2|SEV3 */
    const char *category;    /* process|resource|claim|system|verb */
    const char *component;   /* check id */
    unsigned long long duration_ms; /* how long the previous value held */
    const char *evidence_ref;
    const char *detail;
};
int v5_health_row_line(char *out, size_t outsz, const struct v5_health_row_input *in);

/* One line of the ledger's intake - where another component leaves a row for
 * what it saw and the judge did not: a daemon's crash (v5super), a kernel
 * crash (v5logd), a panic or an unclean boot (S05v5logd). Six tab-separated
 * fields: severity, category, component, duration_ms, evidence_ref, detail.
 * The pointers are into the line, which is cut; the detail is the rest of it. */
struct v5_health_intake_row {
    char *severity;
    char *category;
    char *component;
    unsigned long long duration_ms; /* 0 when the field is not a number */
    char *evidence_ref;
    char *detail;
};
/* 0 = a row; -1 = not one, and nothing in the ledger moves: fewer fields, a
 * severity that is none of the three, a category the ledger does not have
 * (the five above, and "snapshot"), or no component. The severity space and
 * the category set are the ledger's own - an intake line cannot add to
 * either. */
int v5_health_intake_parse(char *line, struct v5_health_intake_row *out);

/* Per-source rate limit (ADR-0018 rule 7, default 12 rows/min). Returns 1
 * when a row may be written; suppressed counts rows dropped inside the
 * window and is reported on the next allowed row. */
struct v5_health_rate {
    unsigned long long window_start_ms;
    unsigned rows;
    unsigned suppressed;
};
int v5_health_rate_allow(struct v5_health_rate *r, unsigned long long now_ms,
                         unsigned max_per_min);

/* Retention bands in days (R1.3): SEV1 90, SEV2 30, SEV3 7. */
int v5_health_retention_days(const char *severity);
/* Parse the ledger's own ts column ("YYYY-MM-DDTHH:MM:SSZ"); -1 when the
 * clock that wrote it was not sane (the board boots at the epoch). */
long long v5_health_ts_epoch(const char *ts);
/* The wall clock is usable for retention only past this year. */
int v5_health_clock_sane(long long epoch_s);

/* The ts a ledger row carries (R2). With a sane clock: an ISO-8601 UTC stamp.
 * Without one (no RTC, NTP not answered yet): "boot+<seconds>", which no date
 * parser accepts - the row says the clock was wrong instead of dating itself
 * 1970-01-01 and making the retention audit call it the oldest row. */
int v5_health_ledger_ts(char *out, size_t outsz, long long epoch_s,
                        unsigned long long uptime_ms);

/* The restart/verb budget, unchanged from the pre-registry plane: a fixed
 * window, and when it is spent the plane stops acting and keeps reporting. */
struct v5_restart_budget {
    unsigned max;
    unsigned window_s;
    unsigned used;
    unsigned long long window_start_ms;
    int exhausted;
};

void v5_health_budget_init(struct v5_restart_budget *b, unsigned max, unsigned window_s,
                           unsigned long long now_ms);
int v5_health_budget_may_restart(struct v5_restart_budget *b, unsigned long long now_ms);
void v5_health_budget_json(const struct v5_restart_budget *b, char *out, size_t outsz);

#endif
