/* v5super - minimal V5 service supervisor (procd deferral, ADR-0005).
 *
 * Scope: own process lifecycle only. v5health owns semantic health and restart
 * budgets; v5super keeps children alive with a bounded exponential backoff and
 * reports state facts to v5state and v5logd.
 */
#ifndef V5SUPER_H
#define V5SUPER_H

#include <stddef.h>
#include <sys/types.h>

#include "lg_backoff.h"
#include "lg_manifest.h"

enum v5_svc_state {
    V5_SVC_STOPPED = 0,
    V5_SVC_STARTING,
    V5_SVC_RUNNING,
    V5_SVC_BACKOFF,
    V5_SVC_STOPPING
};

/* ADR-0036: a service with `probe = socket:PATH` is RUNNING (the child
 * exists) but not ready until PATH accepts a connection; `depends` gates on
 * ready. The wait is bounded - one broken daemon may not deadlock the boot -
 * and the released-anyway state is logged and published. */
#define V5_PROBE_TIMEOUT_MS 10000

struct v5_svc_runtime {
    struct lg_service_spec spec;
    enum v5_svc_state state;
    int want_running;
    int restart_after_stop;
    int remove_after_stop;
    int kill_sent;
    /* Readiness (ADR-0036): 1 when the service can serve - at spawn for a
     * service without a socket probe, at first accept when it has one. */
    int ready;
    int probe_released;   /* deadline passed without readiness: released degraded */
    pid_t pid;
    unsigned long long start_ms;
    unsigned long long started_at_ms;
    unsigned long long next_start_ms;
    unsigned long long probe_deadline_ms;
    unsigned long long stop_deadline_ms;
    unsigned long long last_change_ms;
    unsigned restarts;
    int last_status;
    struct lg_backoff backoff;
    /* The child's stdout/stderr pipe (read end) and the partial line being
     * assembled from it. v5super forwards complete lines to the log sink with
     * the unit name as src, so a daemon that never learned about v5logd is
     * still in the record. -1 = no pipe. */
    int log_fd;
    char log_buf[1024];
    size_t log_len;
};

struct v5_super {
    struct lg_manifest man;
    struct v5_svc_runtime svc[LG_MANIFEST_MAX_SERVICES];
    int count;
    unsigned long long boot_ms;
};

enum v5_super_action_kind {
    V5_ACTION_NONE = 0,
    V5_ACTION_START,
    V5_ACTION_SIGTERM,
    V5_ACTION_SIGKILL
};

struct v5_super_action {
    enum v5_super_action_kind kind;
    int index;
};

struct v5_reload_report {
    int added;
    int removed;
    int changed;
};

/* What a unit's death is, judged from the wait status and what the unit was
 * asked to do at that moment - and judged BEFORE v5_super_on_exit() runs,
 * which is where the runtime stops remembering that. A daemon that dies by a
 * signal leaves nothing else behind on this kernel (no coredump support), so
 * this record is the only evidence of the crash: it is named, and it is not
 * an info line. */
struct v5_super_death {
    char name[64];     /* "exited 2" | "killed by SIGSEGV (11, core dumped)" */
    const char *level; /* info | warn | error | crit */
    int crash;         /* died by a signal while the unit meant to run */
};

/* The wait status in words. */
void v5_super_exit_name(int status, char *out, size_t outsz);
void v5_super_death_describe(const struct v5_svc_runtime *rt, int status,
                             struct v5_super_death *out);

void v5_super_init(struct v5_super *s);
/* Bootstrap-sink pidfile parsing (v5_parse_pidfile) and the rcS-to-init
 * handover (v5_takeover_sink): see v5super_core.c. expect_argv0 is the
 * sink binary's name (argv[0] basename) - the takeover kills only a pid
 * that still names itself like that, never a recycled one. */
pid_t v5_parse_pidfile(const char *path);
int v5_takeover_sink(const char *pidfile, const char *log_socket,
                     const char *state_socket, const char *expect_argv0,
                     char *err, size_t errsz);
int v5_super_add(struct v5_super *s, const struct lg_service_spec *spec);
int v5_super_find_name(const struct v5_super *s, const char *name);
int v5_super_find_pid(const struct v5_super *s, pid_t pid);
/* Fill actions[] with the transitions due at now_ms; returns the count. */
int v5_super_plan(struct v5_super *s, unsigned long long now_ms,
                  struct v5_super_action *actions, int max);
void v5_super_on_spawned(struct v5_super *s, int index, pid_t pid, unsigned long long now_ms);
void v5_super_on_spawn_failed(struct v5_super *s, int index, unsigned long long now_ms);
/* Readiness (ADR-0036). probe_pending: 1 when the service is RUNNING with a
 * socket probe still unanswered; fills |path|. on_probe records one answer:
 * 0 = became ready now, 1 = still waiting, 2 = deadline expired (released
 * degraded), -1 = nothing to do. The core does no socket I/O - the caller
 * connects and reports. */
int v5_super_probe_pending(const struct v5_super *s, int index, char *path, size_t pathsz);
int v5_super_on_probe(struct v5_super *s, int index, int ok, unsigned long long now_ms);
int v5_super_on_exit(struct v5_super *s, pid_t pid, int status, unsigned long long now_ms);
void v5_super_request_stop(struct v5_super *s, int index, unsigned long long now_ms);
void v5_super_request_start(struct v5_super *s, int index, unsigned long long now_ms);
void v5_super_request_restart(struct v5_super *s, int index, unsigned long long now_ms);
void v5_super_prune(struct v5_super *s);
unsigned long long v5_super_next_deadline(const struct v5_super *s, unsigned long long now_ms);
const char *v5_svc_state_name(enum v5_svc_state state);
int v5_super_service_json(const struct v5_super *s, int index, char *out, size_t outsz);
void v5_super_status_json(const struct v5_super *s, char *out, size_t outsz);
int v5_super_reload(struct v5_super *s, const struct lg_manifest *next,
                    unsigned long long now_ms, struct v5_reload_report *rep);

#endif
