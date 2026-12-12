/* v5ctl - operator CLI: status, restart, logs, config, diag.
 *
 * Reads sockets and /proc only. No pattern-scan process lookup, no shelling
 * out for discovery.
 * The process set is judged with exact argv equality over a full /proc scan,
 * with the observer and its ancestors excluded.
 */
#define _GNU_SOURCE
#include "v5cfg.h"
#include "lg_ipc.h"
#include "lg_json.h"
#include "lg_manifest.h"
#include "lg_proc.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TAIL_BYTES 65536
#define LINE_MAX_B 4096
#define MAX_LOG_LINES 1024

struct opts {
    const char *state_dir;
    const char *state_socket;
    const char *super_socket;
    const char *log_socket;
    const char *manifest_dir;
    const char *log_file;
    const char *config_file;
    const char *health_file;
    int json;
};

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options] <command> [args]\n"
            "  status [--json]              state freshness + service table\n"
            "  restart|stop|start NAME      ask the supervisor\n"
            "  logs [-n N] [--level L] [--src S] [--file PATH] [--stats]\n"
            "  health [--json]              semantic health snapshot\n"
            "  logline TEXT [--src S] [--level L]  one structured log line\n"
            "  config show|get|set|delete|validate|backup|restore\n"
            "  diag [--json]                sockets, state, exact-argv process scan, disk\n"
            "  version\n"
            "options: --state-dir DIR --state-socket PATH --super-socket PATH\n"
            "         --log-socket PATH --manifest-dir DIR --log-file PATH\n"
            "         --config-file PATH --health-file PATH --json\n",
            argv0);
}

static int read_state_snapshot(const struct opts *o, struct lg_json **out)
{
    char path[512];
    char *body;
    char err[96];
    struct lg_json *root;

    *out = NULL;
    if (lg_path_join(path, sizeof(path), o->state_dir, "state.json") != 0) {
        return -1;
    }
    body = malloc(TAIL_BYTES);
    if (body == NULL) {
        return -1;
    }
    if (lg_read_file(path, body, TAIL_BYTES, NULL) != 0) {
        free(body);
        return -1;
    }
    root = lg_json_parse(body, err, sizeof(err));
    free(body);
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        return -1;
    }
    *out = root;
    return 0;
}

static int cmd_status(const struct opts *o)
{
    char reply[8192];
    struct lg_json *state = NULL;
    struct lg_json *root = NULL;
    int have_state = read_state_snapshot(o, &state) == 0;
    int have_super = 0;
    unsigned long long age = 0;

    if (have_state) {
        unsigned long long now = lg_now_ms();
        unsigned long long ts_ms = (unsigned long long)lg_json_get_int(state, "ts_ms", 0);
        age = ts_ms > 0 && now > ts_ms ? now - ts_ms : 0;
    }
    if (lg_request(o->super_socket, "STATUS", reply, sizeof(reply), 500) == 0 &&
        strncmp(reply, "OK ", 3) == 0) {
        char err[96];
        root = lg_json_parse(reply + 3, err, sizeof(err));
        have_super = root != NULL && root->type == LG_JSON_OBJ;
    }
    if (o->json) {
        if (have_state) {
            printf("{\"state\":{\"generation\":%lld,\"age_ms\":%llu,\"boot_id\":\"%s\"}",
                   lg_json_get_int(state, "generation", 0), age,
                   lg_json_get_str(state, "boot_id", ""));
        } else {
            printf("{\"state\":null");
        }
        printf(",\"super\":%s,\"services\":{", have_super ? "true" : "false");
        if (have_super) {
            const struct lg_json *svcs = lg_json_obj_get(root, "services");
            for (size_t i = 0; i < lg_json_len(svcs); i++) {
                const char *name = lg_json_key_at(svcs, i);
                const struct lg_json *svc = lg_json_at(svcs, i);
                printf("%s\"%s\":{\"state\":\"%s\",\"pid\":%lld,\"restarts\":%lld}",
                       i > 0 ? "," : "", name == NULL ? "?" : name,
                       lg_json_get_str(svc, "state", "?"),
                       lg_json_get_int(svc, "pid", 0),
                       lg_json_get_int(svc, "restarts", 0));
            }
        }
        printf("}}\n");
        lg_json_free(root);
        lg_json_free(state);
        return 0;
    }
    if (have_state) {
        const struct lg_json *facts = lg_json_obj_get(state, "facts");
        const char *slot = facts != NULL ? lg_json_get_str(facts, "system.slot", NULL) : NULL;
        printf("state: generation=%lld age_ms=%llu boot_id=%s\n",
               lg_json_get_int(state, "generation", 0), age,
               lg_json_get_str(state, "boot_id", ""));
        if (slot != NULL && slot[0] != '\0') {
            printf("slot: active=%s fallback_from=%s pending=%s\n", slot,
                   lg_json_get_str(facts, "system.fallback_from", "none"),
                   lg_json_get_str(facts, "system.slot_pending", "none"));
        }
    } else {
        printf("state: unavailable (%s/state.json)\n", o->state_dir);
    }
    if (have_super) {
        const struct lg_json *svcs = lg_json_obj_get(root, "services");
        printf("%-14s %-10s %-8s %-9s %s\n", "SERVICE", "STATE", "PID", "RESTARTS", "SINCE");
        for (size_t i = 0; i < lg_json_len(svcs); i++) {
            const char *name = lg_json_key_at(svcs, i);
            const struct lg_json *svc = lg_json_at(svcs, i);
            printf("%-14s %-10s %-8lld %-9lld %lld\n", name == NULL ? "?" : name,
                   lg_json_get_str(svc, "state", "?"),
                   lg_json_get_int(svc, "pid", 0),
                   lg_json_get_int(svc, "restarts", 0),
                   lg_json_get_int(svc, "since_ms", 0));
        }
    } else {
        printf("super: unavailable (%s)\n", o->super_socket);
    }
    lg_json_free(root);
    lg_json_free(state);
    return 0;
}

static int cmd_super(const struct opts *o, const char *verb, const char *name)
{
    char reply[512];
    char line[128];

    if (name == NULL) {
        fprintf(stderr, "v5ctl: %s needs a service name\n", verb);
        return 2;
    }
    snprintf(line, sizeof(line), "%s %s", verb, name);
    if (lg_request(o->super_socket, line, reply, sizeof(reply), 800) != 0) {
        fprintf(stderr, "v5ctl: supervisor unreachable: %s\n", o->super_socket);
        return 1;
    }
    printf("%s\n", reply);
    return strncmp(reply, "OK", 2) == 0 ? 0 : 1;
}

static int read_tail_lines(const char *path, char *buf, size_t bufsz, size_t *len_out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    off_t size;
    size_t want;
    ssize_t n;

    if (fd < 0) {
        return -1;
    }
    size = lseek(fd, 0, SEEK_END);
    if (size < 0) {
        (void)close(fd);
        return -1;
    }
    want = (size_t)size < bufsz - 1 ? (size_t)size : bufsz - 1;
    if (lseek(fd, size - (off_t)want, SEEK_SET) < 0) {
        (void)close(fd);
        return -1;
    }
    n = read(fd, buf, want);
    (void)close(fd);
    if (n < 0) {
        return -1;
    }
    buf[n] = '\0';
    *len_out = (size_t)n;
    return 0;
}

static void format_log_ts(const struct lg_json *obj, char *out, size_t outsz)
{
    const char *ts = lg_json_get_str(obj, "ts", NULL);
    long long ms;

    if (ts != NULL && ts[0] != '\0') {
        snprintf(out, outsz, "%s", ts);
        return;
    }
    ms = lg_json_get_int(obj, "ts_ms", 0);
    if (ms > 0) {
        time_t sec = (time_t)(ms / 1000);
        struct tm tm;
        if (gmtime_r(&sec, &tm) != NULL &&
            strftime(out, outsz, "%Y-%m-%dT%H:%M:%SZ", &tm) > 0) {
            return;
        }
    }
    snprintf(out, outsz, "-");
}

static int cmd_logs(const struct opts *o, int limit, const char *level, const char *src,
                    const char *file, int stats)
{
    char *buf;
    char *save = NULL;
    char *line;
    char *ring[MAX_LOG_LINES];
    char *matched[MAX_LOG_LINES];
    int head = 0;
    int total = 0;
    int mhead = 0;
    int mtotal = 0;
    int start;
    const char *path = file != NULL ? file : o->log_file;

    if (stats) {
        char reply[1024];
        if (lg_request(o->log_socket, "V5 STATS", reply, sizeof(reply), 800) != 0) {
            fprintf(stderr, "v5ctl: log socket unreachable: %s\n", o->log_socket);
            return 1;
        }
        printf("%s\n", reply);
        return strncmp(reply, "OK", 2) == 0 ? 0 : 1;
    }
    buf = malloc(TAIL_BYTES + 1);
    if (buf == NULL) {
        return 1;
    }
    if (read_tail_lines(path, buf, TAIL_BYTES + 1, &(size_t){ 0 }) != 0) {
        fprintf(stderr, "v5ctl: cannot read log file %s\n", path);
        free(buf);
        return 1;
    }
    /* A ring, not a prefix: with short lines the 64 KiB window can hold more
     * than the old 256 slots, and printing its first 256 showed the OLDEST
     * slice of the tail. The newest line is what an operator is asking for. */
    for (line = strtok_r(buf, "\n", &save); line != NULL;
         line = strtok_r(NULL, "\n", &save)) {
        ring[head] = line;
        head = (head + 1) % MAX_LOG_LINES;
        if (total < MAX_LOG_LINES) {
            total++;
        }
    }
    for (int k = 0; k < total; k++) {
        struct lg_json *obj;
        char err[64];
        const char *lvl;
        const char *srcv;
        char *text = ring[(head - total + k + MAX_LOG_LINES) % MAX_LOG_LINES];

        obj = lg_json_parse(text, err, sizeof(err));
        if (obj == NULL || obj->type != LG_JSON_OBJ) {
            lg_json_free(obj);
            matched[mhead] = text;
            mhead = (mhead + 1) % MAX_LOG_LINES;
            if (mtotal < MAX_LOG_LINES) {
                mtotal++;
            }
            continue;
        }
        lvl = lg_json_get_str(obj, "level", "info");
        srcv = lg_json_get_str(obj, "src", "-");
        if ((level == NULL || strcmp(lvl, level) == 0) &&
            (src == NULL || strcmp(srcv, src) == 0)) {
            matched[mhead] = text;
            mhead = (mhead + 1) % MAX_LOG_LINES;
            if (mtotal < MAX_LOG_LINES) {
                mtotal++;
            }
        }
        lg_json_free(obj);
    }
    start = (limit > 0 && mtotal > limit) ? mtotal - limit : 0;
    for (int k = start; k < mtotal; k++) {
        struct lg_json *obj;
        char err[64];
        char stamp[40];
        char *text = matched[(mhead - mtotal + k + MAX_LOG_LINES) % MAX_LOG_LINES];

        obj = lg_json_parse(text, err, sizeof(err));
        if (obj == NULL || obj->type != LG_JSON_OBJ) {
            lg_json_free(obj);
            printf("%s\n", text);
            continue;
        }
        format_log_ts(obj, stamp, sizeof(stamp));
        printf("%-20s %-5s %-10s %s\n", stamp,
               lg_json_get_str(obj, "level", "info"),
               lg_json_get_str(obj, "src", "-"),
               lg_json_get_str(obj, "msg", lg_json_get_str(obj, "event", "")));
        lg_json_free(obj);
    }
    if (mtotal == 0) {
        fprintf(stderr, "v5ctl: no matching log lines in %s\n", path);
    }
    free(buf);
    return 0;
}

static int cmd_health(const struct opts *o)
{
    char *buf = malloc(TAIL_BYTES);
    struct lg_json *root;
    char err[96];

    if (buf == NULL) {
        return 1;
    }
    if (lg_read_file(o->health_file, buf, TAIL_BYTES, NULL) != 0) {
        fprintf(stderr, "v5ctl: health file unavailable: %s\n", o->health_file);
        free(buf);
        return 1;
    }
    root = lg_json_parse(buf, err, sizeof(err));
    if (root == NULL) {
        fprintf(stderr, "v5ctl: invalid health json: %s\n", err);
        free(buf);
        return 1;
    }
    if (o->json) {
        printf("%s", buf);
    } else {
        const struct lg_json *checks = lg_json_obj_get(root, "checks");
        const struct lg_json *counts = lg_json_obj_get(root, "counts");
        const struct lg_json *state = lg_json_obj_get(root, "state");
        printf("overall: %s  ts: %s  generation: %lld  age_ms: %lld\n",
               lg_json_get_str(root, "overall", "?"), lg_json_get_str(root, "ts", "-"),
               lg_json_get_int(state, "generation", 0),
               lg_json_get_int(state, "age_ms", 0));
        /* v5.health.v2: one row per check, four values (ADR-0018) - the
         * counts let an operator see "1 unknown" instead of guessing. */
        printf("counts: ok=%lld degraded=%lld down=%lld unknown=%lld\n",
               lg_json_get_int(counts, "ok", 0), lg_json_get_int(counts, "degraded", 0),
               lg_json_get_int(counts, "down", 0), lg_json_get_int(counts, "unknown", 0));
        printf("%-22s %-8s %-4s %-9s %s\n", "CHECK", "VALUE", "LVL", "SEV", "DETAIL");
        for (size_t i = 0; i < lg_json_len(checks); i++) {
            const struct lg_json *chk = lg_json_at(checks, i);
            printf("%-22s %-8s %-4s %-9s %s\n",
                   lg_json_key_at(checks, i),
                   lg_json_get_str(chk, "value", "?"),
                   lg_json_get_str(chk, "level", "-"),
                   lg_json_get_str(chk, "sev", "-"),
                   lg_json_get_str(chk, "detail", ""));
        }
    }
    lg_json_free(root);
    free(buf);
    return 0;
}

static int cmd_diag(const struct opts *o)
{
    struct lg_manifest man;
    struct lg_json *state = NULL;
    char reply[4096];
    unsigned long long free_bytes = 0;
    int state_ok;
    int log_ok;
    int super_ok;
    int problems = 0;
    int state_file_ok = read_state_snapshot(o, &state) == 0;

    state_ok = lg_ping(o->state_socket, 400) == 0;
    log_ok = lg_request(o->log_socket, "V5 PING", reply, sizeof(reply), 400) == 0 &&
             strncmp(reply, "OK", 2) == 0;
    super_ok = lg_ping(o->super_socket, 400) == 0;
    /* Copy-paste defect (audit round 3): both arms were "/", so --state-dir
     * was silently ignored when the diag reported the state filesystem. */
    (void)lg_dir_free_bytes(o->state_dir[0] ? o->state_dir : "/", &free_bytes);
    if (!state_ok || !state_file_ok) {
        problems++;
    }
    if (!log_ok) {
        problems++;
    }
    if (lg_manifest_load_dir(o->manifest_dir, &man, NULL, 0) != 0 && man.count == 0) {
        fprintf(stderr, "v5ctl: no manifests in %s\n", o->manifest_dir);
        lg_json_free(state);
        return 1;
    }
    if (o->json) {
        printf("{\"sockets\":{\"state\":%s,\"log\":%s,\"super\":%s},",
               state_ok ? "true" : "false", log_ok ? "true" : "false",
               super_ok ? "true" : "false");
        printf("\"state_file\":%s,\"free_bytes\":%llu,\"services\":{",
               state_file_ok ? "true" : "false", free_bytes);
    } else {
        printf("sockets: state=%s log=%s super=%s\n",
               state_ok ? "ok" : "down", log_ok ? "ok" : "down", super_ok ? "ok" : "down");
        printf("state file: %s  free_bytes=%llu\n", state_file_ok ? "ok" : "missing", free_bytes);
        printf("%-14s %-9s %-7s %s\n", "SERVICE", "MATCHES", "LEVEL", "PIDS");
    }
    for (int i = 0; i < man.count; i++) {
        struct lg_cmdline want;
        pid_t pids[8];
        int total = 0;
        char pidlist[128];
        const char *level;

        lg_service_cmdline(&man.svc[i], &want);
        (void)lg_proc_scan(&want, pids, 8, &total, NULL, 0);
        pidlist[0] = '\0';
        for (int k = 0; k < total && k < 8; k++) {
            char one[24];
            snprintf(one, sizeof(one), "%s%ld", k > 0 ? "," : "", (long)pids[k]);
            strncat(pidlist, one, sizeof(pidlist) - strlen(pidlist) - 1);
        }
        {
            int is_oneshot = (man.svc[i].respawn == LG_RESPAWN_NEVER);
            if (is_oneshot) {
                level = total <= 1 ? "ok" : "critical";
                if (total > 1) {
                    problems++;
                }
            } else {
                level = total == 1 ? "ok" : (total == 0 ? (man.svc[i].required ? "critical" : "degraded") : "critical");
                if (total != 1) {
                    problems++;
                }
            }
        }
        if (o->json) {
            printf("%s\"%s\":{\"matches\":%d,\"level\":\"%s\",\"pids\":\"%s\"}",
                   i > 0 ? "," : "", man.svc[i].name, total, level, pidlist);
        } else {
            printf("%-14s %-9d %-7s %s\n", man.svc[i].name, total, level, pidlist);
        }
    }
    if (o->json) {
        printf("},\"problems\":%d}\n", problems);
    } else if (state != NULL) {
        printf("generation=%lld boot_id=%s\n", lg_json_get_int(state, "generation", 0),
               lg_json_get_str(state, "boot_id", ""));
    }
    lg_json_free(state);
    return problems == 0 ? 0 : 1;
}

static int cmd_config(const struct opts *o, int argc, char **argv)
{
    char err[220];
    struct v5_cfg_doc doc;
    const char *sub = argc > 0 ? argv[0] : "show";

    v5_cfg_init_doc(&doc);
    if (strcmp(sub, "backup") == 0) {
        v5_cfg_free_doc(&doc);
        if (v5_cfg_backup(o->config_file, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5ctl: %s\n", err);
            return 1;
        }
        printf("OK backup\n");
        return 0;
    }
    if (strcmp(sub, "restore") == 0) {
        v5_cfg_free_doc(&doc);
        if (v5_cfg_restore(o->config_file, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5ctl: %s\n", err);
            return 1;
        }
        printf("OK restore\n");
        return 0;
    }
    if (v5_cfg_load(o->config_file, &doc, err, sizeof(err)) < 0) {
        fprintf(stderr, "v5ctl: %s\n", err);
        v5_cfg_free_doc(&doc);
        return 1;
    }
    if (strcmp(sub, "show") == 0) {
        struct lg_buf b;
        lg_buf_init(&b);
        (void)lg_json_serialize(doc.data, &b);
        printf("%s\n", lg_buf_cstr(&b));
        lg_buf_free(&b);
    } else if (strcmp(sub, "get") == 0 && argc >= 2) {
        const struct lg_json *node = v5_cfg_get_node(&doc, argv[1]);
        struct lg_buf b;
        if (node == NULL) {
            fprintf(stderr, "v5ctl: key not found: %s\n", argv[1]);
            v5_cfg_free_doc(&doc);
            return 1;
        }
        if (node->type == LG_JSON_STR) {
            printf("%s\n", node->str);
        } else {
            lg_buf_init(&b);
            (void)lg_json_serialize(node, &b);
            printf("%s\n", lg_buf_cstr(&b));
            lg_buf_free(&b);
        }
    } else if (strcmp(sub, "set") == 0 && argc >= 3) {
        if (v5_cfg_set_text(&doc, argv[1], argv[2], err, sizeof(err)) != 0 ||
            v5_cfg_save(o->config_file, &doc, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5ctl: %s\n", err);
            v5_cfg_free_doc(&doc);
            return 1;
        }
        printf("OK\n");
    } else if (strcmp(sub, "delete") == 0 && argc >= 2) {
        if (v5_cfg_delete(&doc, argv[1], err, sizeof(err)) != 0 ||
            v5_cfg_save(o->config_file, &doc, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5ctl: %s\n", err);
            v5_cfg_free_doc(&doc);
            return 1;
        }
        printf("OK\n");
    } else if (strcmp(sub, "validate") == 0) {
        if (v5_cfg_validate(&doc, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5ctl: %s\n", err);
            v5_cfg_free_doc(&doc);
            return 1;
        }
        printf("OK version=%llu\n", doc.version);
    } else {
        fprintf(stderr, "v5ctl: unknown config subcommand\n");
        v5_cfg_free_doc(&doc);
        return 2;
    }
    v5_cfg_free_doc(&doc);
    return 0;
}

int main(int argc, char **argv)
{
    struct opts o;
    const char *command = NULL;
    char *rest[8];
    int nrest = 0;
    int limit = 20;
    int stats = 0;
    const char *level = NULL;
    const char *src = NULL;
    const char *file = NULL;

    memset(&o, 0, sizeof(o));
    o.state_dir = "/run/v5";
    o.state_socket = "/run/v5/state.sock";
    o.super_socket = "/run/v5/super.sock";
    o.log_socket = "/run/v5/log.sock";
    o.manifest_dir = "/etc/v5/services";
    o.log_file = "/data/v5/logs/messages.log";
    o.config_file = "/data/v5/cfg/v5.json";
    o.health_file = "/run/v5/health.json";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            o.state_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            o.state_socket = argv[++i];
        } else if (strcmp(argv[i], "--super-socket") == 0 && i + 1 < argc) {
            o.super_socket = argv[++i];
        } else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc) {
            o.log_socket = argv[++i];
        } else if (strcmp(argv[i], "--manifest-dir") == 0 && i + 1 < argc) {
            o.manifest_dir = argv[++i];
        } else if (strcmp(argv[i], "--log-file") == 0 && i + 1 < argc) {
            o.log_file = argv[++i];
        } else if (strcmp(argv[i], "--config-file") == 0 && i + 1 < argc) {
            o.config_file = argv[++i];
        } else if (strcmp(argv[i], "--health-file") == 0 && i + 1 < argc) {
            o.health_file = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            o.json = 1;
        } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            limit = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--stats") == 0) {
            stats = 1;
        } else if (strcmp(argv[i], "--level") == 0 && i + 1 < argc) {
            level = argv[++i];
        } else if (strcmp(argv[i], "--src") == 0 && i + 1 < argc) {
            src = argv[++i];
        } else if (strcmp(argv[i], "--file") == 0 && i + 1 < argc) {
            file = argv[++i];
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("v5ctl 0.2.0\n");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else if (command == NULL) {
            command = argv[i];
        } else if (nrest < 8) {
            rest[nrest++] = argv[i];
        }
    }
    if (command == NULL) {
        usage(argv[0]);
        return 2;
    }
    if (strcmp(command, "version") == 0) {
        printf("v5ctl 0.2.0 (schema v5.state.v1)\n");
        return 0;
    }
    if (strcmp(command, "status") == 0) {
        return cmd_status(&o);
    }
    if (strcmp(command, "restart") == 0) {
        return cmd_super(&o, "RESTART", nrest > 0 ? rest[0] : NULL);
    }
    if (strcmp(command, "stop") == 0) {
        return cmd_super(&o, "STOP", nrest > 0 ? rest[0] : NULL);
    }
    if (strcmp(command, "start") == 0) {
        return cmd_super(&o, "START", nrest > 0 ? rest[0] : NULL);
    }
    if (strcmp(command, "logs") == 0) {
        return cmd_logs(&o, limit, level, src, file, stats);
    }
    if (strcmp(command, "health") == 0) {
        return cmd_health(&o);
    }
    if (strcmp(command, "logline") == 0) {
        if (nrest < 1) {
            fprintf(stderr, "v5ctl: logline needs a message\n");
            return 2;
        }
        if (lg_log_line(o.log_socket, src != NULL ? src : "v5ctl",
                        level != NULL ? level : "info", rest[0], 800) != 0) {
            fprintf(stderr, "v5ctl: log socket write failed: %s\n", o.log_socket);
            return 1;
        }
        printf("OK\n");
        return 0;
    }
    if (strcmp(command, "config") == 0) {
        return cmd_config(&o, nrest, rest);
    }
    if (strcmp(command, "diag") == 0) {
        return cmd_diag(&o);
    }
    fprintf(stderr, "v5ctl: unknown command %s\n", command);
    return 2;
}
