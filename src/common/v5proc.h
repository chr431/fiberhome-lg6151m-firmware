/* v5proc - exact process identity from /proc (no pattern-scan lookup).
 *
 * Judgment rules implemented here:
 *   - identity is exact argv token equality, not substring or regex;
 *   - a full /proc scan is used, not a single pid guess;
 *   - the observer excludes itself and its ancestors.
 */
#ifndef V5PROC_H
#define V5PROC_H

#include <stddef.h>
#include <sys/types.h>

#define V5_ARGV_MAX 24
#define V5_ARG_MAX 128

struct v5_cmdline {
    int argc;
    char argv[V5_ARGV_MAX][V5_ARG_MAX];
};

/* Read /proc/<pid>/cmdline. Returns 0 on success, -1 on error. */
int v5_read_cmdline(pid_t pid, struct v5_cmdline *out);
/* Exact argv equality: same count and same tokens, byte for byte. */
int v5_argv_equal(const char *const *a, int ac, const char *const *b, int bc);
int v5_cmdline_matches(const struct v5_cmdline *have, const struct v5_cmdline *want);
/* Build the expected cmdline from exec + argv (exec is argv[0]). */
int v5_cmdline_build(struct v5_cmdline *out, const char *exec,
                     const char *const *args, int argc);
int v5_process_start_ms(pid_t pid, unsigned long long *out); /* monotonic-agnostic boot ms */

/* One identity as one walk saw it: a pid and the pid that forked it. */
struct v5_proc_seen {
    pid_t pid;
    pid_t ppid; /* -1 when /proc would not say (the process left mid-walk) */
};

/* An instance is a match whose parent is not itself a match of the same
 * identity. A match whose parent matches is a worker that instance forked:
 * it carries the instance's argv because a fork does not exec.
 *
 * This is the rule that was missing on 2026-11-25: dnsmasq forks one process
 * per TCP query (up to MAX_PROCS = 30, each living as long as its connection,
 * at most CHILD_LIFETIME = 150 s), and a count of exact-argv matches read
 * those workers as 31 instances of the unit. The health row filed SEV2, the
 * restart verb fired, and every TCP query on the LAN could cost the box its
 * resolver (docs/investigations/dnsmasq-workers.md). A worker is the same
 * binary by design, so argv alone cannot tell them apart; their parent can.
 *
 * The rule errs towards reporting: a match whose parent has gone is an
 * instance again (an orphan that survived its unit's death *is* a problem to
 * report), and a match whose parent cannot be read is counted as an
 * instance. */
void v5_proc_classify(const struct v5_proc_seen *seen, size_t n, int *instances, int *workers);

/* One identity, one walk: every match fits with room (dnsmasq's 31). Beyond
 * the cap a walk stops recording and the row reads `matches` as instances,
 * which is loud rather than silent. */
#define V5_PROC_SEEN_MAX 128
/* The parent of a pid, or -1. */
pid_t v5_proc_ppid(pid_t pid);

/* Scan every pid in /proc. Matches exact cmdline, excludes self and
 * ancestors. pids/max may be NULL/0 when only the count is needed; total
 * always receives the true instance count even when pids is too small, and
 * pids receives instances only, in walk order (v5_proc_classify: a process
 * an instance forked is that instance's worker, not another instance). */
int v5_proc_scan(const struct v5_cmdline *want, pid_t *pids, int max, int *total,
                 char *err, size_t errsz);
/* Observer-attested variant: scan the full /proc set with exact argv, then
 * count getpid() as one instance when its own cmdline matches. Ancestors are
 * still excluded. Used only by a health observer judging its own manifest. */
int v5_proc_scan_with_observer(const struct v5_cmdline *want, pid_t *pids, int max,
                               int *total, char *err, size_t errsz);
int v5_proc_is_ancestor(pid_t pid);

/* A roster answers many rows from one walk, for a judge that holds many
 * process checks (ADR-0018). Each slot is either
 *   - the exact cmdline a supervisor unit was started with (its manifest's
 *     exec followed by its args), or
 *   - a bare argv[0] token, for a launcher that builds its own cmdline.
 * The first form is the one that can tell an instance from a client of the
 * same binary: "v5netd status" is not the unit "v5netd" (measured 2026-11-17).
 * Exact-token identity per process, never a substring, and self plus
 * ancestors are excluded from the walk; the observer is attested back into
 * any slot its own cmdline matches, so a judge is not absent from its own
 * observation. */
/* Every `proc:` and `argv0:` row takes one slot, and a full roster does not
 * shout: the row it cannot fit reads `no identity` forever. 16 was enough
 * until 2026-11-18, when `service.v5fw` became the 17th row needing a slot
 * and `service.urngd` - the last one in the registry - silently lost its
 * identity on the drill's first boot with the new image. The cap is now
 * comfortably above the registry, and tools/check/healthcheck.py refuses a
 * registry that would not fit, so the next row cannot repeat it. */
#define V5_PROC_ROSTER_MAX 32

enum v5_proc_match {
    V5_PROC_MATCH_EXACT = 0, /* every argv token, in order, byte for byte */
    V5_PROC_MATCH_ARGV0 = 1  /* argv[0] only: exact token, or its basename */
};

struct v5_proc_roster {
    struct {
        struct v5_cmdline want;
        int mode;  /* enum v5_proc_match */
        int count; /* instances in the last walk (v5_proc_classify) */
        int workers; /* matches an instance of this slot forked, last walk */
        struct v5_proc_seen seen[V5_PROC_SEEN_MAX];
        size_t nseen;
    } slot[V5_PROC_ROSTER_MAX];
    size_t n;
    size_t processes; /* distinct pids seen in the last walk */
};

void v5_proc_roster_init(struct v5_proc_roster *r);
/* Returns the slot index, or -1 when the roster is full or the want is empty. */
int v5_proc_roster_add(struct v5_proc_roster *r, const struct v5_cmdline *want, int mode);
/* One /proc walk fills every slot's count (instances) and workers. */
int v5_proc_roster_scan(struct v5_proc_roster *r, char *err, size_t errsz);
/* 0 for an out-of-range slot: a row whose want could not be built reads
 * empty, and its detail says why. */
int v5_proc_roster_count(const struct v5_proc_roster *r, int slot);
/* The workers those instances forked, for the row's detail. */
int v5_proc_roster_workers(const struct v5_proc_roster *r, int slot);

#endif
