/* lg_sink_v5.c - transitional V5 backend for lg_sink (ADR-0062, ADR-0063).
 *
 * Original code, MIT. This file is the single place in the platform layer
 * that knows V5's Unix socket defaults and legacy /run/v5 and /data/v5 paths
 * while main still builds and tests V5. It leaves main when V5 userspace does.
 */
#define _POSIX_C_SOURCE 200809L
#include "lg_sink.h"
#include "lg_ipc.h"

#include <stdio.h>
#include <stdlib.h>

const char *lg_sink_default_path(enum lg_sink_path_kind kind)
{
    switch (kind) {
    case LG_PATH_STATE_SOCK:
        return "/run/v5/state.sock";
    case LG_PATH_LOG_SOCK:
        return "/run/v5/log.sock";
    case LG_PATH_RUN_DIR:
        return "/run/v5";
    case LG_PATH_FAN_CONF:
        return "/data/v5/etc/fan.conf";
    case LG_PATH_FAN_BEAT:
        return "/run/v5/fan.beat";
    case LG_PATH_SLOT_FALLBACK:
        return "/run/v5/slot.fallback";
    case LG_PATH_UPDATE_TRIAL:
        return "/data/v5/update/trial";
    case LG_PATH_WAN_MAP:
        return "/run/v5/wan.map";
    case LG_PATH_MODEM_KEEP:
        return "/run/v5/modem.keep";
    case LG_PATH_RESET_TOOL:
        return "/usr/sbin/v5reset";
    }
    return NULL;
}

int lg_sink_resolve(char *out, size_t outsz, const char *explicit_path,
                    const char *dir, const char *env_var, const char *rel,
                    enum lg_sink_path_kind fallback_kind)
{
    const char *env_val = (env_var && env_var[0] != '\0') ? getenv(env_var) : NULL;
    const char *def;
    int n;

    if (out == NULL || outsz == 0) {
        return -1;
    }
    if (explicit_path != NULL && explicit_path[0] != '\0') {
        n = snprintf(out, outsz, "%s", explicit_path);
        return (n > 0 && (size_t)n < outsz) ? 0 : -1;
    }
    if (dir != NULL && dir[0] != '\0' && rel != NULL && rel[0] != '\0') {
        n = snprintf(out, outsz, "%s/%s", dir, rel);
        return (n > 0 && (size_t)n < outsz) ? 0 : -1;
    }
    if (env_val != NULL && env_val[0] != '\0') {
        if (rel != NULL && rel[0] != '\0') {
            n = snprintf(out, outsz, "%s/%s", env_val, rel);
        } else {
            n = snprintf(out, outsz, "%s", env_val);
        }
        return (n > 0 && (size_t)n < outsz) ? 0 : -1;
    }
    def = lg_sink_default_path(fallback_kind);
    if (def == NULL) {
        return -1;
    }
    n = snprintf(out, outsz, "%s", def);
    return (n > 0 && (size_t)n < outsz) ? 0 : -1;
}

int lg_sink_init(lg_sink_t *s, const char *state_target, const char *log_target,
                 const char *run_dir, const char *tag)
{
    if (s == NULL || tag == NULL || tag[0] == '\0') {
        return -1;
    }
    s->state_target = (state_target && state_target[0] != '\0')
        ? state_target : lg_sink_default_path(LG_PATH_STATE_SOCK);
    s->log_target = (log_target && log_target[0] != '\0')
        ? log_target : lg_sink_default_path(LG_PATH_LOG_SOCK);
    s->run_dir = (run_dir && run_dir[0] != '\0')
        ? run_dir : lg_sink_default_path(LG_PATH_RUN_DIR);
    s->tag = tag;
    s->syslog_open = 0;
    return 0;
}

int lg_sink_state_push(const lg_sink_t *s, const char *key, const char *value,
                       int timeout_ms)
{
    if (s == NULL || s->state_target == NULL) {
        return -1;
    }
    return lg_state_push(s->state_target, key, value, timeout_ms);
}

int lg_sink_state_push_many(const lg_sink_t *s, const char *const *keys,
                            const char *const *values, size_t count,
                            int timeout_ms)
{
    if (s == NULL || s->state_target == NULL) {
        return -1;
    }
    return lg_state_push_many(s->state_target, keys, values, count, timeout_ms);
}

int lg_sink_log(lg_sink_t *s, const char *level, const char *msg, int timeout_ms)
{
    if (s == NULL || s->log_target == NULL) {
        return -1;
    }
    return lg_log_line(s->log_target, s->tag, level, msg, timeout_ms);
}
