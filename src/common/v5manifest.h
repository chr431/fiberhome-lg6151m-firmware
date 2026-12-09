/* v5manifest - service manifest parser (one .svc file per service).
 *
 * One manifest per service, key = value lines, '#' comments. Parsing is
 * strict on purpose: an unknown key or a bad value fails that one service
 * with a precise message instead of silently changing boot behavior.
 */
#ifndef V5MANIFEST_H
#define V5MANIFEST_H

#include <stddef.h>

#include "v5proc.h"

/* A static bound, not a policy: one file per supervised unit, sized once.
 * It was 12 until 2026-11-18, 20 until 2026-12-02 (when dropbear.svc became
 * the twenty-first manifest alongside upcoming v5trial/v5wdog), and now
 * matches V5_PROC_ROSTER_MAX (32) so the supervisor and health roster share
 * the same ceiling. */
#define V5_MANIFEST_MAX_SERVICES 32
#define V5_MANIFEST_MAX_ARGS 16
#define V5_MANIFEST_MAX_DEPS 4
#define V5_NAME_MAX 48
#define V5_PATH_MAX 128

enum v5_respawn_policy {
    V5_RESPAWN_NEVER = 0,
    V5_RESPAWN_ALWAYS = 1,
    V5_RESPAWN_ON_FAILURE = 2
};

struct v5_service_spec {
    char name[V5_NAME_MAX];
    char exec[V5_PATH_MAX];
    char args[V5_MANIFEST_MAX_ARGS][V5_PATH_MAX];
    int argc;
    enum v5_respawn_policy respawn;
    unsigned backoff_base_ms;
    unsigned backoff_max_ms;
    unsigned stable_ms;
    unsigned stop_timeout_ms;
    /* A8: restart_budget/budget_window_s are not spec fields. Nothing ever
     * read them; the parser now refuses the keys instead of storing a knob
     * that does nothing (the plane's budget is the health row's verb_budget). */
    char probe[V5_PATH_MAX];
    char depends[V5_MANIFEST_MAX_DEPS][V5_NAME_MAX];
    int ndepends;
    int required;
    /* kill_group: the unit forks workers that keep its argv (dnsmasq serves
     * each TCP query in a forked process), so a stop or an unclean exit takes
     * its whole process group - the supervisor put the unit in a session and
     * a group of its own at fork - instead of leaving workers that outlive the
     * unit holding its sockets (2026-11-26, docs/investigations/
     * dnsmasq-workers.md). Off for every unit that does not say so: what a
     * unit's children are for is the unit's own business until it declares
     * them replaceable. */
    int kill_group;
    char source_path[V5_PATH_MAX];
};

struct v5_manifest {
    struct v5_service_spec svc[V5_MANIFEST_MAX_SERVICES];
    int count;
};

void v5_manifest_init(struct v5_manifest *m);
/* Parse one manifest body. Returns 0 or -1 with a message in err. */
int v5_manifest_parse(const char *text, const char *path, struct v5_service_spec *spec,
                      char *err, size_t errsz);
/* Load every *.svc in dir. Bad files are skipped and reported; a service that
 * loads is kept even when another file failed. */
int v5_manifest_load_dir(const char *dir, struct v5_manifest *m, char *err, size_t errsz);
const struct v5_service_spec *v5_manifest_find(const struct v5_manifest *m, const char *name);
int v5_manifest_equal(const struct v5_service_spec *a, const struct v5_service_spec *b);
/* Fill a cmdline with exec as argv[0] followed by the manifest args. */
void v5_service_cmdline(const struct v5_service_spec *spec, struct v5_cmdline *out);
/* Fill a NULL-terminated exec vector pointing into spec. */
int v5_service_argv(const struct v5_service_spec *spec, char *argv[], int max);
int v5_service_is_socket_probe(const struct v5_service_spec *spec, char *path_out, size_t pathsz);

#endif
