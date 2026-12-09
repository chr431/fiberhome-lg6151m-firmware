#define _GNU_SOURCE
#include "pluginproto.h"
#include "netjson.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* ---- the channel ------------------------------------------------------ */

int plugin_channel(int sv[2])
{
    int size = PLUGIN_RECORD_MAX * 3;

    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
        return -1;
    }
    /* The kernel keeps a record only as large as the sender's buffer, and it
     * doubles what it is told, so the full bound fits and a larger record
     * fails at once instead of waiting for room. */
    (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    (void)setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    (void)setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    (void)setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
    return 0;
}

int plugin_send(int fd, const char *data, size_t len)
{
    ssize_t n;

    if (len > PLUGIN_RECORD_MAX) {
        errno = EMSGSIZE;
        return -1;
    }
    do {
        n = send(fd, data, len, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        return -1;
    }
    if ((size_t)n != len) {
        errno = EIO;
        return -1;
    }
    return 0;
}

ssize_t plugin_recv(int fd, char *buf, int timeout_ms)
{
    struct pollfd p = {fd, POLLIN, 0};
    ssize_t n;
    int ready;

    do {
        ready = poll(&p, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready == 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (ready < 0) {
        return -1;
    }
    /* MSG_TRUNC answers the record's true length, whatever the buffer took,
     * so one over the bound is seen whole and then left behind. */
    do {
        n = recv(fd, buf, PLUGIN_RECORD_MAX + 1, MSG_TRUNC);
    } while (n < 0 && errno == EINTR);
    if (n > PLUGIN_RECORD_MAX) {
        errno = EMSGSIZE;
        return -1;
    }
    if (n >= 0) {
        buf[n] = '\0';
    }
    return n;
}

/* ---- the host's records ------------------------------------------------ */

/* A parsed value back to text, so a plan goes through the plan rules as the
 * JSON they already read. */

static int refuse(char *err, size_t errsz, const char *text)
{
    if (errsz > 0) {
        snprintf(err, errsz, "%s", text);
    }
    return -1;
}

int plugin_msg_parse(const char *record, size_t len, struct plugin_msg *m,
                     char *err, size_t errsz)
{
    char jerr[96];
    struct jdoc *doc;
    struct jval *root, *op, *v;
    const char *ops = "";
    struct jbuf b;

    m->kind = PLUGIN_MSG_BAD;
    m->id = 0;
    m->op[0] = '\0';
    m->text[0] = '\0';
    doc = jparse(record, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return refuse(err, errsz, jerr);
    }
    root = jroot(doc);
    if (!jis_obj(root)) {
        jdoc_free(doc);
        return refuse(err, errsz, "a record is an object");
    }
    op = jobj_get(root, "op");
    if (!jis_str(op) || jstr(op, &ops) != 0) {
        jdoc_free(doc);
        return refuse(err, errsz, "a record names its op");
    }
    if (strcmp(ops, "plan") == 0) {
        v = jobj_get(root, "plan");
        if (v == NULL || (!jis_obj(v) && !jis_arr(v))) {
            jdoc_free(doc);
            return refuse(err, errsz, "a plan carries a table");
        }
        jb_init(&b);
        if (jb_val(&b, v) != 0 || b.err || strlen(jb_cstr(&b)) >= sizeof(m->text)) {
            jb_free(&b);
            jdoc_free(doc);
            return refuse(err, errsz, "the plan does not fit its record");
        }
        memcpy(m->text, jb_cstr(&b), strlen(jb_cstr(&b)) + 1);
        jb_free(&b);
        m->kind = PLUGIN_MSG_PLAN;
    } else if (strcmp(ops, "fail") == 0) {
        v = jobj_get(root, "text");
        if (jis_str(v)) {
            const char *s = "";
            (void)jstr(v, &s);
            /* The whole text: the runner redacts before it cuts. */
            snprintf(m->text, sizeof(m->text), "%s", s);
        }
        m->kind = PLUGIN_MSG_FAIL;
    } else {
        long long id;

        v = jobj_get(root, "id");
        if (!jis_int(v) || jint(v, &id) != 0 || id < 0 || id > 0x3fffffff) {
            jdoc_free(doc);
            return refuse(err, errsz, "a call carries its number");
        }
        m->id = (long)id;
        snprintf(m->op, sizeof(m->op), "%s", ops);
        memcpy(m->text, record, len);
        m->text[len] = '\0';
        m->kind = PLUGIN_MSG_CALL;
    }
    jdoc_free(doc);
    return 0;
}

/* ---- the runner's records --------------------------------------------- */

int plugin_start_record(char *out, size_t outsz, const struct plugin_start *s,
                        const struct plugin_limits *lim)
{
    const struct plugin_link *l = s->link;
    struct jbuf b;
    size_t n;

    jb_init(&b);
    jb_obj(&b);
    jb_kv_str(&b, "op", "start");
    jb_kv_str(&b, "proto", PLUGIN_PROTO);
    jb_kv_str(&b, "plugin", s->plugin);
    jb_kv_str(&b, "version", s->version);
    jb_kv_str(&b, "entry", s->entry != NULL ? s->entry : "main.lua");
    jb_key(&b, "link");
    jb_obj(&b);
    jb_kv_str(&b, "id", l->id);
    jb_kv_str(&b, "kind", l->kind);
    jb_kv_str(&b, "device", l->device);
    if (l->address != NULL && l->address[0] != '\0') {
        jb_kv_str(&b, "address", l->address);
        jb_kv_int(&b, "prefix", l->prefix);
    }
    if (l->gateway != NULL && l->gateway[0] != '\0') {
        jb_kv_str(&b, "gateway", l->gateway);
    }
    if (l->ndns > 0) {
        jb_key(&b, "dns");
        jb_arr(&b);
        for (int i = 0; i < l->ndns; i++) {
            jb_str(&b, l->dns[i]);
        }
        jb_arr_end(&b);
    }
    jb_obj_end(&b);
    jb_kv_str(&b, "event", s->event);
    /* The settings and the state are JSON already: they go in as they are,
     * and only the runner ever holds them in full. */
    jb_key(&b, "config");
    jb_lit(&b, s->config != NULL && s->config[0] != '\0' ? s->config : "{}");
    jb_key(&b, "state");
    if (s->state != NULL && s->state[0] != '\0') {
        jb_lit(&b, s->state);
    } else {
        jb_null(&b);
    }
    jb_kv_bool(&b, "clock_synced", s->clock_synced);
    jb_key(&b, "limits");
    jb_obj(&b);
    jb_kv_int(&b, "wall_ms", lim->wall_ms);
    jb_kv_int(&b, "instructions", lim->instructions);
    jb_kv_int(&b, "memory_bytes", lim->memory_bytes);
    jb_kv_int(&b, "http_requests", lim->http_requests);
    jb_kv_int(&b, "eap_frames", lim->eap_frames);
    jb_kv_int(&b, "sleep_ms", lim->sleep_ms);
    jb_kv_int(&b, "log_lines", lim->log_lines);
    jb_kv_int(&b, "state_bytes", lim->state_bytes);
    jb_obj_end(&b);
    jb_obj_end(&b);
    n = b.err ? outsz : strlen(jb_cstr(&b));
    if (n < outsz) {
        memcpy(out, jb_cstr(&b), n + 1);
    }
    jb_free(&b);
    return n < outsz ? 0 : -1;
}

int plugin_start_check(const char *record, size_t len, char *err, size_t errsz)
{
    char jerr[96];
    struct jdoc *doc;
    struct jval *root;

    doc = jparse(record, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return refuse(err, errsz, jerr);
    }
    root = jroot(doc);
    if (!jis_obj(root) || strcmp(jobj_str(root, "op", ""), "start") != 0) {
        jdoc_free(doc);
        return refuse(err, errsz, "the first record is not a start");
    }
    if (strcmp(jobj_str(root, "proto", ""), PLUGIN_PROTO) != 0) {
        jdoc_free(doc);
        return refuse(err, errsz, "the runner speaks another protocol");
    }
    jdoc_free(doc);
    return 0;
}

int plugin_answer(char *out, size_t outsz, long id, int ok, const char *code,
                  const char *text, const char *members)
{
    struct jbuf b;
    size_t n;

    jb_init(&b);
    jb_obj(&b);
    jb_kv_int(&b, "id", id);
    jb_kv_bool(&b, "ok", ok);
    if (!ok) {
        jb_kv_str(&b, "code", code);
        jb_kv_str(&b, "text", text);
    }
    if (members != NULL && members[0] != '\0') {
        jb_lit(&b, members);
    }
    jb_obj_end(&b);
    n = b.err ? outsz : strlen(jb_cstr(&b));
    if (n < outsz) {
        memcpy(out, jb_cstr(&b), n + 1);
    }
    jb_free(&b);
    return n < outsz && n <= PLUGIN_RECORD_MAX ? 0 : -1;
}
