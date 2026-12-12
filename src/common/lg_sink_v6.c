/* lg_sink_v6.c - V6 backend for lg_sink (ADR-0062).
 *
 * Original code, MIT. Logs via syslog(3) and writes per-daemon state facts
 * atomically under the caller-provided run_dir. Missing path inputs fail at
 * startup with no fallback to any hardcoded run or data path.
 */
#define _POSIX_C_SOURCE 200809L
#include "lg_sink.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>

const char *lg_sink_default_path(enum lg_sink_path_kind kind)
{
    (void)kind;
    return NULL;
}

int lg_sink_resolve(char *out, size_t outsz, const char *explicit_path,
                    const char *dir, const char *env_var, const char *rel,
                    enum lg_sink_path_kind fallback_kind)
{
    const char *env_val = (env_var && env_var[0] != '\0') ? getenv(env_var) : NULL;
    int n;

    (void)fallback_kind;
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
    return -1;
}

int lg_sink_init(lg_sink_t *s, const char *state_target, const char *log_target,
                 const char *run_dir, const char *tag)
{
    const char *dir = run_dir;

    (void)state_target;
    (void)log_target;
    if (s == NULL || tag == NULL || tag[0] == '\0') {
        return -1;
    }
    if (dir == NULL || dir[0] == '\0') {
        dir = getenv("LG_RUN_DIR");
    }
    if (dir == NULL || dir[0] == '\0') {
        return -1;
    }
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    s->state_target = dir;
    s->log_target = NULL;
    s->run_dir = dir;
    s->tag = tag;
    openlog(tag, LOG_PID | LOG_NDELAY, LOG_DAEMON);
    s->syslog_open = 1;
    return 0;
}

#define LG_MAX_FACTS 64

static int update_state_file(const lg_sink_t *s, const char *const *keys,
                             const char *const *values, size_t count)
{
    char path[512];
    char tmp[528];
    char stored_keys[LG_MAX_FACTS][96];
    char stored_vals[LG_MAX_FACTS][256];
    size_t n = 0;
    FILE *fp;
    char line[384];
    int wrote;

    if (s == NULL || s->run_dir == NULL || s->tag == NULL || count == 0) {
        return -1;
    }
    wrote = snprintf(path, sizeof(path), "%s/%s.state", s->run_dir, s->tag);
    if (wrote <= 0 || (size_t)wrote >= sizeof(path)) {
        return -1;
    }
    wrote = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (wrote <= 0 || (size_t)wrote >= sizeof(tmp)) {
        return -1;
    }

    fp = fopen(path, "r");
    if (fp != NULL) {
        while (n < LG_MAX_FACTS && fgets(line, sizeof(line), fp) != NULL) {
            char *eq = strchr(line, '=');
            char *nl;
            if (eq == NULL) {
                continue;
            }
            *eq = '\0';
            nl = strpbrk(eq + 1, "\r\n");
            if (nl != NULL) {
                *nl = '\0';
            }
            (void)snprintf(stored_keys[n], sizeof(stored_keys[n]), "%.*s",
                           (int)(sizeof(stored_keys[n]) - 1), line);
            (void)snprintf(stored_vals[n], sizeof(stored_vals[n]), "%.*s",
                           (int)(sizeof(stored_vals[n]) - 1), eq + 1);
            n++;
        }
        (void)fclose(fp);
    }

    for (size_t i = 0; i < count; i++) {
        size_t idx = n;
        if (keys[i] == NULL || values[i] == NULL) {
            continue;
        }
        for (size_t j = 0; j < n; j++) {
            if (strcmp(stored_keys[j], keys[i]) == 0) {
                idx = j;
                break;
            }
        }
        if (idx == n) {
            if (n >= LG_MAX_FACTS) {
                continue;
            }
            n++;
        }
        (void)snprintf(stored_keys[idx], sizeof(stored_keys[idx]), "%.*s",
                       (int)(sizeof(stored_keys[idx]) - 1), keys[i]);
        (void)snprintf(stored_vals[idx], sizeof(stored_vals[idx]), "%.*s",
                       (int)(sizeof(stored_vals[idx]) - 1), values[i]);
    }

    fp = fopen(tmp, "w");
    if (fp == NULL) {
        return -1;
    }
    for (size_t j = 0; j < n; j++) {
        if (fprintf(fp, "%s=%s\n", stored_keys[j], stored_vals[j]) < 0) {
            (void)fclose(fp);
            (void)unlink(tmp);
            return -1;
        }
    }
    if (fclose(fp) != 0 || rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}

int lg_sink_state_push(const lg_sink_t *s, const char *key, const char *value,
                       int timeout_ms)
{
    (void)timeout_ms;
    return update_state_file(s, &key, &value, 1);
}

int lg_sink_state_push_many(const lg_sink_t *s, const char *const *keys,
                            const char *const *values, size_t count,
                            int timeout_ms)
{
    (void)timeout_ms;
    return update_state_file(s, keys, values, count);
}

int lg_sink_log(lg_sink_t *s, const char *level, const char *msg, int timeout_ms)
{
    int prio = LOG_INFO;

    (void)timeout_ms;
    if (s == NULL || msg == NULL) {
        return -1;
    }
    if (!s->syslog_open && s->tag != NULL) {
        openlog(s->tag, LOG_PID | LOG_NDELAY, LOG_DAEMON);
        s->syslog_open = 1;
    }
    if (level != NULL) {
        if (strcmp(level, "error") == 0 || strcmp(level, "err") == 0) {
            prio = LOG_ERR;
        } else if (strcmp(level, "warn") == 0 || strcmp(level, "warning") == 0) {
            prio = LOG_WARNING;
        } else if (strcmp(level, "debug") == 0) {
            prio = LOG_DEBUG;
        }
    }
    syslog(prio, "%s", msg);
    return 0;
}
