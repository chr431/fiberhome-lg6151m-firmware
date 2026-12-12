/* v5web upstream adapters. */
#define _POSIX_C_SOURCE 200809L
#include "upstream.h"

#include "v5cfg.h"
#include "lg_ipc.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_TAIL_BYTES (128 * 1024)
#define LAG_ROTATE_BYTES (4 * 1024 * 1024)

static long long file_age_ms(const char *path)
{
    struct stat st;
    unsigned long long now = lg_now_ms();
    if (stat(path, &st) != 0) {
        return -1;
    }
    {
        unsigned long long mt = (unsigned long long)st.st_mtime * 1000ULL;
        return now >= mt ? (long long)(now - mt) : 0;
    }
}

int up_json_file(const char *path, struct lg_buf *out, long long *age_ms, char *err,
                 size_t errsz)
{
    char *raw = malloc(V5WEB_JSON_MAX + 1);
    size_t len = 0;
    struct lg_json *doc;
    char jerr[96];

    if (age_ms != NULL) {
        *age_ms = -1;
    }
    if (raw == NULL) {
        snprintf(err, errsz, "out of memory");
        return -1;
    }
    if (lg_read_file(path, raw, V5WEB_JSON_MAX + 1, &len) != 0) {
        snprintf(err, errsz, "cannot read %s: %s", path, strerror(errno));
        free(raw);
        return -1;
    }
    raw[len] = '\0';
    doc = lg_json_parse(raw, jerr, sizeof(jerr));
    free(raw);
    if (doc == NULL) {
        snprintf(err, errsz, "%s: %s", path, jerr);
        return -1;
    }
    if (lg_json_serialize(doc, out) != 0) {
        lg_json_free(doc);
        snprintf(err, errsz, "cannot serialize %s", path);
        return -1;
    }
    lg_json_free(doc);
    if (age_ms != NULL) {
        *age_ms = file_age_ms(path);
    }
    return 0;
}

/* Read one line without ever taking a byte past its terminator.
 *
 * lg_recv_line() may over-read into its caller's buffer and discard the rest,
 * which is harmless for a one-line reply and fatal for the "OK <len>" + body
 * shape v5netd uses: measured on the box 2026-11-19, STATUS arrived as
 * "truncated reply" while DUMP worked, purely by packet timing. */
static int read_line_exact(int fd, char *out, size_t outsz, int timeout_ms)
{
    size_t used = 0;
    unsigned long long deadline = lg_mono_ms() + (unsigned long long)timeout_ms;

    if (out == NULL || outsz == 0) {
        return -1;
    }
    while (used + 1 < outsz) {
        struct pollfd pfd;
        unsigned long long now = lg_mono_ms();
        int rc;
        ssize_t n;
        char c;

        if (now >= deadline) {
            return -1;
        }
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        rc = poll(&pfd, 1, (int)(deadline - now));
        if (rc <= 0) {
            return -1;
        }
        n = recv(fd, &c, 1, 0);
        if (n != 1) {
            return -1;
        }
        if (c == '\n') {
            if (used > 0 && out[used - 1] == '\r') {
                used--;
            }
            out[used] = '\0';
            return 0;
        }
        out[used++] = c;
    }
    return -1;
}

static int read_exact(int fd, char *buf, size_t len, int timeout_ms)
{
    size_t got = 0;
    unsigned long long deadline = lg_mono_ms() + (unsigned long long)timeout_ms;
    while (got < len) {
        struct pollfd p;
        int rc;
        unsigned long long left;
        if (lg_mono_ms() >= deadline) {
            return -1;
        }
        left = deadline - lg_mono_ms();
        p.fd = fd;
        p.events = POLLIN;
        p.revents = 0;
        rc = poll(&p, 1, (int)left);
        if (rc <= 0) {
            return -1;
        }
        {
            ssize_t n = read(fd, buf + got, len - got);
            if (n <= 0) {
                return -1;
            }
            got += (size_t)n;
        }
    }
    return 0;
}

int up_unix_json_timeout(const char *sock, const char *verb, struct lg_buf *out, char *err,
                         size_t errsz, int reply_timeout_ms)
{
    int fd;
    char line[160];
    char serr[96];
    long len;
    char *body;

    if (sock == NULL || sock[0] == '\0') {
        snprintf(err, errsz, "no socket configured");
        return -1;
    }
    fd = lg_unix_connect(sock, 500, serr, sizeof(serr));
    if (fd < 0) {
        snprintf(err, errsz, "%s: %s", sock, serr);
        return -1;
    }
    if (lg_send_line(fd, verb) != 0) {
        snprintf(err, errsz, "send failed");
        (void)close(fd);
        return -1;
    }
    if (read_line_exact(fd, line, sizeof(line), reply_timeout_ms > 0 ? reply_timeout_ms : 800) != 0) {
        snprintf(err, errsz, "no reply");
        (void)close(fd);
        return -1;
    }
    if (strncmp(line, "OK ", 3) != 0) {
        snprintf(err, errsz, "%s", line);
        (void)close(fd);
        return -1;
    }
    len = atol(line + 3);
    if (len <= 0 || len > V5WEB_JSON_MAX) {
        snprintf(err, errsz, "bad length %ld", len);
        (void)close(fd);
        return -1;
    }
    body = malloc((size_t)len + 1);
    if (body == NULL) {
        snprintf(err, errsz, "out of memory");
        (void)close(fd);
        return -1;
    }
    if (read_exact(fd, body, (size_t)len, 1500) != 0) {
        snprintf(err, errsz, "truncated reply");
        free(body);
        (void)close(fd);
        return -1;
    }
    (void)close(fd);
    body[len] = '\0';
    if (lg_buf_puts(out, body) != 0) {
        free(body);
        snprintf(err, errsz, "out of memory");
        return -1;
    }
    free(body);
    return 0;
}

int up_unix_json(const char *sock, const char *verb, struct lg_buf *out, char *err,
                 size_t errsz)
{
    return up_unix_json_timeout(sock, verb, out, err, errsz, 800);
}

int up_unix_line(const char *sock, const char *line, char *out, size_t outsz, int timeout_ms)
{
    char serr[96];
    int fd = lg_unix_connect(sock, timeout_ms, serr, sizeof(serr));
    if (fd < 0) {
        return -1;
    }
    if (lg_send_line(fd, line) != 0) {
        (void)close(fd);
        return -1;
    }
    if (lg_recv_line(fd, out, outsz, timeout_ms) != 0) {
        (void)close(fd);
        return -1;
    }
    (void)close(fd);
    return 0;
}

static int name_ok(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n > 64) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                 c == '_' || c == '-' || c == '.';
        if (!ok) {
            return 0;
        }
    }
    return strstr(name, "..") == NULL;
}

static int tail_lines(const char *path, int want, struct lg_buf *out,
                      char *err, size_t errsz)
{
    int fd;
    struct stat st;
    char *buf;
    size_t len;
    size_t start = 0;
    size_t pos;
    int first = 1;

    if (want <= 0) {
        want = 1;
    }
    if (want > 500) {
        want = 500;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errsz, "cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 64 * 1024 * 1024) {
        snprintf(err, errsz, "%s is not a readable regular file", path);
        (void)close(fd);
        return -1;
    }
    len = (size_t)st.st_size;
    start = len > LOG_TAIL_BYTES ? len - LOG_TAIL_BYTES : 0;
    buf = malloc(len - start + 1);
    if (buf == NULL) {
        snprintf(err, errsz, "out of memory");
        (void)close(fd);
        return -1;
    }
    if (lseek(fd, (off_t)start, SEEK_SET) < 0 ||
        read(fd, buf, len - start) != (ssize_t)(len - start)) {
        snprintf(err, errsz, "cannot read %s", path);
        free(buf);
        (void)close(fd);
        return -1;
    }
    (void)close(fd);
    buf[len - start] = '\0';
    /* Walk back from the end, counting line ends, to find where the tail starts. */
    {
        int seen = 0;
        pos = 0;
        for (size_t i = len - start; i > 0; i--) {
            if (buf[i - 1] == '\n') {
                seen++;
                if (seen > want) {
                    pos = i;
                    break;
                }
            }
        }
    }
    if (lg_buf_putc(out, '[') != 0) {
        free(buf);
        return -1;
    }
    {
        char *p = buf + pos;
        while (p != NULL && *p != '\0') {
            char *nl = strchr(p, '\n');
            if (nl != NULL) {
                *nl = '\0';
            }
            if (*p != '\0') {
                if (!first && lg_buf_putc(out, ',') != 0) {
                    free(buf);
                    return -1;
                }
                first = 0;
                if (lg_buf_put_json_string(out, p) != 0) {
                    free(buf);
                    return -1;
                }
            }
            p = nl != NULL ? nl + 1 : NULL;
        }
    }
    lg_buf_putc(out, ']');
    free(buf);
    return 0;
}

int up_log_tail(const char *dir, const char *file, int n, struct lg_buf *out, char *err,
                size_t errsz)
{
    char path[512];
    if (!name_ok(file)) {
        snprintf(err, errsz, "file name refused");
        return -1;
    }
    if (lg_path_join(path, sizeof(path), dir, file) != 0) {
        snprintf(err, errsz, "path too long");
        return -1;
    }
    return tail_lines(path, n, out, err, errsz);
}

int up_incident_tail(const char *path, int n, struct lg_buf *out, char *err, size_t errsz)
{
    return tail_lines(path, n, out, err, errsz);
}

int up_lease_tail(const char *path, int n, struct lg_buf *out, char *err, size_t errsz)
{
    char *buf;
    size_t len = 0;
    int fd;
    struct stat st;
    int first = 1;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errsz, "no lease file");
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 256 * 1024) {
        (void)close(fd);
        snprintf(err, errsz, "lease file refused");
        return -1;
    }
    buf = malloc((size_t)st.st_size + 1);
    if (buf == NULL) {
        (void)close(fd);
        snprintf(err, errsz, "out of memory");
        return -1;
    }
    if (read(fd, buf, (size_t)st.st_size) != (ssize_t)st.st_size) {
        free(buf);
        (void)close(fd);
        snprintf(err, errsz, "lease read failed");
        return -1;
    }
    (void)close(fd);
    len = (size_t)st.st_size;
    buf[len] = '\0';
    lg_buf_putc(out, '[');
    {
        char *save = NULL;
        char *line = strtok_r(buf, "\n", &save);
        while (line != NULL) {
            unsigned long long expiry = 0;
            char mac[32], ip[64], host[128], cid[128];
            mac[0] = ip[0] = host[0] = cid[0] = '\0';
            if (sscanf(line, "%llu %31s %63s %127s %127s", &expiry, mac, ip, host, cid) >= 3) {
                if (!first) {
                    lg_buf_putc(out, ',');
                }
                first = 0;
                lg_buf_puts(out, "{\"expiry\":");
                lg_buf_put_json_int(out, (long long)expiry);
                lg_buf_puts(out, ",\"mac\":");
                lg_buf_put_json_string(out, mac);
                lg_buf_puts(out, ",\"ip\":");
                lg_buf_put_json_string(out, ip);
                lg_buf_puts(out, ",\"host\":");
                lg_buf_put_json_string(out, host);
                lg_buf_puts(out, ",\"client_id\":");
                lg_buf_put_json_string(out, cid);
                lg_buf_putc(out, '}');
            }
            line = strtok_r(NULL, "\n", &save);
        }
    }
    lg_buf_putc(out, ']');
    free(buf);
    (void)n;
    return 0;
}

/* ---- the uplink plugin's status ------------------------------------- */

static void conf_key(const char *path, const char *key, char *out, size_t outsz)
{
    char buf[4096];
    size_t len = 0;
    char *save = NULL;
    out[0] = '\0';
    if (lg_read_file(path, buf, sizeof(buf), &len) != 0) {
        return;
    }
    buf[len] = '\0';
    for (char *line = strtok_r(buf, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
        char *eq;
        lg_trim(line);
        if (line[0] == '#' || line[0] == '\0') {
            continue;
        }
        eq = strchr(line, '=');
        if (eq == NULL) {
            continue;
        }
        *eq = '\0';
        if (strcmp(lg_trim(line), key) == 0) {
            snprintf(out, outsz, "%s", lg_trim(eq + 1));
            return;
        }
    }
}

int up_uplink_status(const struct v5web_up *up, struct lg_buf *out)
{
    char cmd[128] = "";
    char enabled[16] = "";
    char plugin[512];
    int plugin_ok = 0;
    struct stat st;
    struct lg_buf last;
    long long age = -1;
    char err[96];

    /* The login's package id and switch: the rendered uplink.env says them.
     * The previous round's uplink.conf is not a runtime configuration. */
    if (up->uplink_env != NULL && access(up->uplink_env, R_OK) == 0) {
        conf_key(up->uplink_env, "UPLINK_PLUGIN", cmd, sizeof(cmd));
        conf_key(up->uplink_env, "UPLINK_ENABLE", enabled, sizeof(enabled));
    }
    plugin[0] = '\0';
    if (cmd[0] != '\0' && strchr(cmd, '/') == NULL && strstr(cmd, "..") == NULL) {
        if (lg_path_join(plugin, sizeof(plugin), up->uplink_dir, cmd) == 0 &&
            lstat(plugin, &st) == 0 && S_ISDIR(st.st_mode)) {
            char manifest[PATH_MAX];
            if (lg_path_join(manifest, sizeof(manifest), plugin, "plugin.json") == 0 &&
                lstat(manifest, &st) == 0 && S_ISREG(st.st_mode)) {
                plugin_ok = 1;
            }
        }
    }
    lg_buf_init(&last);
    lg_buf_puts(out, "{\"schema\":\"v5.web.uplink.v1\",");
    lg_buf_puts(out, "\"conf_present\":");
    lg_buf_puts(out, (up->uplink_env != NULL && access(up->uplink_env, R_OK) == 0) ? "true" : "false");
    lg_buf_puts(out, ",\"enabled\":");
    lg_buf_puts(out, (enabled[0] == '\0' || strcmp(enabled, "0") != 0) ? "true" : "false");
    lg_buf_puts(out, ",\"cmd\":");
    lg_buf_put_json_string(out, cmd);
    lg_buf_puts(out, ",\"plugin_ok\":");
    lg_buf_puts(out, plugin_ok ? "true" : "false");
    lg_buf_puts(out, ",\"plan_present\":");
    lg_buf_puts(out, access(up->uplink_plan, R_OK) == 0 ? "true" : "false");
    lg_buf_puts(out, ",\"last\":");
    if (up_json_file(up->uplink_state, &last, &age, err, sizeof(err)) == 0) {
        lg_buf_puts(out, lg_buf_cstr(&last));
        lg_buf_putf(out, ",\"last_age_ms\":%lld", age);
    } else {
        lg_buf_puts(out, "null");
        lg_buf_putf(out, ",\"last_age_ms\":-1,\"error\":");
        lg_buf_put_json_string(out, err);
    }
    lg_buf_puts(out, ",\"editable\":false,\"why\":");
    lg_buf_put_json_string(out,
                           "the package is installed over SSH; the WAN page chooses it and edits "
                           "its declared settings, while the runner keeps passwords in secret files");
    lg_buf_puts(out, "}");
    lg_buf_free(&last);
    return 0;
}

/* ---- configuration --------------------------------------------------- */

static const char *json_type_name(const struct lg_json *v)
{
    switch (v->type) {
    case LG_JSON_BOOL: return "boolean";
    case LG_JSON_NUM: return "number";
    case LG_JSON_STR: return "string";
    case LG_JSON_ARR: return "array";
    case LG_JSON_OBJ: return "object";
    default: return "null";
    }
}

static void emit_node(struct lg_buf *out, const struct lg_json *v)
{
    if (v == NULL) {
        lg_buf_puts(out, "null");
        return;
    }
    (void)lg_json_serialize(v, out);
}

int up_config_view(const struct v5web_up *up, struct lg_buf *out)
{
    struct v5_cfg_doc doc;
    struct lg_json *schema = NULL;
    struct lg_json *defs = NULL;
    char *buf = malloc(V5WEB_JSON_MAX + 1);
    char err[96];
    size_t len = 0;
    int first = 1;

    if (buf == NULL) {
        return -1;
    }
    v5_cfg_init_doc(&doc);
    if (v5_cfg_load(up->config_file, &doc, err, sizeof(err)) < 0) {
        free(buf);
        v5_cfg_free_doc(&doc);
        return -1;
    }
    if (lg_read_file(up->config_schema, buf, V5WEB_JSON_MAX + 1, &len) == 0) {
        buf[len] = '\0';
        schema = lg_json_parse(buf, err, sizeof(err));
    }
    len = 0;
    if (lg_read_file(up->config_default, buf, V5WEB_JSON_MAX + 1, &len) == 0) {
        buf[len] = '\0';
        defs = lg_json_parse(buf, err, sizeof(err));
    }
    free(buf);

    lg_buf_puts(out, "{\"schema\":\"v5.web.config.v1\",\"document_version\":");
    lg_buf_put_json_int(out, (long long)doc.version);
    lg_buf_puts(out, ",\"updated_at\":");
    lg_buf_put_json_string(out, doc.updated_at);
    lg_buf_puts(out, ",\"consumed_by_daemon\":false,\"why\":");
    lg_buf_put_json_string(out,
                           "no daemon reads /data/v5/cfg/v5.json yet (P3.7b); every key is "
                           "read-only here and editable over SSH with v5ctl config");
    lg_buf_puts(out, ",\"keys\":[");
    {
        const struct lg_json *keys = schema != NULL ? lg_json_obj_get(schema, "keys") : NULL;
        for (size_t i = 0; keys != NULL && i < lg_json_len(keys); i++) {
            const char *key = lg_json_key_at(keys, i);
            const struct lg_json *spec = lg_json_at(keys, i);
            const struct lg_json *def = NULL;
            const struct lg_json *user = NULL;
            if (!first) {
                lg_buf_putc(out, ',');
            }
            first = 0;
            if (defs != NULL) {
                def = lg_json_obj_get_path(defs, key);
            }
            user = v5_cfg_get_node(&doc, key);
            lg_buf_puts(out, "{\"key\":");
            lg_buf_put_json_string(out, key);
            lg_buf_puts(out, ",\"type\":");
            lg_buf_put_json_string(out, spec != NULL ? json_type_name(spec) : "unknown");
            lg_buf_puts(out, ",\"format\":");
            lg_buf_put_json_string(out, spec != NULL ? lg_json_get_str(spec, "format", "") : "");
            lg_buf_puts(out, ",\"enum\":");
            {
                const struct lg_json *en = spec != NULL ? lg_json_obj_get(spec, "enum") : NULL;
                emit_node(out, en);
            }
            lg_buf_puts(out, ",\"default\":");
            emit_node(out, def);
            lg_buf_puts(out, ",\"user\":");
            emit_node(out, user);
            lg_buf_puts(out, ",\"effective\":");
            emit_node(out, user != NULL ? user : def);
            lg_buf_puts(out, ",\"source\":");
            lg_buf_put_json_string(out, user != NULL ? "user_document" : "image_default");
            lg_buf_puts(out, ",\"writable\":false");
            lg_buf_puts(out, ",\"why\":\"no consumer yet\"}");
        }
    }
    lg_buf_puts(out, "]}");
    lg_json_free(schema);
    lg_json_free(defs);
    v5_cfg_free_doc(&doc);
    return 0;
}

int up_config_write(const struct v5web_up *up, const char *body, int reset,
                    struct lg_buf *out, int *status)
{
    struct lg_json *root;
    const char *path;
    char pathbuf[160];
    char err[128];

    (void)reset;
    (void)up;
    root = lg_json_parse(body != NULL ? body : "", err, sizeof(err));
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        *status = 400;
        lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"bad_request\","
                         "\"message\":\"body must be a JSON object\"}}");
        return -1;
    }
    path = lg_json_get_str(root, "path", "");
    snprintf(pathbuf, sizeof(pathbuf), "%s", path);
    path = pathbuf;
    lg_json_free(root);
    *status = 409;
    lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"not_consumed\","
                     "\"message\":");
    lg_buf_put_json_string(out,
                           "no daemon reads /data/v5/cfg/v5.json yet, so a write here could not "
                           "take effect; use v5ctl config over SSH until P3.7b lands");
    lg_buf_puts(out, ",\"path\":");
    lg_buf_put_json_string(out, path);
    lg_buf_puts(out, "}}");
    return -1;
}

int up_lag_append(const char *path, const char *line)
{
    struct stat st;
    int fd;

    if (path == NULL || path[0] == '\0') {
        return -1;
    }
    if (stat(path, &st) == 0 && st.st_size > LAG_ROTATE_BYTES) {
        char older[512];
        snprintf(older, sizeof(older), "%s.1", path);
        (void)rename(path, older);
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        return -1;
    }
    if (lg_write_all(fd, line, strlen(line)) != 0) {
        (void)close(fd);
        return -1;
    }
    (void)close(fd);
    return 0;
}
