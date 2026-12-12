/* lg_manifest - service manifest parser (one .svc file per service). */
#define _GNU_SOURCE
#include "lg_manifest.h"
#include "lg_util.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MANIFEST_MAX_BYTES 8192

static void set_err(char *err, size_t errsz, const char *path, const char *msg)
{
    if (err != NULL && errsz > 0) {
        snprintf(err, errsz, "%s: %s", path == NULL ? "manifest" : path, msg);
    }
}

static void remember_error(char *dst, size_t cap, const char *detail)
{
    size_t n;

    if (dst == NULL || cap == 0 || detail == NULL || dst[0] != '\0') {
        return;
    }
    n = strlen(detail);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, detail, n);
    dst[n] = '\0';
}

void lg_manifest_init(struct lg_manifest *m)
{
    if (m != NULL) {
        memset(m, 0, sizeof(*m));
    }
}

static int split_tokens(char *text, char out[][LG_PATH_MAX], int max, int *count_out)
{
    int count = 0;
    char *save = NULL;
    char *tok;

    for (tok = strtok_r(text, " \t", &save); tok != NULL; tok = strtok_r(NULL, " \t", &save)) {
        if (count >= max || strlen(tok) >= LG_PATH_MAX) {
            return -1;
        }
        snprintf(out[count], LG_PATH_MAX, "%s", tok);
        count++;
    }
    *count_out = count;
    return 0;
}

static int parse_unsigned(const char *value, unsigned long long max, unsigned *out)
{
    unsigned long long parsed;
    if (lg_parse_u64(value, &parsed) != 0 || parsed > max) {
        return -1;
    }
    *out = (unsigned)parsed;
    return 0;
}

int lg_manifest_parse(const char *text, const char *path, struct lg_service_spec *spec,
                      char *err, size_t errsz)
{
    char body[MANIFEST_MAX_BYTES];
    char *line;
    char *save = NULL;
    int lineno = 0;
    int have_name = 0;
    int have_exec = 0;

    if (text == NULL || spec == NULL) {
        set_err(err, errsz, path, "empty manifest");
        return -1;
    }
    if (strlen(text) >= sizeof(body)) {
        set_err(err, errsz, path, "manifest too large");
        return -1;
    }
    snprintf(body, sizeof(body), "%s", text);
    memset(spec, 0, sizeof(*spec));
    spec->respawn = LG_RESPAWN_ALWAYS;
    spec->backoff_base_ms = 200;
    spec->backoff_max_ms = 5000;
    spec->stable_ms = 20000;
    spec->stop_timeout_ms = 3000;
    spec->required = 1;
    if (path != NULL) {
        snprintf(spec->source_path, sizeof(spec->source_path), "%s", path);
    }
    for (line = strtok_r(body, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
        char *hash;
        char *eq;
        char key[48];
        char value[LG_PATH_MAX];
        char *p;
        lineno++;
        hash = strchr(line, '#');
        if (hash != NULL) {
            *hash = '\0';
        }
        p = lg_trim(line);
        if (*p == '\0') {
            continue;
        }
        eq = strchr(p, '=');
        if (eq == NULL) {
            snprintf(value, sizeof(value), "line %d: expected key = value", lineno);
            set_err(err, errsz, path, value);
            return -1;
        }
        *eq = '\0';
        {
            char *k = lg_trim(p);
            char *v = lg_trim(eq + 1);
            if (strlen(k) >= sizeof(key) || strlen(v) >= sizeof(value)) {
                snprintf(value, sizeof(value), "line %d: key or value too long", lineno);
                set_err(err, errsz, path, value);
                return -1;
            }
            snprintf(key, sizeof(key), "%s", k);
            {
                char tmp[LG_PATH_MAX];
                snprintf(tmp, sizeof(tmp), "%s", v);
                snprintf(value, sizeof(value), "%s", tmp);
            }
        }
        if (strcmp(key, "name") == 0) {
            if (value[0] == '\0' || strlen(value) >= LG_NAME_MAX) {
                set_err(err, errsz, path, "invalid name");
                return -1;
            }
            for (const char *c = value; *c != '\0'; c++) {
                if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') ||
                      *c == '_' || *c == '-' || *c == '.')) {
                    set_err(err, errsz, path, "name must be [a-z0-9_.-]");
                    return -1;
                }
            }
            snprintf(spec->name, sizeof(spec->name), "%.*s", (int)sizeof(spec->name) - 1, value);
            have_name = 1;
        } else if (strcmp(key, "exec") == 0) {
            if (value[0] != '/' || strlen(value) >= sizeof(spec->exec)) {
                set_err(err, errsz, path, "exec must be an absolute path");
                return -1;
            }
            snprintf(spec->exec, sizeof(spec->exec), "%s", value);
            have_exec = 1;
        } else if (strcmp(key, "args") == 0) {
            char copy[LG_PATH_MAX];
            snprintf(copy, sizeof(copy), "%s", value);
            if (split_tokens(copy, spec->args, LG_MANIFEST_MAX_ARGS, &spec->argc) != 0) {
                set_err(err, errsz, path, "too many args");
                return -1;
            }
        } else if (strcmp(key, "respawn") == 0) {
            if (strcmp(value, "always") == 0) {
                spec->respawn = LG_RESPAWN_ALWAYS;
            } else if (strcmp(value, "never") == 0) {
                spec->respawn = LG_RESPAWN_NEVER;
            } else if (strcmp(value, "on-failure") == 0) {
                spec->respawn = LG_RESPAWN_ON_FAILURE;
            } else {
                set_err(err, errsz, path, "respawn must be always|never|on-failure");
                return -1;
            }
        } else if (strcmp(key, "backoff_base_ms") == 0) {
            if (parse_unsigned(value, 60000, &spec->backoff_base_ms) != 0 || spec->backoff_base_ms == 0) {
                set_err(err, errsz, path, "invalid backoff_base_ms");
                return -1;
            }
        } else if (strcmp(key, "backoff_max_ms") == 0) {
            if (parse_unsigned(value, 60000, &spec->backoff_max_ms) != 0 || spec->backoff_max_ms == 0) {
                set_err(err, errsz, path, "invalid backoff_max_ms");
                return -1;
            }
        } else if (strcmp(key, "stable_ms") == 0) {
            if (parse_unsigned(value, 3600000, &spec->stable_ms) != 0) {
                set_err(err, errsz, path, "invalid stable_ms");
                return -1;
            }
        } else if (strcmp(key, "stop_timeout_ms") == 0) {
            if (parse_unsigned(value, 60000, &spec->stop_timeout_ms) != 0 || spec->stop_timeout_ms == 0) {
                set_err(err, errsz, path, "invalid stop_timeout_ms");
                return -1;
            }
        } else if (strcmp(key, "probe") == 0) {
            if (value[0] != '\0' && strncmp(value, "socket:", 7) != 0) {
                set_err(err, errsz, path, "probe must be socket:/path");
                return -1;
            }
            if (strlen(value) >= sizeof(spec->probe)) {
                set_err(err, errsz, path, "probe too long");
                return -1;
            }
            snprintf(spec->probe, sizeof(spec->probe), "%s", value);
        } else if (strcmp(key, "depends") == 0) {
            char copy[LG_PATH_MAX];
            char tmp[LG_MANIFEST_MAX_DEPS][LG_PATH_MAX];
            int ndep = 0;
            snprintf(copy, sizeof(copy), "%s", value);
            for (char *c = copy; *c != '\0'; c++) {
                if (*c == ',') {
                    *c = ' ';
                }
            }
            if (split_tokens(copy, tmp, LG_MANIFEST_MAX_DEPS, &ndep) != 0) {
                set_err(err, errsz, path, "too many depends");
                return -1;
            }
            for (int i = 0; i < ndep; i++) {
                if (strlen(tmp[i]) >= LG_NAME_MAX) {
                    set_err(err, errsz, path, "depends name too long");
                    return -1;
                }
                snprintf(spec->depends[i], LG_NAME_MAX, "%.*s", LG_NAME_MAX - 1, tmp[i]);
            }
            spec->ndepends = ndep;
        } else if (strcmp(key, "required") == 0) {
            if (strcmp(value, "1") == 0 || strcmp(value, "true") == 0) {
                spec->required = 1;
            } else if (strcmp(value, "0") == 0 || strcmp(value, "false") == 0) {
                spec->required = 0;
            } else {
                set_err(err, errsz, path, "required must be 0 or 1");
                return -1;
            }
        } else if (strcmp(key, "kill_group") == 0) {
            if (strcmp(value, "1") == 0 || strcmp(value, "true") == 0) {
                spec->kill_group = 1;
            } else if (strcmp(value, "0") == 0 || strcmp(value, "false") == 0) {
                spec->kill_group = 0;
            } else {
                set_err(err, errsz, path, "kill_group must be 0 or 1");
                return -1;
            }
        } else {
            char msg[96];
            snprintf(msg, sizeof(msg), "unknown key '%s'", key);
            set_err(err, errsz, path, msg);
            return -1;
        }
    }
    if (!have_name) {
        set_err(err, errsz, path, "missing name");
        return -1;
    }
    if (!have_exec) {
        set_err(err, errsz, path, "missing exec");
        return -1;
    }
    if (spec->backoff_base_ms > spec->backoff_max_ms) {
        set_err(err, errsz, path, "backoff_base_ms exceeds backoff_max_ms");
        return -1;
    }
    return 0;
}

static int name_cmp(const void *a, const void *b)
{
    const char *pa = a;
    const char *pb = b;
    return strcmp(pa, pb);
}

int lg_manifest_load_dir(const char *dir, struct lg_manifest *m, char *err, size_t errsz)
{
    DIR *d;
    struct dirent *ent;
    char names[LG_MANIFEST_MAX_SERVICES * 3][LG_PATH_MAX];
    int nnames = 0;
    int failed = 0;
    char first_error[256];

    if (m == NULL) {
        return -1;
    }
    lg_manifest_init(m);
    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    first_error[0] = '\0';
    d = opendir(dir);
    if (d == NULL) {
        set_err(err, errsz, dir, strerror(errno));
        return -1;
    }
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len < 5 || strcmp(ent->d_name + len - 4, ".svc") != 0) {
            continue;
        }
        if (nnames >= (int)(sizeof(names) / sizeof(names[0]))) {
            break;
        }
        snprintf(names[nnames], sizeof(names[0]), "%.*s", (int)sizeof(names[0]) - 1, ent->d_name);
        nnames++;
    }
    (void)closedir(d);
    qsort(names, (size_t)nnames, sizeof(names[0]), name_cmp);

    for (int i = 0; i < nnames; i++) {
        char path[512];
        char body[MANIFEST_MAX_BYTES];
        struct lg_service_spec spec;
        char one_err[256];

        if (lg_path_join(path, sizeof(path), dir, names[i]) != 0) {
            failed++;
            continue;
        }
        if (lg_read_file(path, body, sizeof(body), NULL) != 0) {
            {
                char msg[256];
                snprintf(msg, sizeof(msg), "%.120s: %.120s", path, strerror(errno));
                remember_error(first_error, sizeof(first_error), msg);
            }
            failed++;
            continue;
        }
        if (lg_manifest_parse(body, path, &spec, one_err, sizeof(one_err)) != 0) {
            remember_error(first_error, sizeof(first_error), one_err);
            failed++;
            continue;
        }
        if (lg_manifest_find(m, spec.name) != NULL) {
            {
                char msg[256];
                snprintf(msg, sizeof(msg), "%.120s: duplicate name %.60s", path, spec.name);
                remember_error(first_error, sizeof(first_error), msg);
            }
            failed++;
            continue;
        }
        if (m->count >= LG_MANIFEST_MAX_SERVICES) {
            {
                char msg[256];
                snprintf(msg, sizeof(msg), "%.120s: too many services", dir);
                remember_error(first_error, sizeof(first_error), msg);
            }
            failed++;
            continue;
        }
        m->svc[m->count++] = spec;
    }
    if (failed > 0 && err != NULL && errsz > 0) {
        snprintf(err, errsz, "%.200s", first_error);
    }
    if (m->count == 0) {
        if (err != NULL && errsz > 0 && first_error[0] == '\0') {
            snprintf(err, errsz, "%s: no service manifests found", dir);
        }
        return -1;
    }
    return failed > 0 ? -1 : 0;
}

const struct lg_service_spec *lg_manifest_find(const struct lg_manifest *m, const char *name)
{
    if (m == NULL || name == NULL) {
        return NULL;
    }
    for (int i = 0; i < m->count; i++) {
        if (strcmp(m->svc[i].name, name) == 0) {
            return &m->svc[i];
        }
    }
    return NULL;
}

int lg_manifest_equal(const struct lg_service_spec *a, const struct lg_service_spec *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    if (strcmp(a->name, b->name) != 0 || strcmp(a->exec, b->exec) != 0 ||
        a->argc != b->argc || a->respawn != b->respawn ||
        a->backoff_base_ms != b->backoff_base_ms ||
        a->backoff_max_ms != b->backoff_max_ms ||
        a->stable_ms != b->stable_ms ||
        a->stop_timeout_ms != b->stop_timeout_ms ||
        strcmp(a->probe, b->probe) != 0 || a->required != b->required ||
        a->kill_group != b->kill_group || a->ndepends != b->ndepends) {
        return 0;
    }
    for (int i = 0; i < a->argc; i++) {
        if (strcmp(a->args[i], b->args[i]) != 0) {
            return 0;
        }
    }
    for (int i = 0; i < a->ndepends; i++) {
        if (strcmp(a->depends[i], b->depends[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

void lg_service_cmdline(const struct lg_service_spec *spec, struct lg_cmdline *out)
{
    if (spec == NULL || out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->argv[0], sizeof(out->argv[0]), "%.*s",
             (int)sizeof(out->argv[0]) - 1, spec->exec);
    out->argc = 1;
    for (int i = 0; i < spec->argc && out->argc < LG_ARGV_MAX; i++) {
        snprintf(out->argv[out->argc], sizeof(out->argv[0]), "%.*s",
                 (int)sizeof(out->argv[0]) - 1, spec->args[i]);
        out->argc++;
    }
}

int lg_service_argv(const struct lg_service_spec *spec, char *argv[], int max)
{
    int n = 0;

    if (spec == NULL || argv == NULL || max < 1) {
        return -1;
    }
    argv[n++] = (char *)spec->exec;
    for (int i = 0; i < spec->argc; i++) {
        if (n >= max - 1) {
            return -1;
        }
        argv[n++] = (char *)spec->args[i];
    }
    argv[n] = NULL;
    return n;
}

int lg_service_is_socket_probe(const struct lg_service_spec *spec, char *path_out, size_t pathsz)
{
    if (spec == NULL || spec->probe[0] == '\0' || strncmp(spec->probe, "socket:", 7) != 0) {
        return 0;
    }
    if (path_out != NULL && pathsz > 0) {
        snprintf(path_out, pathsz, "%s", spec->probe + 7);
    }
    return 1;
}
