/* lg_sink.h - platform state and structured-log sink contract (ADR-0062).
 *
 * Original code, MIT. Platform daemons emit state facts and log lines through
 * this interface instead of naming V5 service-plane sockets or paths directly.
 * Two compile-time backends exist while main carries V5:
 *   - default (lg_sink_v5.c): routes to the V5 state/log Unix sockets and
 *     supplies V5 default paths when callers omit CLI overrides.
 *   - -DLG_SINK_V6 (lg_sink_v6.c): emits logs via syslog(3), writes atomic
 *     state snapshots under the caller-supplied run directory, and fails closed
 *     if required run/data paths are omitted (no V5 path fallbacks).
 */
#ifndef LG_SINK_H
#define LG_SINK_H

#include <stddef.h>

enum lg_sink_path_kind {
    LG_PATH_STATE_SOCK = 0,
    LG_PATH_LOG_SOCK,
    LG_PATH_RUN_DIR,
    LG_PATH_FAN_CONF,
    LG_PATH_FAN_BEAT,
    LG_PATH_SLOT_FALLBACK,
    LG_PATH_UPDATE_TRIAL,
    LG_PATH_WAN_MAP,
    LG_PATH_MODEM_KEEP,
    LG_PATH_RESET_TOOL
};

typedef struct lg_sink {
    const char *state_target;
    const char *log_target;
    const char *run_dir;
    const char *tag;
    int syslog_open;
} lg_sink_t;

/* Initialize sink. Under -DLG_SINK_V6, run_dir (or LG_RUN_DIR) must be
 * provided unless state_target is explicitly supplied; returns 0 on success
 * or -1 if required inputs are missing. */
int lg_sink_init(lg_sink_t *s, const char *state_target, const char *log_target,
                 const char *run_dir, const char *tag);

int lg_sink_state_push(const lg_sink_t *s, const char *key, const char *value,
                       int timeout_ms);
int lg_sink_state_push_many(const lg_sink_t *s, const char *const *keys,
                            const char *const *values, size_t count,
                            int timeout_ms);

int lg_sink_log(lg_sink_t *s, const char *level, const char *msg, int timeout_ms);

/* Default path lookup for V5 build compatibility. Returns NULL under V6. */
const char *lg_sink_default_path(enum lg_sink_path_kind kind);

/* Resolve a path from: explicit CLI arg -> dir/rel -> env_dir/rel -> V5 default.
 * Returns 0 with out filled, or -1 if no source provides a path. */
int lg_sink_resolve(char *out, size_t outsz, const char *explicit_path,
                    const char *dir, const char *env_var, const char *rel,
                    enum lg_sink_path_kind fallback_kind);

#endif
