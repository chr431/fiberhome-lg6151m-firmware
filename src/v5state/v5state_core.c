/* v5state - schema v1 core: fact table, migration, publish, line protocol. */
#define _GNU_SOURCE
#include "v5state.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const sections[V5_STATE_SECTIONS] = {
    "services", "network", "wifi", "modem", "health"
};

static void read_boot_id(char *out, size_t outsz)
{
    char buf[128];

    out[0] = '\0';
    if (lg_read_file("/proc/sys/kernel/random/boot_id", buf, sizeof(buf), NULL) == 0) {
        buf[strcspn(buf, "\r\n")] = '\0';
        snprintf(out, outsz, "%.63s", buf);
    }
    if (out[0] == '\0') {
        snprintf(out, outsz, "unknown");
    }
}

void v5_state_init(struct v5_state *st)
{
    if (st == NULL) {
        return;
    }
    memset(st, 0, sizeof(*st));
    read_boot_id(st->boot_id, sizeof(st->boot_id));
}

int v5_state_key_valid(const char *key)
{
    size_t n;

    if (key == NULL || key[0] < 'a' || key[0] > 'z') {
        return 0;
    }
    n = strlen(key);
    if (n == 0 || n >= V5_STATE_KEY_MAX) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = key[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.')) {
            return 0;
        }
    }
    return 1;
}

static int fact_index(const struct v5_state *st, const char *key)
{
    for (size_t i = 0; i < st->count; i++) {
        if (strcmp(st->facts[i].key, key) == 0) {
            return (int)i;
        }
    }
    return -1;
}

const char *v5_state_get(const struct v5_state *st, const char *key)
{
    int idx;
    if (st == NULL || key == NULL) {
        return NULL;
    }
    idx = fact_index(st, key);
    return idx < 0 ? NULL : st->facts[idx].value;
}

/* A refusal is content of the published document (rejected/error), so it is
 * news: v5health re-parses state.json only when the generation moves
 * (ADR-0033), and an alarm nobody re-reads is the silence audit A3 named. */
static void note_rejection(struct v5_state *st)
{
    st->rejected++;
    st->dirty = 1;
    st->generation++;
}

/* The command name of the process that sent this line, from /proc. The pid
 * alone is a number in a rotating space: the box was rebooted by the time
 * anyone read it, and the top of the process table had moved three times. */
static void peer_name(int pid, char *out, size_t outsz)
{
    char path[48];
    ssize_t n;
    int fd;

    out[0] = '\0';
    if (pid <= 0) {
        return;
    }
    (void)snprintf(path, sizeof(path), "/proc/%d/comm", pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return;
    }
    n = read(fd, out, outsz - 1);
    (void)close(fd);
    if (n <= 0) {
        out[0] = '\0';
        return;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) {
        out[--n] = '\0';
    }
}

/* One refused wire line, once per boot, for the next person who reads a
 * rejected count and cannot name the producer: on 2026-11-22 the bus refused
 * five writes a second with "invalid-key:1" and no counter in the world said
 * whose key it was. The line does, and the peer that sent it does - the
 * 1851st refusal that day came from v5super, whose publish arrays were one
 * facet short (see v5super.c), and the pid would have said so in a minute. */
static void note_refused_line(struct v5_state *st, const char *line)
{
    static int done;
    struct stat sb;
    char name[64];
    int fd;

    if (done) {
        return;
    }
    fd = open("/run/v5/state.refused", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        return;
    }
    if (fstat(fd, &sb) == 0 && sb.st_size < 4096) {
        peer_name(st->peer_pid, name, sizeof(name));
        if (st->peer_pid > 0) {
            (void)dprintf(fd, "pid=%d comm=%s line=%s\n", st->peer_pid,
                          name[0] != '\0' ? name : "?", line);
        } else {
            (void)dprintf(fd, "%s\n", line);
        }
    }
    (void)close(fd);
    done = 1;
}

int v5_state_set(struct v5_state *st, const char *key, const char *value)
{
    int idx;
    size_t vlen;

    if (st == NULL || !v5_state_key_valid(key) || value == NULL) {
        if (st != NULL) {
            note_rejection(st);
        }
        return -1;
    }
    vlen = strlen(value);
    if (vlen >= V5_STATE_VALUE_MAX) {
        note_rejection(st);
        return -1;
    }
    idx = fact_index(st, key);
    if (idx < 0) {
        if (st->count >= V5_STATE_MAX_FACTS) {
            note_rejection(st);
            /* Name the key that was refused: STATS carries last_error, and a
             * saturated table that only counts tells nobody what it lost. */
            snprintf(st->last_error, sizeof st->last_error, "full:%s", key);
            return -1;
        }
        idx = (int)st->count++;
        snprintf(st->facts[idx].key, sizeof(st->facts[idx].key), "%s", key);
    }
    if (strcmp(st->facts[idx].value, value) != 0) {
        snprintf(st->facts[idx].value, sizeof(st->facts[idx].value), "%s", value);
        st->last_change_ms = lg_mono_ms();
        st->dirty = 1;
        /* generation counts content, not traffic (ADR-0033): the health plane
         * keys its snapshot re-parse off this number, and a re-SET of the
         * value already stored is not news. */
        st->generation++;
    }
    return 0;
}

int v5_state_del(struct v5_state *st, const char *key)
{
    int idx;

    if (st == NULL || key == NULL) {
        return -1;
    }
    idx = fact_index(st, key);
    if (idx < 0) {
        return -1;
    }
    for (size_t i = (size_t)idx + 1; i < st->count; i++) {
        st->facts[i - 1] = st->facts[i];
    }
    st->count--;
    st->last_change_ms = lg_mono_ms();
    st->dirty = 1;
    st->generation++;
    return 0;
}

static int fact_cmp(const void *a, const void *b)
{
    const struct v5_fact *fa = a;
    const struct v5_fact *fb = b;
    return strcmp(fa->key, fb->key);
}

/* ---------------------------------------------------------------- migration */

static void flatten_into(struct v5_state *st, const struct lg_json *obj, const char *prefix)
{
    if (obj == NULL || obj->type != LG_JSON_OBJ) {
        return;
    }
    for (size_t i = 0; i < lg_json_len(obj); i++) {
        const char *key = lg_json_key_at(obj, i);
        const struct lg_json *val = lg_json_at(obj, i);
        char path[V5_STATE_KEY_MAX];
        if (key == NULL || val == NULL) {
            continue;
        }
        if (prefix != NULL && prefix[0] != '\0') {
            if (snprintf(path, sizeof(path), "%s.%s", prefix, key) >= (int)sizeof(path)) {
                continue;
            }
        } else {
            snprintf(path, sizeof(path), "%s", key);
        }
        if (val->type == LG_JSON_OBJ) {
            flatten_into(st, val, path);
        } else if (val->type == LG_JSON_STR) {
            (void)v5_state_set(st, path, val->str);
        } else if (val->type == LG_JSON_NUM) {
            char num[32];
            snprintf(num, sizeof(num), "%lld", (long long)val->num);
            (void)v5_state_set(st, path, num);
        } else if (val->type == LG_JSON_BOOL) {
            (void)v5_state_set(st, path, val->boolean ? "true" : "false");
        }
    }
}

int v5_state_load(struct v5_state *st, const char *path)
{
    char *body;
    struct lg_json *root;
    char err[128];
    unsigned long long generation = 0;
    const struct lg_json *facts;

    if (st == NULL) {
        return -1;
    }
    if (path == NULL) {
        return -1;
    }
    body = malloc(65536);
    if (body == NULL) {
        return -1;
    }
    if (lg_read_file(path, body, 65536, NULL) != 0) {
        free(body);
        return -1; /* absent state is normal: generation starts at 0 */
    }
    root = lg_json_parse(body, err, sizeof(err));
    free(body);
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        snprintf(st->last_error, sizeof(st->last_error), "state load: %.100s", err);
        return -1;
    }
    generation = (unsigned long long)lg_json_get_int(root, "generation", 0);
    {
        const char *boot = lg_json_get_str(root, "boot_id", NULL);
        if (boot != NULL && boot[0] != '\0') {
            snprintf(st->boot_id, sizeof(st->boot_id), "%.63s", boot);
        }
    }
    facts = lg_json_obj_get(root, "facts");
    if (facts != NULL && facts->type == LG_JSON_OBJ) {
        flatten_into(st, facts, "");
    }
    for (int s = 0; s < V5_STATE_SECTIONS; s++) {
        const struct lg_json *sec = lg_json_obj_get(root, sections[s]);
        if (sec != NULL && sec->type == LG_JSON_OBJ) {
            flatten_into(st, sec, sections[s]);
        }
    }
    st->generation = generation;
    st->dirty = 0;
    lg_json_free(root);
    return 0;
}

/* ------------------------------------------------------------- serialization */

static int put_segment(struct lg_buf *b, const char *key, size_t seglen)
{
    char seg[V5_STATE_KEY_MAX];
    if (seglen >= sizeof(seg)) {
        return -1;
    }
    memcpy(seg, key, seglen);
    seg[seglen] = '\0';
    return lg_buf_put_json_string(b, seg);
}

static int emit_level(struct lg_buf *b, const char *const *keys, const char *const *vals,
                      size_t n, size_t skip)
{
    size_t i = 0;
    int first = 1;

    while (i < n) {
        const char *key = keys[i] + skip;
        const char *dot = strchr(key, '.');
        size_t seglen = dot == NULL ? strlen(key) : (size_t)(dot - key);
        size_t j = i + 1;
        int has_children = 0;

        while (j < n) {
            const char *next = keys[j] + skip;
            if (strncmp(next, key, seglen) != 0 || next[seglen] != '.') {
                break;
            }
            has_children = 1;
            j++;
        }
        if (seglen == 0) {
            i = j > i ? j : i + 1;
            continue;
        }
        if (!first && lg_buf_putc(b, ',') != 0) {
            return -1;
        }
        first = 0;
        if (put_segment(b, key, seglen) != 0) {
            return -1;
        }
        if (dot == NULL && !has_children) {
            if (lg_buf_putc(b, ':') != 0 || lg_buf_put_json_string(b, vals[i]) != 0) {
                return -1;
            }
            i = j;
            continue;
        }
        if (lg_buf_putc(b, ':') != 0 || lg_buf_putc(b, '{') != 0) {
            return -1;
        }
        if (emit_level(b, keys + i, vals + i, j - i, skip + seglen + 1) != 0) {
            return -1;
        }
        if (lg_buf_putc(b, '}') != 0) {
            return -1;
        }
        i = j;
    }
    return 0;
}

static int emit_section(struct lg_buf *b, const struct v5_state *st, const char *name)
{
    const char *keys[V5_STATE_MAX_FACTS];
    const char *vals[V5_STATE_MAX_FACTS];
    size_t plen = strlen(name);
    size_t n = 0;

    if (lg_buf_putc(b, '{') != 0) {
        return -1;
    }
    for (size_t i = 0; i < st->count; i++) {
        const char *k = st->facts[i].key;
        if (strncmp(k, name, plen) != 0 || k[plen] != '.') {
            continue;
        }
        keys[n] = k;
        vals[n] = st->facts[i].value;
        n++;
    }
    if (emit_level(b, keys, vals, n, plen + 1) != 0) {
        return -1;
    }
    return lg_buf_putc(b, '}');
}

int v5_state_serialize(const struct v5_state *st, struct lg_buf *out)
{
    char now[32];
    char boot[128];

    if (st == NULL || out == NULL) {
        return -1;
    }
    lg_iso8601(now, sizeof(now));
    if (lg_json_escape(st->boot_id, boot, sizeof(boot)) < 0) {
        snprintf(boot, sizeof(boot), "unknown");
    }
    if (lg_buf_putf(out, "{\"schema\":\"%s\",\"boot_id\":\"%s\",\"generation\":%llu,",
                    V5_STATE_SCHEMA, boot, st->generation) != 0 ||
        lg_buf_putf(out, "\"ts\":\"%s\",\"ts_ms\":%llu,\"updated_at\":\"%s\",",
                    now, lg_now_ms(), now) != 0 ||
        lg_buf_putf(out, "\"publish_us\":%llu,\"rejected\":%llu,\"facts\":{",
                    st->last_publish_us, st->rejected) != 0) {
        return -1;
    }
    {
        int first = 1;
        for (size_t i = 0; i < st->count; i++) {
            if (!first && lg_buf_putc(out, ',') != 0) {
                return -1;
            }
            first = 0;
            if (lg_buf_put_json_string(out, st->facts[i].key) != 0 ||
                lg_buf_putc(out, ':') != 0 ||
                lg_buf_put_json_string(out, st->facts[i].value) != 0) {
                return -1;
            }
        }
    }
    if (lg_buf_putc(out, '}') != 0) {
        return -1;
    }
    for (int s = 0; s < V5_STATE_SECTIONS; s++) {
        if (lg_buf_putc(out, ',') != 0 ||
            lg_buf_put_json_string(out, sections[s]) != 0 ||
            lg_buf_putc(out, ':') != 0) {
            return -1;
        }
        if (emit_section(out, st, sections[s]) != 0) {
            return -1;
        }
    }
    /* The bus's own refusals travel with the facts, so a reader that never
     * looks at STATS can still see them (audit A3). The field empties on the
     * next successful publish; the count does not. */
    if (lg_buf_putf(out, ",\"error\":") != 0 ||
        lg_buf_put_json_string(out, st->last_error) != 0) {
        return -1;
    }
    return lg_buf_putc(out, '}');
}

int v5_state_publish(struct v5_state *st, const char *dir, const char *name)
{
    struct lg_buf buf;
    unsigned long long start;
    int rc;

    if (st == NULL || dir == NULL || name == NULL) {
        return -1;
    }
    /* keep the compatibility map and sections deterministic */
    qsort(st->facts, st->count, sizeof(st->facts[0]), fact_cmp);
    lg_buf_init(&buf);
    start = lg_mono_ms();
    if (v5_state_serialize(st, &buf) != 0) {
        lg_buf_free(&buf);
        snprintf(st->last_error, sizeof(st->last_error), "serialize failed");
        return -1;
    }
    if (lg_buf_putc(&buf, '\n') != 0) {
        lg_buf_free(&buf);
        return -1;
    }
    rc = lg_atomic_write(dir, name, lg_buf_cstr(&buf), buf.len);
    st->last_publish_us = (lg_mono_ms() - start) * 1000ULL;
    if (rc == 0) {
        st->publishes++;
        st->last_publish_ms = lg_mono_ms();
        st->dirty = 0;
        st->last_error[0] = '\0';
    } else {
        snprintf(st->last_error, sizeof(st->last_error), "publish: %s", strerror(errno));
    }
    lg_buf_free(&buf);
    return rc;
}

/* ---------------------------------------------------------------- protocol */

static void stats_json(const struct v5_state *st, char *out, size_t outsz)
{
    snprintf(out, outsz,
             "{\"schema\":\"%s\",\"generation\":%llu,\"facts\":%zu,\"publishes\":%llu,"
             "\"publish_us\":%llu,\"last_publish_ms\":%llu,\"rejected\":%llu,"
             "\"boot_id\":\"%s\",\"error\":\"%s\"}",
             V5_STATE_SCHEMA, st->generation, st->count, st->publishes,
             st->last_publish_us, st->last_publish_ms, st->rejected,
             st->boot_id, st->last_error);
}

int v5_state_handle_line(struct v5_state *st, const char *line,
                         char *reply, size_t replysz,
                         const char *dir, const char *name)
{
    if (st == NULL || line == NULL || reply == NULL || replysz == 0) {
        return 0;
    }
    if (strcmp(line, "PING") == 0) {
        snprintf(reply, replysz, "OK");
        return 1;
    }
    if (strcmp(line, "QUIT") == 0) {
        snprintf(reply, replysz, "BYE");
        return 0;
    }
    if (strncmp(line, "SET ", 4) == 0) {
        const char *eq = strchr(line + 4, '=');
        char key[V5_STATE_KEY_MAX];
        size_t klen;
        if (eq == NULL) {
            snprintf(reply, replysz, "ERR syntax");
            return 1;
        }
        klen = (size_t)(eq - (line + 4));
        if (klen == 0 || klen >= sizeof(key)) {
            note_rejection(st);
            snprintf(reply, replysz, "ERR key");
            return 1;
        }
        memcpy(key, line + 4, klen);
        key[klen] = '\0';
        if (!v5_state_key_valid(key)) {
            /* The line protocol refuses before the table sees the write, so
             * this path has to record the refusal itself (audit A3). */
            note_rejection(st);
            note_refused_line(st, line);
            snprintf(st->last_error, sizeof st->last_error, "invalid-key:%.96s", key);
            snprintf(reply, replysz, "ERR key");
            return 1;
        }
        if (v5_state_set(st, key, eq + 1) != 0) {
            snprintf(reply, replysz, "ERR fact");
            return 1;
        }
        snprintf(reply, replysz, "OK %llu", st->generation);
        return 1;
    }
    if (strncmp(line, "GET ", 4) == 0) {
        const char *value = v5_state_get(st, line + 4);
        if (value == NULL) {
            snprintf(reply, replysz, "ERR absent");
        } else {
            snprintf(reply, replysz, "OK %s", value);
        }
        return 1;
    }
    if (strncmp(line, "DEL ", 4) == 0) {
        if (v5_state_del(st, line + 4) != 0) {
            snprintf(reply, replysz, "ERR absent");
            return 1;
        }
        snprintf(reply, replysz, "OK %llu", st->generation);
        return 1;
    }
    if (strcmp(line, "DUMP") == 0) {
        snprintf(reply, replysz, "OK %llu %zu", st->generation, st->count);
        return 1;
    }
    if (strcmp(line, "STATS") == 0) {
        char stats[640];
        stats_json(st, stats, sizeof(stats));
        snprintf(reply, replysz, "OK %s", stats);
        return 1;
    }
    if (strcmp(line, "STATE") == 0) {
        struct lg_buf buf;
        int ok;
        lg_buf_init(&buf);
        ok = v5_state_serialize(st, &buf);
        if (ok == 0) {
            if (buf.len + 4 < replysz) {
                snprintf(reply, replysz, "OK %s", lg_buf_cstr(&buf));
            } else {
                snprintf(reply, replysz, "ERR too large");
            }
        } else {
            snprintf(reply, replysz, "ERR serialize");
        }
        lg_buf_free(&buf);
        return 1;
    }
    if (strcmp(line, "PUBLISH") == 0) {
        if (v5_state_publish(st, dir, name) != 0) {
            snprintf(reply, replysz, "ERR persist");
        } else {
            snprintf(reply, replysz, "OK %llu %llu", st->generation, st->last_publish_us);
        }
        return 1;
    }
    snprintf(reply, replysz, "ERR command");
    return 1;
}
