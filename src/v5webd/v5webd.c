/* v5webd - the gateway GUI: HTTP/1.1, sessions, and facts it did not invent.
 *
 * The decision core (web_core.c) is pure; this file owns the listeners (TLS
 * for the browser, a cleartext port that answers one redirect and nothing
 * else, a unix socket for the supervisor's probe and v5ctl), the poll loop,
 * the fact publication and the lag ledger. It never writes a
 * domain fact: every page value comes from a producer's own document
 * (docs/reference/gui-plane.md). It runs an owner's tool for a control - v5nft,
 * v5dhcp, v5wifid and v5qos, each with a fixed argv compiled in - and never a
 * shell.
 */
#define _GNU_SOURCE
#include "web_core.h"
#include "reap.h"
#include "sshkeys.h"
#include "tls.h"
#include "upstream.h"

#include "lg_ipc.h"
#include "lg_util.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PUBLISH_INTERVAL_MS 5000
#define HOUSEKEEP_MS 1000
#define REQUEST_DEADLINE_MS 5000
#define MAX_MANIFEST_UNITS 64

struct v5webd {
    struct v5web_up up;
    /* Where this daemon's own log lines go (v5logd), which is NOT the state
     * socket the facts use - the two line protocols answer different verbs,
     * and a log line sent to state.sock is dropped with "ERR command". */
    char log_socket[108];
    struct v5web_auth auth;
    char cred_path[256];
    long long cred_sec;
    long long cred_nsec;
    long long cred_size;
    char listen_spec[V5WEB_LISTEN_MAX];
    char bound[V5WEB_LISTEN_MAX];
    int tls_port;
    /* The cleartext redirect's listener (ADR-0029). Empty spec = off; the
     * port is bound only while the TLS listener is up. */
    char http_spec[V5WEB_LISTEN_MAX];
    char http_bound[V5WEB_LISTEN_MAX];
    int http_port;
    char www[256];
    char hostname[64];
    char socket_path[108];
    char manifest_dir[256];
    char lag_path[256];
    char incident_path[256];
    long long stale_ms;
    int verbose;
    /* The TLS plane (ADR-0028): one context, the certificate the box minted
     * for itself, and the names it should cover. tls_on==0 means the listener
     * never opened - a plane with no certificate is a plane with no port. */
    struct v5tls tls;
    int tls_on;
    /* ADR-0039: the serving listener is cleartext, by decision. `tls_on` stays
     * the answer to "is this connection encrypted"; `serve_cleartext` answers
     * "and why not", so the accept path never has to infer the mode from a
     * combination of an empty context and a bound port. */
    int serve_cleartext;
    const char *sans[V5TLS_NAMES];
    int nsans;
    char cert_path[V5TLS_PATH_MAX];
    char key_path[V5TLS_PATH_MAX];
    /* The ruleset's owner: the one program this daemon runs (a fixed argv). */
    char v5nft[256];
    /* The control plane's programs and files (ADR-0030). Each is a fixed path
     * with a fixed argv; none is composed from a request. */
    char v5dhcp[256];
    char v5qos[256];
    char v5wifid[256];
    char wifi_script[256];  /* /usr/sbin/v5wifi-apply.sh: re-render + restart the APs */
    char v5netd[256];       /* /usr/sbin/v5netd: the egress document's checker */
    char wan_script[256];   /* /usr/sbin/v5wan-apply.sh: render, poke, wait, judge */
    char usb_script[256];   /* /usr/sbin/v5usb-apply.sh: bridge usb0 or hold OOB */
    char ssh_keys[256];     /* /data/v5/etc/authorized_keys: the operator keys */
    char ssh_stager[256];   /* /usr/sbin/v5ssh-keys: stage them into dropbear */
    char v5modemd[256];     /* /usr/sbin/v5modemd: the cellular document's owner */
    char uplink_tool[256];  /* /usr/sbin/v5uplink: the link document's owner */
    char s36wan[256];       /* /etc/rc.d/S36wan: the address path, as v5wan-apply.sh calls it */
    char uplink_run_dir[256];   /* /run/v5/uplink.d: the link's state and plan files */
    char uplink_state_path[300];
    char uplink_plan_path[300];
    /* ADR-0055: how long a trial holds for the operator's confirm, and how
     * long an apply of the link waits for the runner's word after a restart. */
    int trial_window_ms;
    int uplink_wait_ms;
    char dhcp_out[256];     /* the rendered dnsmasq.conf */
    char dhcp_pid[256];     /* the pid file the apply SIGHUPs */
    char wifi_psk[256];
    char wifi_guest_psk[256];
    /* Firmware release identity (/etc/v5-release, read once at startup). */
    char release_path[256];
    char release_version[64];
    char release_git_sha[48];
    char release_profile[24];
    int release_dirty;
    int release_loaded;
    /* A reboot the page asked for: the poll loop acts on it, never the request
     * path, so the 202 leaves before the box goes down under it. */
    unsigned long long reboot_at_ms;
    /* ADR-0034: the serve-liveness file the poll loop touches. */
    char serve_touch[256];
    unsigned long long next_touch_ms;
    /* ADR-0034: the connection whose request is being served, so the control
     * callbacks can park it with the job they fork. */
    struct client *cur_client;
};

struct client {
    int fd;
    void *tls;          /* an SSL session once the listener is TLS, else NULL */
    int plain;          /* a cleartext connection on the redirect port */
    int hs_done;        /* the handshake finished: bytes below are plain HTTP */
    char *buf;
    size_t len;
    size_t cap;
    size_t head_end;
    size_t total;
    int have_head;
    int requests;
    unsigned long long last_ms;
    char peer[64];
    /* ADR-0034: a control job owns the answer. The connection stops
     * reading, is exempt from the idle sweep, and is written to when the
     * job's pipe closes. */
    int parked;
    int keep_after;     /* the keep-alive decision made when it parked */
};

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_reload;
static int g_listening;
static int g_provisioned;
static char g_state_word[32] = "unprovisioned";
static unsigned long long g_last_render_ms;
/* The redirect port's own counters (ADR-0029): requests answered since start,
 * the window that keeps the log to one line a minute, and its start. */
static unsigned long long g_redir_count;
static unsigned long long g_redir_window;
static unsigned long long g_redir_log_ms;

/* Defined with the provisioning block below; the request path needs them
 * before it (a login attempt re-reads a credential an operator replaced). */
static void cred_refresh(struct v5webd *d);
static int p_cred_store(struct v5web_app *app, const char *text, size_t len, int *status);

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_hup(int sig)
{
    (void)sig;
    g_reload = 1;
}

static unsigned long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL;
}

/* ---- helpers --------------------------------------------------------- */

static void logmsg(const struct v5webd *d, const char *level, const char *msg)
{
    char line[512];
    if (d->log_socket[0] != '\0') {
        char env[600];
        snprintf(env, sizeof(env), "{\"schema\":\"v5.log.v1\",\"src\":\"v5webd\",\"level\":\"%s\",\"msg\":",
                 level);
        (void)lg_log_line(d->log_socket, "v5webd", level, msg, 300);
        (void)env;
    }
    snprintf(line, sizeof(line), "v5webd: %s: %s\n", level, msg);
    if (write(2, line, strlen(line)) < 0) {
        /* stderr is best effort; the log socket above already carried it. */
    }
}

/* The serve-liveness file (ADR-0034): the poll loop touches it at most every
 * 5 s, so the health plane's web.serve row can tell a turning loop from a
 * latched fact. A missing file is created; a touch that still fails is
 * retried on the next interval, never louder than that. */
static void serve_touch(struct v5webd *d, int force)
{
    unsigned long long now = mono_ms();

    if (!force && now < d->next_touch_ms) {
        return;
    }
    d->next_touch_ms = now + 5000;
    if (utimensat(AT_FDCWD, d->serve_touch, NULL, 0) != 0) {
        int fd = open(d->serve_touch, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);

        if (fd >= 0) {
            close(fd);
        }
    }
}

static void load_release(struct v5webd *d)
{
    char buf[2048];
    char err[96];
    struct lg_json *doc;
    const char *ver;

    d->release_loaded = 0;
    d->release_version[0] = '\0';
    d->release_git_sha[0] = '\0';
    d->release_profile[0] = '\0';
    d->release_dirty = 0;
    if (d->release_path[0] == '\0' ||
        lg_read_file(d->release_path, buf, sizeof(buf), NULL) != 0) {
        return;
    }
    doc = lg_json_parse(buf, err, sizeof(err));
    if (doc == NULL) {
        return;
    }
    ver = lg_json_get_str(doc, "version", "");
    if (ver[0] != '\0') {
        snprintf(d->release_version, sizeof(d->release_version), "%s", ver);
        snprintf(d->release_git_sha, sizeof(d->release_git_sha), "%s",
                 lg_json_get_str(doc, "git_sha", ""));
        snprintf(d->release_profile, sizeof(d->release_profile), "%s",
                 lg_json_get_str(doc, "profile", ""));
        d->release_dirty = lg_json_get_bool(doc, "dirty", 0) ? 1 : 0;
        d->release_loaded = 1;
    }
    lg_json_free(doc);
}

static void publish(struct v5webd *d)
{
    char buf[64];
    if (d->up.state_socket[0] == '\0') {
        return;
    }
    (void)lg_state_push(d->up.state_socket, "web.state", g_state_word, 400);
    (void)lg_state_push(d->up.state_socket, "web.serving", g_listening ? "1" : "0", 400);
    snprintf(buf, sizeof(buf), "%d", v5web_session_count(&d->auth));
    (void)lg_state_push(d->up.state_socket, "web.sessions", buf, 400);
    snprintf(buf, sizeof(buf), "%llu", d->auth.failures);
    (void)lg_state_push(d->up.state_socket, "web.auth_failures", buf, 400);
    if (g_last_render_ms > 0) {
        unsigned long long now = lg_now_ms();
        snprintf(buf, sizeof(buf), "%llu", now >= g_last_render_ms ? now - g_last_render_ms : 0);
    } else {
        snprintf(buf, sizeof(buf), "-1");
    }
    (void)lg_state_push(d->up.state_socket, "web.render_age_ms", buf, 400);
    (void)lg_state_push(d->up.state_socket, "web.version", V5WEB_VERSION, 400);
    /* 1 while the image default still signs in: visible to v5ctl and to the
     * Overview banner, never a health failure (a fresh box is not broken). */
    (void)lg_state_push(d->up.state_socket, "web.must_change",
                        v5web_must_change(&d->auth) ? "1" : "0", 400);
    (void)lg_state_push(d->up.state_socket, "web.tls", d->tls_on ? "1" : "0", 400);
    (void)lg_state_push(d->up.state_socket, "web.tls_fingerprint",
                        d->tls_on ? d->tls.fp : "-", 400);
    /* What the LAN is actually being served (ADR-0039): http, https, or none
     * while nothing is bound. One fact, because every reader of it - the
     * sign-in page's wording, devput's port guard - would otherwise re-derive
     * the mode from two other facts and disagree about a failed start. */
    (void)lg_state_push(d->up.state_socket, "web.transport",
                        !g_listening ? "none" : (d->tls_on ? "https" : "http"), 400);
    /* The redirect port is a fact, not a health row: in the TLS mode it is a
     * convenience, and a box that cannot bind 80 still serves https. In the
     * cleartext mode there is no second listener at all, so this reads 0 and
     * `web.transport` is the fact that says who owns 80 (ADR-0039). */
    (void)lg_state_push(d->up.state_socket, "web.redirect",
                        d->http_port > 0 ? "1" : "0", 400);
    snprintf(buf, sizeof(buf), "%llu", g_redir_count);
    (void)lg_state_push(d->up.state_socket, "web.redirect_requests", buf, 400);
}

/* A rotating static buffer for the two path joins this file needs. */
static const char *join_tmp(const char *dir, const char *name)
{
    static char bufs[4][512];
    static int slot;
    char *out = bufs[slot++ & 3];
    if (lg_path_join(out, 512, dir, name) != 0) {
        out[0] = '\0';
    }
    return out;
}

static int read_head_end(const char *buf, size_t len)
{
    for (size_t i = 3; i < len; i++) {
        if (buf[i] == '\n' && buf[i - 1] == '\r' && buf[i - 2] == '\n' && buf[i - 3] == '\r') {
            return (int)(i + 1);
        }
    }
    return 0;
}

static long parse_content_length(const char *head, size_t len)
{
    size_t i = 0;
    while (i < len) {
        size_t end = i;
        while (end < len && head[end] != '\n') {
            end++;
        }
        if (end > i && strncasecmp(head + i, "content-length:", 15) == 0) {
            return strtol(head + i + 15, NULL, 10);
        }
        i = end + 1;
    }
    return 0;
}

static int has_connection_close(const struct v5web_req *r)
{
    const char *c = v5web_header_get(r, "connection");
    return c != NULL && strcasestr(c, "close") != NULL;
}

/* ---- static files ---------------------------------------------------- */

static int serve_static(struct v5web_app *app, const struct v5web_req *r,
                        const struct v5web_result *res, struct lg_buf *out)
{
    struct stat st;
    char etag[48];
    const char *inm;

    if (lstat(res->static_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        v5web_head(out, 404, "text/plain", 0, 1, NULL, app->keep_alive, app->tls);
        return 0;
    }
    if (st.st_size < 0 || st.st_size > V5WEB_STATIC_MAX) {
        v5web_head(out, 404, "text/plain", 0, 1, NULL, app->keep_alive, app->tls);
        return 0;
    }
    (void)v5web_etag_for(res->static_path, (long long)st.st_size, (long long)st.st_mtime, etag,
                         sizeof(etag));
    inm = v5web_header_get(r, "if-none-match");
    if (inm != NULL && strcmp(inm, etag) == 0) {
        v5web_head(out, 304, res->ctype, 0, 0, etag, app->keep_alive, app->tls);
        return 0;
    }
    {
        int fd = open(res->static_path, O_RDONLY | O_CLOEXEC);
        char *data;
        ssize_t n;
        if (fd < 0) {
            v5web_head(out, 404, "text/plain", 0, 1, NULL, app->keep_alive, app->tls);
            return 0;
        }
        data = malloc((size_t)st.st_size);
        if (data == NULL) {
            (void)close(fd);
            v5web_head(out, 500, "text/plain", 0, 1, NULL, app->keep_alive, app->tls);
            return 0;
        }
        n = read(fd, data, (size_t)st.st_size);
        (void)close(fd);
        if (n != (ssize_t)st.st_size) {
            free(data);
            v5web_head(out, 500, "text/plain", 0, 1, NULL, app->keep_alive, app->tls);
            return 0;
        }
        v5web_head(out, 200, res->ctype, (size_t)n, 0, etag, app->keep_alive, app->tls);
        if (strcmp(r->method, "HEAD") != 0 && n > 0) {
            (void)lg_buf_reserve(out, (size_t)n);
            memcpy(out->data + out->len, data, (size_t)n);
            out->len += (size_t)n;
            out->data[out->len] = '\0';
        }
        free(data);
    }
    return 0;
}

/* ---- providers ------------------------------------------------------- */

static const char *freshness_word(long long age_ms, long long stale_ms)
{
    if (age_ms < 0) {
        return "unknown";
    }
    return age_ms <= stale_ms ? "ok" : "stale";
}

static int secret_shaped(const char *key)
{
    static const char *const words[] = {"psk", "key", "pass", "token", "secret",
                                        "imsi", "iccid", "msisdn", "apn"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strcasestr(key, words[i]) != NULL) {
            return 1;
        }
    }
    return 0;
}

static int p_snapshot(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    struct lg_buf state, health;
    long long state_age = -1, health_age = -1;
    char err[96];
    char status_line[V5WEB_JSON_MAX];
    int have_services = 0;

    lg_buf_init(&state);
    lg_buf_init(&health);
    if (up_json_file(join_tmp(d->up.state_dir, "state.json"), &state, &state_age, err,
                     sizeof(err)) != 0) {
        snprintf(err, sizeof(err), "no state file");
    }
    if (up_json_file(join_tmp(d->up.state_dir, "health.json"), &health, &health_age, err,
                     sizeof(err)) != 0) {
        /* keep the state error; health renders unknown on its own */
    }
    status_line[0] = '\0';
    have_services = up_unix_line(d->up.super_socket, "STATUS", status_line, sizeof(status_line),
                                 500) == 0 &&
                    strncmp(status_line, "OK ", 3) == 0;

    lg_buf_puts(out, "{\"schema\":\"v5.web.snapshot.v1\",\"now_ms\":");
    lg_buf_put_json_int(out, (long long)lg_now_ms());
    lg_buf_puts(out, ",\"csrf\":");
    lg_buf_put_json_string(out, app->csrf);
    lg_buf_puts(out, ",\"state\":{\"age_ms\":");
    lg_buf_put_json_int(out, state_age);
    lg_buf_puts(out, ",\"stale\":");
    lg_buf_puts(out, (state_age >= 0 && state_age > d->stale_ms) ? "true" : "false");
    lg_buf_puts(out, ",\"doc\":");
    if (state.len > 0) {
        (void)lg_buf_puts(out, lg_buf_cstr(&state));
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "},\"health\":{\"age_ms\":");
    lg_buf_put_json_int(out, health_age);
    lg_buf_puts(out, ",\"stale\":");
    lg_buf_puts(out, (health_age >= 0 && health_age > d->stale_ms) ? "true" : "false");
    lg_buf_puts(out, ",\"doc\":");
    if (health.len > 0) {
        (void)lg_buf_puts(out, lg_buf_cstr(&health));
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "},\"services\":{\"ok\":");
    lg_buf_puts(out, have_services ? "true" : "false");
    lg_buf_puts(out, ",\"doc\":");
    if (have_services) {
        (void)lg_buf_puts(out, status_line + 3);
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "},\"freshness\":{\"state\":");
    lg_buf_put_json_string(out, freshness_word(state_age, d->stale_ms));
    lg_buf_puts(out, ",\"health\":");
    lg_buf_put_json_string(out, freshness_word(health_age, d->stale_ms));
    lg_buf_puts(out, ",\"services\":");
    lg_buf_put_json_string(out, have_services ? "ok" : "unknown");
    lg_buf_puts(out, "},\"stale_ms\":");
    lg_buf_put_json_int(out, d->stale_ms);
    lg_buf_puts(out, ",\"web\":{\"version\":");
    lg_buf_put_json_string(out, V5WEB_VERSION);
    lg_buf_puts(out, ",\"state\":");
    lg_buf_put_json_string(out, g_state_word);
    lg_buf_puts(out, ",\"sessions\":");
    lg_buf_put_json_int(out, v5web_session_count(&d->auth));
    lg_buf_puts(out, ",\"auth_failures\":");
    lg_buf_put_json_int(out, (long long)d->auth.failures);
    lg_buf_puts(out, ",\"user\":");
    lg_buf_put_json_string(out, V5CRED_USER);
    lg_buf_puts(out, ",\"must_change\":");
    lg_buf_puts(out, v5web_must_change(&d->auth) ? "true" : "false");
    lg_buf_puts(out, "},\"release\":");
    if (d->release_loaded) {
        lg_buf_puts(out, "{\"version\":");
        lg_buf_put_json_string(out, d->release_version);
        lg_buf_puts(out, ",\"git_sha\":");
        lg_buf_put_json_string(out, d->release_git_sha);
        lg_buf_puts(out, ",\"profile\":");
        lg_buf_put_json_string(out, d->release_profile);
        lg_buf_puts(out, ",\"dirty\":");
        lg_buf_puts(out, d->release_dirty ? "true" : "false");
        lg_buf_puts(out, "}");
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "}");
    lg_buf_free(&state);
    lg_buf_free(&health);
    return 0;
}

static int p_facts(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    struct lg_buf state;
    struct lg_json *doc = NULL;
    const struct lg_json *facts;
    long long age = -1;
    char err[96];
    int first = 1;
    int count = 0;

    lg_buf_init(&state);
    if (up_json_file(join_tmp(d->up.state_dir, "state.json"), &state, &age, err,
                     sizeof(err)) != 0) {
        lg_buf_free(&state);
        lg_buf_puts(out, "{\"schema\":\"v5.web.facts.v1\",\"age_ms\":-1,\"count\":0,\"facts\":{},"
                         "\"error\":");
        lg_buf_put_json_string(out, err);
        lg_buf_puts(out, "}");
        return 0;
    }
    doc = lg_json_parse(lg_buf_cstr(&state), err, sizeof(err));
    lg_buf_free(&state);
    if (doc == NULL) {
        lg_buf_puts(out, "{\"schema\":\"v5.web.facts.v1\",\"age_ms\":-1,\"count\":0,\"facts\":{},"
                         "\"error\":");
        lg_buf_put_json_string(out, err);
        lg_buf_puts(out, "}");
        return 0;
    }
    facts = lg_json_obj_get(doc, "facts");
    lg_buf_puts(out, "{\"schema\":\"v5.web.facts.v1\",\"age_ms\":");
    lg_buf_put_json_int(out, age);
    lg_buf_puts(out, ",\"stale\":");
    lg_buf_puts(out, (age >= 0 && age > d->stale_ms) ? "true" : "false");
    lg_buf_puts(out, ",\"facts\":{");
    for (size_t i = 0; facts != NULL && i < lg_json_len(facts); i++) {
        const char *k = lg_json_key_at(facts, i);
        const struct lg_json *v = lg_json_at(facts, i);
        if (k == NULL || secret_shaped(k)) {
            continue;
        }
        if (!first) {
            lg_buf_putc(out, ',');
        }
        first = 0;
        count++;
        lg_buf_put_json_string(out, k);
        lg_buf_putc(out, ':');
        (void)lg_json_serialize(v, out);
    }
    lg_buf_puts(out, "},\"count\":");
    lg_buf_put_json_int(out, count);
    lg_buf_puts(out, "}");
    lg_json_free(doc);
    return 0;
}

static int p_doc(struct v5web_app *app, const char *src, const char *verb, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    struct lg_buf doc;
    long long age = -1;
    char err[128];
    int rc = -1;

    lg_buf_init(&doc);
    if (strcmp(src, "netd") == 0) {
        rc = up_unix_json(d->up.netd_socket, verb, &doc, err, sizeof(err));
        age = 0;
    } else if (strcmp(src, "state") == 0) {
        rc = up_json_file(join_tmp(d->up.state_dir, "state.json"), &doc, &age, err,
                          sizeof(err));
    } else if (strcmp(src, "health") == 0) {
        rc = up_json_file(join_tmp(d->up.state_dir, "health.json"), &doc, &age, err,
                          sizeof(err));
    } else if (strcmp(src, "uplink") == 0) {
        rc = up_uplink_status(&d->up, &doc);
        age = 0;
    } else if (strcmp(src, "super") == 0) {
        char line[V5WEB_JSON_MAX];
        if (up_unix_line(d->up.super_socket, "STATUS", line, sizeof(line), 500) == 0 &&
            strncmp(line, "OK ", 3) == 0) {
            rc = lg_buf_puts(&doc, line + 3) == 0 ? 0 : -1;
            age = 0;
        } else {
            snprintf(err, sizeof(err), "supervisor did not answer");
        }
    } else {
        snprintf(err, sizeof(err), "unknown source");
    }
    lg_buf_puts(out, "{\"schema\":\"v5.web.doc.v1\",\"src\":");
    lg_buf_put_json_string(out, src);
    lg_buf_puts(out, ",\"verb\":");
    lg_buf_put_json_string(out, verb);
    lg_buf_puts(out, ",\"as_of_ms\":");
    lg_buf_put_json_int(out, (long long)lg_now_ms());
    lg_buf_puts(out, ",\"age_ms\":");
    lg_buf_put_json_int(out, age);
    lg_buf_puts(out, ",\"ok\":");
    lg_buf_puts(out, rc == 0 ? "true" : "false");
    lg_buf_puts(out, ",\"doc\":");
    if (rc == 0) {
        (void)lg_buf_puts(out, lg_buf_cstr(&doc));
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, ",\"error\":");
    lg_buf_put_json_string(out, rc == 0 ? "" : err);
    lg_buf_puts(out, "}");
    lg_buf_free(&doc);
    return 0;
}

static int p_net(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    struct lg_buf status, state;
    char err1[96], err2[96];
    int ok1, ok2;

    lg_buf_init(&status);
    lg_buf_init(&state);
    ok1 = up_unix_json(d->up.netd_socket, "STATUS", &status, err1, sizeof(err1)) == 0;
    ok2 = up_unix_json(d->up.netd_socket, "DUMP", &state, err2, sizeof(err2)) == 0;
    lg_buf_puts(out, "{\"schema\":\"v5.web.net.v1\",\"as_of_ms\":");
    lg_buf_put_json_int(out, (long long)lg_now_ms());
    lg_buf_puts(out, ",\"ok\":");
    lg_buf_puts(out, (ok1 || ok2) ? "true" : "false");
    lg_buf_puts(out, ",\"status\":");
    lg_buf_puts(out, ok1 ? lg_buf_cstr(&status) : "null");
    lg_buf_puts(out, ",\"state\":");
    lg_buf_puts(out, ok2 ? lg_buf_cstr(&state) : "null");
    lg_buf_puts(out, ",\"error\":");
    lg_buf_put_json_string(out, ok1 || ok2 ? "" : err1);
    lg_buf_puts(out, "}");
    lg_buf_free(&status);
    lg_buf_free(&state);
    return 0;
}

static int p_dhcp(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    struct lg_buf model, leases;
    long long age = -1;
    char err[96];
    int model_ok, leases_ok;

    lg_buf_init(&model);
    lg_buf_init(&leases);
    model_ok = up_json_file(d->up.dhcp_model, &model, &age, err, sizeof(err)) == 0;
    leases_ok = up_lease_tail(d->up.lease_file, 200, &leases, err, sizeof(err)) == 0;
    lg_buf_puts(out, "{\"schema\":\"v5.web.dhcp.v1\",\"model_age_ms\":");
    lg_buf_put_json_int(out, age);
    lg_buf_puts(out, ",\"model\":");
    lg_buf_puts(out, model_ok ? lg_buf_cstr(&model) : "null");
    lg_buf_puts(out, ",\"leases\":");
    lg_buf_puts(out, leases_ok ? lg_buf_cstr(&leases) : "[]");
    lg_buf_puts(out, ",\"lease_file\":");
    lg_buf_put_json_string(out, d->up.lease_file);
    if (!leases_ok) {
        lg_buf_puts(out, ",\"leases_error\":");
        lg_buf_put_json_string(out, err);
    }
    lg_buf_puts(out, "}");
    lg_buf_free(&model);
    lg_buf_free(&leases);
    return 0;
}


/* The statistics plane's one query: the reader answers a document too big for
 * a fact (ADR-0035 rule 4), so the GUI asks it directly and passes the answer
 * through. range/by were validated by the core against the closed sets. */
static int p_traffic(struct v5web_app *app, const char *range, const char *by,
                     struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    char line[64], err[96], msg[160];

    snprintf(line, sizeof(line), "QUERY range=%s by=%s", range, by);
    if (d->up.stats_socket == NULL ||
        up_unix_json_timeout(d->up.stats_socket, line, out, err, sizeof(err), 3000) != 0) {
        if (d->up.stats_socket == NULL) {
            snprintf(msg, sizeof(msg), "traffic query failed: no socket configured");
        } else {
            snprintf(msg, sizeof(msg), "traffic query failed: %s", err);
        }
        logmsg(d, "warn", msg);
        return -1;
    }
    return 0;
}


/* ---- port forwards: the overlay an operator owns ---------------------- */

/* ---- children the loop gives up on ----------------------------------- *
 *
 * Every helper and every control apply is a child this daemon waits for, and
 * a waitpid() that blocks is a serve loop that stops (ADR-0034: the loop is
 * the liveness). SIGKILL does not make the wait short: a task in an
 * uninterruptible kernel wait takes the signal only when that wait ends. On
 * 2026-11-23 one such helper parked the GUI at 10:36:56 and it stayed parked
 * until the box was rebooted two and a half hours later
 * (docs/investigations/wedge-2026-11-23.md). So a child is asked without
 * waiting, and one that outlives the grace goes into this table and is reaped
 * by a later sweep. */
static struct v5_reap_table g_stuck;

/* How long a killed child is given to die, and how long a child that closed
 * its end is given to exit by itself before it is killed: its answer is
 * complete then, and its exit status is the caller's result, so killing it
 * early would turn a success into a failure. */
#define V5WEB_KILL_GRACE_MS 200u
#define V5WEB_NATURAL_MS   1000u

/* Note a child the loop must not wait for. Returns 0 when it is parked, -1
 * when the table is full (the child is then left to init). */
static int park_child(pid_t pid, const char *who)
{
    char line[160];
    int n;

    if (v5_reap_park(&g_stuck, pid) != 0) {
        return -1;
    }
    n = snprintf(line, sizeof line,
                 "v5webd: alert: %s pid %ld did not die on SIGKILL (a kernel wait "
                 "holds it); parked, the loop does not wait for it\n",
                 who != NULL ? who : "child", (long)pid);
    if (n > 0 && write(2, line, (size_t)n) < 0) {
        /* the record is v5super's to forward; nothing else to do */
    }
    return 0;
}

/* End a child this daemon is done with. killed says SIGKILL was already sent
 * (the deadline); otherwise the child closed its end and is given natural_ms
 * to exit by itself first. Returns 1 with *status set once the child was
 * reaped, 0 when it outlived the grace and is parked. natural_ms is bounded
 * by what is left of the caller's deadline (left_ms; 0 when it has passed). */
static int end_child(pid_t pid, int killed, unsigned natural_ms, long long left_ms,
                     const char *who, int *status)
{
    int st = 0;
    unsigned natural = killed ? 0u : natural_ms;

    if (pid <= 0) {
        return 1;
    }
    if (natural > 0u) {
        if (left_ms <= 0) {
            natural = 0u;
        } else if ((long long)natural > left_ms) {
            natural = (unsigned)left_ms;
        }
    }
    if (v5_reap_wait(pid, natural, 10, &st) == V5_REAP_ALIVE) {
        (void)kill(pid, SIGKILL);
        if (v5_reap_wait(pid, V5WEB_KILL_GRACE_MS, 10, &st) == V5_REAP_ALIVE) {
            (void)park_child(pid, who);
            return 0;
        }
    }
    if (status != NULL) {
        *status = st;
    }
    return 1;
}

/* One ask per parked child, once per loop turn. A child that finally died is
 * a zombie until this runs. */
static void sweep_stuck(void)
{
    unsigned reaped = v5_reap_sweep(&g_stuck);

    if (reaped > 0) {
        char line[96];
        int n = snprintf(line, sizeof line,
                         "v5webd: info: %u parked child%s died and was reaped\n",
                         reaped, reaped == 1u ? "" : "ren");
        if (n > 0 && write(2, line, (size_t)n) < 0) {
            /* nothing else to do */
        }
    }
}

static int run_tool_feed(const char *bin, char *const argv[], const char *in, size_t inlen,
                         char *out, size_t outsz, int timeout_ms);

/* Run one program with a fixed argv (never a shell), bounded by a deadline.
 * Every caller runs the owner of the thing it changes - v5nft for the ruleset,
 * v5dhcp for the pool, v5wifid for a BSS, v5qos for a queue - so the GUI cannot
 * grow a second validator or a second applier. A path from a request never
 * reaches this function as a program name. */
static int run_tool(const char *bin, char *const argv[], char *out, size_t outsz,
                    int timeout_ms)
{
    return run_tool_feed(bin, argv, NULL, 0, out, outsz, timeout_ms);
}

/* The same, with `in` on the program's stdin: what must reach the owner and
 * must not be a file on the disk or a word on a command line - a plugin's
 * password, judged by the checker (ADR-0054). */
static int run_tool_feed(const char *bin, char *const argv[], const char *in, size_t inlen,
                         char *out, size_t outsz, int timeout_ms)
{
    int fds[2], infd[2] = { -1, -1 }, status = 0, killed = 0;
    pid_t pid;
    size_t len = 0;
    long long deadline;

    if (outsz > 0) {
        out[0] = '\0';
    }
    if (pipe(fds) != 0) {
        return -1;
    }
    if (in != NULL && inlen > 0 && pipe(infd) != 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        if (infd[0] >= 0) {
            close(infd[0]);
            close(infd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        if (infd[0] >= 0) {
            /* stdin is the pipe and nothing else: the child's end of the
             * writing side closes too, so a read reaches its end. */
            if (dup2(infd[0], STDIN_FILENO) < 0) {
                _exit(127);
            }
            close(infd[0]);
            close(infd[1]);
        }
        if (dup2(fds[1], STDOUT_FILENO) < 0 || dup2(fds[1], STDERR_FILENO) < 0) {
            _exit(127);
        }
        close(fds[1]);
        execv(bin, argv);
        _exit(127);
    }
    close(fds[1]);
    if (infd[1] >= 0) {
        close(infd[0]);
        /* Under a pipe's buffer, so one write never waits; a program that
         * reads none of it has already gone, and EPIPE says so. */
        (void)!write(infd[1], in, inlen);
        close(infd[1]);
    }
    deadline = lg_mono_ms() + timeout_ms;
    for (;;) {
        struct pollfd p;
        long long left = deadline - lg_mono_ms();
        int pr;
        if (left <= 0) {
            kill(pid, SIGKILL);
            killed = 1;
            break;
        }
        p.fd = fds[0];
        p.events = POLLIN;
        p.revents = 0;
        pr = poll(&p, 1, (int)(left > 100 ? 100 : left));
        if (pr > 0) {
            /* A child that exits with nothing to say reports POLLHUP without
             * POLLIN; treating that as "not yet" spun here for the whole
             * deadline (measured 2026-11-19: a 5 s answer for a stub that had
             * exited in 2 ms). EOF is the end of the stream either way. */
            char buf[256];
            ssize_t n;
            size_t room = outsz > len + 1 ? outsz - len - 1 : 0;
            if ((p.revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            n = read(fds[0], buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            if (room > 0) {
                size_t take = (size_t)n < room ? (size_t)n : room;
                memcpy(out + len, buf, take);
                len += take;
                out[len] = '\0';
            }
        } else if (pr < 0 && errno != EINTR) {
            break;
        }
    }
    close(fds[0]);
    /* Killed at the deadline, or it closed its end: neither says it has
     * exited. Ask without waiting, and never block on the answer (the block
     * above, before 2026-11-23). A parked child costs this call its result;
     * it must not cost the loop its liveness. */
    if (!end_child(pid, killed, V5WEB_NATURAL_MS, deadline - lg_mono_ms(), bin, &status)) {
        if (outsz > 0) {
            snprintf(out, outsz, "the helper did not end: still in a kernel wait after SIGKILL");
        }
        return -1;
    }
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) {
        out[--len] = '\0';
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void ensure_parent(const char *path)
{
    char dir[256];
    const char *slash = strrchr(path, '/');
    size_t n;

    if (slash == NULL) {
        return;
    }
    n = (size_t)(slash - path);
    if (n == 0 || n >= sizeof(dir)) {
        return;
    }
    memcpy(dir, path, n);
    dir[n] = '\0';
    (void)mkdir(dir, 0700);
}

static void error_body(struct lg_buf *out, const char *code, const char *message)
{
    lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":");
    lg_buf_put_json_string(out, code);
    lg_buf_puts(out, ",\"message\":");
    lg_buf_put_json_string(out, message);
    lg_buf_puts(out, "}}");
}

/* ---- the control plane (ADR-0030) --------------------------------------
 *
 * One shape for every domain: the browser posts a document its owner already
 * reads; the box stages it, runs the owner's checker, installs it, runs the
 * owner's applier, and asks the owner what it now says. If the answer is not
 * the document, the previous one is restored and re-applied, and the answer is
 * 502 with the reason - so "saved" and "in force" are one answer, never two.
 *
 * What this file may run: one fixed program per domain, a fixed argv, no shell.
 * What it may write: the domain's own document, its 0600 secret files, and one
 * audit row. What it may not do: invent a key, resolve a path from a request,
 * or grow a second validator - the checker is the owner's own tool.
 */

#define CTL_DOC_MAX (32 * 1024)
#define CTL_AUDIT_ROTATE (4 * 1024 * 1024)

struct ctl_secret {
    int present;
    char value[128];
};

/* A secret file a document's apply writes beside the document - a plugin's
 * password (ADR-0054) - named by its path under the domain's secrets root. It
 * never enters the document; an apply keeps what was there as <file>.prev, and
 * an undo puts it back (ADR-0055). */
#define CTL_FILE_SECRETS_MAX 16
#define CTL_SECRET_REL_MAX 160
#define CTL_SECRET_VALUE_MAX 256

struct ctl_file_secret {
    char rel[CTL_SECRET_REL_MAX];      /* under the root: uplink/<link>/<plugin>/<key> */
    char value[CTL_SECRET_VALUE_MAX + 1];
    int present;
};

/* One apply's whole cargo: the document to install and the secrets the request
 * carried (which never enter the document, and are never read back). */
struct ctl_out {
    char doc[CTL_DOC_MAX];
    size_t doclen;
    struct ctl_secret psk;
    struct ctl_secret guest_psk;
    struct ctl_file_secret secrets[CTL_FILE_SECRETS_MAX];
};

struct ctl_domain {
    const char *name;
    /* One sentence for the page: whose document this is. */
    const char *why;
    /* data -> the owner's document text. The only validation that is not the
     * owner's own tool (a wifi SSID has no validator to borrow). */
    int (*build)(struct v5webd *d, const struct lg_json *data, struct ctl_out *o, char *err,
                 size_t errsz);
    /* The owner's checker on a staged file, or NULL when the owner has none. */
    int (*check)(struct v5webd *d, const char *path, char *err, size_t errsz);
    /* doc path -> the view's "data", "defaults" and "live" members. */
    int (*view)(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz);
    /* Install and prove it. NULL path means "no user document" (the default). */
    int (*apply)(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                 size_t errsz);
    int deadline_ms;
    /* --- what a domain needs whose document its owner canonicalises, which
     * has secrets beside it, or which is a trial; NULL for the rest --- */
    /* The staged document as its owner writes it - every default said, one
     * order - or the rule it breaks. What is installed is this form, so two
     * documents that say the same thing are the same bytes, and "unchanged" is
     * a comparison, never a guess. */
    int (*canonical)(struct v5webd *d, const char *stage, struct lg_buf *out, char *err,
                     size_t errsz);
    /* The keys that differ between two documents, as a JSON array body, for
     * the ledger's row and a trial's record. NULL: the data's top-level keys. */
    void (*changed)(const struct lg_json *before, const struct lg_json *after, struct lg_buf *out);
    /* With no document yet, the baseline comes first - what the box is doing
     * today, written down - so that a trial never starts without a previous
     * document (ADR-0055). NULL: none is needed. */
    int (*baseline)(struct v5webd *d, char *err, size_t errsz);
    /* The image default as a document, for DELETE and for the view's
     * "defaults". NULL: DELETE removes the document, and the applier takes a
     * NULL path. */
    int (*default_doc)(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz);
    /* The root the domain's secret files live under; NULL when it has none. */
    const char *(*secrets_root)(struct v5webd *d);
    /* The half of the document a request's secret moves. A password is never
     * a word of the document - it is a file beside it - so no comparison of
     * documents sees it; a request that carries one has moved this half all
     * the same. NULL when the domain has no such half. */
    const char *secrets_half;
    /* The half of the document whose move makes an apply a trial - it holds
     * only when the operator confirms it inside the window (ADR-0055) - or
     * NULL for a domain that is applied directly. */
    const char *trial_half;
};

static struct ctl_out g_ctl;
/* The halves of the document an apply moved, as its domain names them
 * ("address","login"): its applier reads the list, its trial's record and the
 * ledger's row carry it. */
static char g_ctl_changed[128];

static int ctl_changed_has(const char *half)
{
    char needle[48];

    snprintf(needle, sizeof(needle), "\"%s\"", half);
    return strstr(g_ctl_changed, needle) != NULL;
}

static size_t ctl_secrets_present(const struct ctl_out *o)
{
    size_t n = 0;

    for (size_t i = 0; o != NULL && i < CTL_FILE_SECRETS_MAX; i++) {
        n += o->secrets[i].present ? 1 : 0;
    }
    return n;
}

/* The request's secrets as a JSON object of their keys and values: what a
 * checker takes on its stdin. */
static void ctl_secrets_json(const struct ctl_out *o, struct lg_buf *out)
{
    size_t n = 0;

    lg_buf_puts(out, "{");
    for (size_t i = 0; o != NULL && i < CTL_FILE_SECRETS_MAX; i++) {
        const char *slash;

        if (!o->secrets[i].present) {
            continue;
        }
        if (n++ > 0) {
            lg_buf_putc(out, ',');
        }
        slash = strrchr(o->secrets[i].rel, '/');
        lg_buf_put_json_string(out, slash != NULL ? slash + 1 : o->secrets[i].rel);
        lg_buf_putc(out, ':');
        lg_buf_put_json_string(out, o->secrets[i].value);
    }
    lg_buf_puts(out, "}");
}

/* A trial's window (ADR-0055): one per domain that has trials, in the engine's
 * memory and nowhere else. The record on the disk holds no time. */
#define CTL_TRIALS_MAX 4
#define CTL_TRIAL_WINDOW_MS 60000
#define CTL_TRIAL_RECORD_MAX 4096
/* How long an apply of the link waits for the runner's word after a restart. */
#define UPLINK_WAIT_MAX_MS 20000

struct ctl_trial {
    int used;
    char domain[V5WEB_DOMAIN_MAX];
    unsigned long long ends_ms;
};

static struct ctl_trial g_trials[CTL_TRIALS_MAX];
/* The job that just landed opened a trial: the loop reads it once, in its scan. */
static int g_landed_tentative;
static char g_landed_domain[V5WEB_DOMAIN_MAX];

static struct ctl_trial *trial_find(const char *domain)
{
    for (int i = 0; i < CTL_TRIALS_MAX; i++) {
        if (g_trials[i].used && strcmp(g_trials[i].domain, domain) == 0) {
            return &g_trials[i];
        }
    }
    return NULL;
}

static void trial_drop(const char *domain)
{
    struct ctl_trial *t = trial_find(domain);

    if (t != NULL) {
        t->used = 0;
    }
}

/* <document>.pending, .pending.undone, .pending.confirmed, .prev. */
static void trial_path(char *out, size_t outsz, const char *docpath, const char *suffix)
{
    snprintf(out, outsz, "%s%s", docpath, suffix);
}

static const char *ctl_path(struct v5webd *d, const char *name)
{
    if (strcmp(name, "wifi") == 0) {
        return d->up.wifi_user;
    }
    if (strcmp(name, "dhcp") == 0) {
        return d->up.dhcp_user;
    }
    if (strcmp(name, "ports") == 0) {
        return d->up.portmap;
    }
    if (strcmp(name, "uplink") == 0) {
        return d->up.uplink_doc;
    }
    if (strcmp(name, "qos") == 0) {
        return d->up.qos_user;
    }
    if (strcmp(name, "wan") == 0) {
        return d->up.wan_policy;
    }
    if (strcmp(name, "modem") == 0) {
        return d->up.modem_user;
    }
    if (strcmp(name, "usb") == 0) {
        return d->up.usb_conf;
    }
    return NULL;
}

/* Read a whole file. 0 ok, -1 missing/unreadable/empty/too big. */
static int ctl_slurp(const char *path, char *out, size_t outsz, size_t *len)
{
    int fd;
    ssize_t n;
    size_t got = 0;

    if (path == NULL || outsz < 2) {
        return -1;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    while (got + 1 < outsz) {
        n = read(fd, out + got, outsz - 1 - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        got += (size_t)n;
    }
    close(fd);
    out[got] = '\0';
    if (len != NULL) {
        *len = got;
    }
    return 0;
}

/* Write a whole file atomically: <path>.tmp, fsync, rename. 0600 by default -
 * every document and secret here is root-only. */
static int ctl_put(const char *path, const char *data, size_t len, int mode)
{
    char tmp[300];
    int fd;

    if (path == NULL || strlen(path) + 5 >= sizeof(tmp)) {
        return -1;
    }
    ensure_parent(path);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) {
        return -1;
    }
    if (write_all(fd, data, len) != 0 || fsync(fd) != 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* One audit row: ts_ms, domain, changed, result, reverted. Rotated at 4 MiB
 * with one older copy, the same discipline as the lag ledger. */
static void ctl_audit(struct v5webd *d, const char *domain, const char *changed,
                      const char *result, int reverted)
{
    char line[512];
    char path[300], old[304];
    struct stat st;
    int fd, n;

    if (d->up.control_audit == NULL) {
        return;
    }
    if (stat(d->up.control_audit, &st) == 0 && st.st_size > CTL_AUDIT_ROTATE) {
        snprintf(old, sizeof(old), "%s.1", d->up.control_audit);
        (void)rename(d->up.control_audit, old);
    }
    snprintf(path, sizeof(path), "%s", d->up.control_audit);
    ensure_parent(path);
    n = snprintf(line, sizeof(line), "%llu\t%s\t%s\t%s\t%d\n",
                 (unsigned long long)lg_now_ms(), domain, changed[0] != '\0' ? changed : "-",
                 result, reverted);
    if (n <= 0 || (size_t)n >= sizeof(line)) {
        return;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) {
        return;
    }
    (void)write_all(fd, line, (size_t)n);
    close(fd);
}

/* The keys whose value differs between two data objects, as a JSON array body
 * ("a","b"). Bounded to eight names: a page that changed nine things is a page
 * that replaced the document, and the list is a hint, not a ledger. */
static void ctl_key_diff(const struct lg_json *a, const struct lg_json *b, struct lg_buf *out)
{
    int n = 0;

    for (size_t i = 0; b != NULL && i < b->count && n < 8; i++) {
        const char *k = b->keys[i];
        const struct lg_json *av = a != NULL ? lg_json_obj_get(a, k) : NULL;
        int same = 0;
        if (av != NULL) {
            struct lg_buf x, y;
            lg_buf_init(&x);
            lg_buf_init(&y);
            if (lg_json_serialize(av, &x) == 0 && lg_json_serialize(b->values[i], &y) == 0 &&
                x.len == y.len && memcmp(x.data, y.data, x.len) == 0) {
                same = 1;
            }
            lg_buf_free(&x);
            lg_buf_free(&y);
        }
        if (!same) {
            if (n++ > 0) {
                lg_buf_putc(out, ',');
            }
            lg_buf_put_json_string(out, k);
        }
    }
    for (size_t i = 0; a != NULL && i < a->count && n < 8; i++) {
        if (lg_json_obj_get(b, a->keys[i]) == NULL) {
            if (n++ > 0) {
                lg_buf_putc(out, ',');
            }
            lg_buf_put_json_string(out, a->keys[i]);
        }
    }
}

/* The data object inside a wifi document (the document is an envelope; the
 * ports and dhcp documents are the data itself). */
static const struct lg_json *ctl_data_of(const struct lg_json *doc)
{
    const struct lg_json *inner;

    if (doc == NULL) {
        return NULL;
    }
    inner = lg_json_obj_get(doc, "data");
    return inner != NULL && inner->type == LG_JSON_OBJ ? inner : doc;
}

/* Parse a document file; *doc out (NULL when absent), *data is its data object. */
static int ctl_open_doc(const char *path, struct lg_json **doc, const struct lg_json **data,
                        char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;

    *doc = NULL;
    *data = NULL;
    if (path == NULL || ctl_slurp(path, text, sizeof(text), &len) != 0) {
        return -1;
    }
    *doc = lg_json_parse(text, err, errsz);
    if (*doc == NULL) {
        return -1;
    }
    *data = ctl_data_of(*doc);
    return 0;
}

/* Run one of the domain's programs. 0 on exit 0, else the program's own words
 * (its stdout, which is where these checkers report) in err. */
static int ctl_run(const char *bin, char *const argv[], char *err, size_t errsz, int timeout_ms)
{
    char out[2048];
    int rc = run_tool(bin, argv, out, sizeof(out), timeout_ms);

    if (rc != 0) {
        snprintf(err, errsz, "%s", out[0] != '\0' ? out : "the check failed");
    }
    return rc;
}

/* ---- wifi -------------------------------------------------------------- */

static const char k_wifi_default[] =
    "{\"ssid\":\"V5-WiFi\",\"security\":\"wpa2\","
    "\"bands\":{\"2g\":{\"enabled\":true,\"channel\":6,\"width\":20},"
    "\"5g\":{\"enabled\":true,\"channel\":36,\"width\":160}},"
    "\"mlo\":{\"enabled\":true},"
    "\"guest\":{\"ssid\":\"V5-WiFi-Guest\",\"enabled\":true}}";

static int ctl_ssid_ok(const char *s)
{
    size_t n;

    if (s == NULL) {
        return 0;
    }
    n = strlen(s);
    if (n < 1 || n > 32) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) {
            return 0;
        }
    }
    return 1;
}

/* The two forms the generator accepts: 64 hex digits (a pre-derived PSK) or an
 * 8..63 character printable passphrase. Anything else would make hostapd exit
 * instead of starting an AP, which is the failure mode this refuses. */
static int ctl_psk_ok(const char *s)
{
    size_t n = s != NULL ? strlen(s) : 0;

    if (n == 64) {
        for (size_t i = 0; i < 64; i++) {
            char c = s[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                return 0;
            }
        }
        return 1;
    }
    if (n < 8 || n > 63) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c > 0x7e) {
            return 0;
        }
    }
    return 1;
}

static int wifi_build(struct v5webd *d, const struct lg_json *data, struct ctl_out *o, char *err,
                      size_t errsz)
{
    const char *ssid;
    const char *sec;
    const struct lg_json *guest;
    const char *psk;
    const char *gpsk;
    const char *gssid = "";
    int b2g_enabled = 1, b5g_enabled = 1, mlo_enabled = 1, guest_enabled = 1;
    int b2g_channel = 6, b2g_width = 20, b5g_channel = 36, b5g_width = 160;
    struct lg_buf b;

    (void)d;
    if (data == NULL || data->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "wifi: data must be an object");
        return -1;
    }
    ssid = lg_json_get_str(data, "ssid", NULL);
    sec = lg_json_get_str(data, "security", "wpa2");
    guest = lg_json_obj_get(data, "guest");
    psk = lg_json_get_str(data, "passphrase", NULL);
    gpsk = lg_json_get_str(data, "guest_passphrase", NULL);

    if (!ctl_ssid_ok(ssid)) {
        snprintf(err, errsz, "ssid: 1..32 bytes, no control characters");
        return -1;
    }
    /* The radio's own topology (ADR-0032): which bands are on, on which
     * channel and how wide, and whether the two links form one MLD. The page's
     * checkboxes and selects land here; S35lan reads the same keys from
     * wifi.env, so a boot and a page cannot disagree. */
    {
        const struct lg_json *bands = lg_json_obj_get(data, "bands");
        const struct lg_json *b2 = bands != NULL ? lg_json_obj_get(bands, "2g") : NULL;
        const struct lg_json *b5 = bands != NULL ? lg_json_obj_get(bands, "5g") : NULL;
        const struct lg_json *mlo = lg_json_obj_get(data, "mlo");
        static const int ch5[] = { 36, 40, 44, 48, 149, 153, 157, 161 };

        b2g_enabled = b2 != NULL ? lg_json_get_bool(b2, "enabled", 1) : 1;
        b5g_enabled = b5 != NULL ? lg_json_get_bool(b5, "enabled", 1) : 1;
        b2g_channel = b2 != NULL ? (int)lg_json_get_int(b2, "channel", 6) : 6;
        b2g_width = b2 != NULL ? (int)lg_json_get_int(b2, "width", 20) : 20;
        b5g_channel = b5 != NULL ? (int)lg_json_get_int(b5, "channel", 36) : 36;
        b5g_width = b5 != NULL ? (int)lg_json_get_int(b5, "width", 160) : 160;
        mlo_enabled = mlo != NULL ? lg_json_get_bool(mlo, "enabled", 1) : 1;
        if (!b2g_enabled && !b5g_enabled) {
            snprintf(err, errsz, "bands: at least one band must stay on");
            return -1;
        }
        if (b2g_channel < 1 || b2g_channel > 13) {
            snprintf(err, errsz, "bands.2g.channel: 1..13");
            return -1;
        }
        if (b2g_width != 20 && b2g_width != 40) {
            snprintf(err, errsz, "bands.2g.width: 20 or 40");
            return -1;
        }
        if (b2g_width == 40 && b2g_channel > 7) {
            snprintf(err, errsz, "bands.2g: 40 MHz needs a primary channel of 1..7 (HT40+)");
            return -1;
        }
        {
            int known = 0;
            for (size_t i = 0; i < sizeof(ch5) / sizeof(ch5[0]); i++) {
                if (ch5[i] == b5g_channel) {
                    known = 1;
                }
            }
            if (!known) {
                snprintf(err, errsz, "bands.5g.channel: 36, 40, 44, 48, 149, 153, 157 or 161");
                return -1;
            }
        }
        if (b5g_width != 20 && b5g_width != 40 && b5g_width != 80 && b5g_width != 160) {
            snprintf(err, errsz, "bands.5g.width: 20, 40, 80 or 160");
            return -1;
        }
        if (b5g_width == 160 && b5g_channel > 48) {
            /* 160 MHz spans 36-64 with center ch50; CN regulatory disables
             * 100-144, so this is the only 160 MHz layout on this board. */
            snprintf(err, errsz, "bands.5g: 160 MHz needs a primary channel of 36..48");
            return -1;
        }
        if (mlo_enabled && !(b2g_enabled && b5g_enabled)) {
            snprintf(err, errsz, "mlo: needs both bands on (one MLD is two links)");
            return -1;
        }
    }
    guest_enabled = 1;
    if (lg_json_obj_get(data, "guest") != NULL &&
        lg_json_obj_get(lg_json_obj_get(data, "guest"), "enabled") != NULL) {
        guest_enabled = lg_json_get_bool(lg_json_obj_get(data, "guest"), "enabled", 1);
    }
    if (strcmp(sec, "wpa2") != 0 && strcmp(sec, "wpa3") != 0) {
        snprintf(err, errsz, "security: wpa2 or wpa3");
        return -1;
    }
    if (guest == NULL || guest->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "guest: an object with the guest SSID is required");
        return -1;
    }
    gssid = lg_json_get_str(guest, "ssid", "");
    if (!ctl_ssid_ok(gssid)) {
        snprintf(err, errsz, "guest.ssid: 1..32 bytes, no control characters");
        return -1;
    }
    if (strcmp(gssid, ssid) == 0) {
        snprintf(err, errsz, "guest.ssid must differ from ssid");
        return -1;
    }
    if (psk != NULL && !ctl_psk_ok(psk)) {
        snprintf(err, errsz, "passphrase: 8..63 printable characters, or 64 hex digits");
        return -1;
    }
    if (gpsk != NULL && !ctl_psk_ok(gpsk)) {
        snprintf(err, errsz, "guest_passphrase: 8..63 printable characters, or 64 hex digits");
        return -1;
    }
    if (psk != NULL) {
        o->psk.present = 1;
        snprintf(o->psk.value, sizeof(o->psk.value), "%s", psk);
    }
    if (gpsk != NULL) {
        o->guest_psk.present = 1;
        snprintf(o->guest_psk.value, sizeof(o->guest_psk.value), "%s", gpsk);
    }

    /* No timestamp: an identical document must stay byte-identical, or the
     * idempotence check would apply it again on every poll. */
    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":\"v5.wifi.v1\",\"version\":1,\"data\":{\"ssid\":");
    lg_buf_put_json_string(&b, ssid);
    lg_buf_puts(&b, ",\"security\":");
    lg_buf_put_json_string(&b, sec);
    lg_buf_puts(&b, ",\"bands\":{\"2g\":{\"enabled\":");
    lg_buf_puts(&b, b2g_enabled ? "true" : "false");
    lg_buf_puts(&b, ",\"channel\":");
    lg_buf_put_json_int(&b, b2g_channel);
    lg_buf_puts(&b, ",\"width\":");
    lg_buf_put_json_int(&b, b2g_width);
    lg_buf_puts(&b, "},\"5g\":{\"enabled\":");
    lg_buf_puts(&b, b5g_enabled ? "true" : "false");
    lg_buf_puts(&b, ",\"channel\":");
    lg_buf_put_json_int(&b, b5g_channel);
    lg_buf_puts(&b, ",\"width\":");
    lg_buf_put_json_int(&b, b5g_width);
    lg_buf_puts(&b, "}},\"mlo\":{\"enabled\":");
    lg_buf_puts(&b, mlo_enabled ? "true" : "false");
    lg_buf_puts(&b, "},\"guest\":{\"ssid\":");
    lg_buf_put_json_string(&b, gssid);
    lg_buf_puts(&b, ",\"enabled\":");
    lg_buf_puts(&b, guest_enabled ? "true" : "false");
    lg_buf_puts(&b, "}}}");
    if (b.failed || b.len + 1 > sizeof(o->doc)) {
        lg_buf_free(&b);
        snprintf(err, errsz, "wifi: the document did not fit");
        return -1;
    }
    memcpy(o->doc, b.data, b.len);
    o->doc[b.len] = '\0';
    o->doclen = b.len;
    lg_buf_free(&b);
    return 0;
}

/* The rendered wifi.env: the only thing the boot chain and the applier read,
 * so a shell-unsafe byte can never become a command. 0600. */
static int ctl_squote(char *out, size_t outsz, const char *value)
{
    size_t n = 0;

    if (outsz < 3) {
        return -1;
    }
    out[n++] = '\'';
    for (const char *p = value; *p != '\0'; p++) {
        if (*p == '\'') {
            if (n + 4 >= outsz) {
                return -1;
            }
            memcpy(out + n, "'\\''", 4);
            n += 4;
        } else {
            if (n + 2 >= outsz) {
                return -1;
            }
            out[n++] = *p;
        }
    }
    out[n++] = '\'';
    out[n] = '\0';
    return 0;
}

static int ctl_wifi_env(struct v5webd *d, const struct lg_json *data, char *err, size_t errsz)
{
    char ssid[160], gssid[160], sec[32];
    struct lg_buf b;

    if (data == NULL) {
        snprintf(err, errsz, "wifi: no data to render");
        return -1;
    }
    if (ctl_squote(ssid, sizeof(ssid), lg_json_get_str(data, "ssid", "")) != 0 ||
        ctl_squote(gssid, sizeof(gssid), lg_json_get_str(data, "guest.ssid", "")) != 0) {
        snprintf(err, errsz, "wifi: the document did not fit the env");
        return -1;
    }
    snprintf(sec, sizeof(sec), "%s", lg_json_get_str(data, "security", "wpa2"));
    lg_buf_init(&b);
    lg_buf_puts(&b, "# rendered by v5webd from /data/v5/etc/wifi.json - do not edit\n");
    lg_buf_putf(&b, "WIFI_SSID=%s\n", ssid);
    lg_buf_putf(&b, "WIFI_SECURITY=%s\n", sec);
    lg_buf_putf(&b, "WIFI_GUEST_SSID=%s\n", gssid);
    /* The radio's topology, read by S35lan (boot) and v5wifi-apply (a page's
     * change). Absent keys mean the shipped behaviour in both readers. */
    {
        const struct lg_json *bands = lg_json_obj_get(data, "bands");
        const struct lg_json *b2 = bands != NULL ? lg_json_obj_get(bands, "2g") : NULL;
        const struct lg_json *b5 = bands != NULL ? lg_json_obj_get(bands, "5g") : NULL;
        const struct lg_json *mlo = lg_json_obj_get(data, "mlo");
        const struct lg_json *guest = lg_json_obj_get(data, "guest");
        int g_enabled = 1;

        if (guest != NULL && lg_json_obj_get(guest, "enabled") != NULL) {
            g_enabled = lg_json_get_bool(guest, "enabled", 1);
        }
        lg_buf_putf(&b, "WIFI_2G=%d\n", b2 != NULL ? lg_json_get_bool(b2, "enabled", 1) : 1);
        lg_buf_putf(&b, "WIFI_5G=%d\n", b5 != NULL ? lg_json_get_bool(b5, "enabled", 1) : 1);
        lg_buf_putf(&b, "WIFI_MLO=%d\n", mlo != NULL ? lg_json_get_bool(mlo, "enabled", 1) : 1);
        lg_buf_putf(&b, "WIFI_GUEST=%d\n", g_enabled);
        lg_buf_putf(&b, "WIFI_2G_CHANNEL=%d\n", b2 != NULL ? (int)lg_json_get_int(b2, "channel", 6) : 6);
        lg_buf_putf(&b, "WIFI_2G_WIDTH=%d\n", b2 != NULL ? (int)lg_json_get_int(b2, "width", 20) : 20);
        lg_buf_putf(&b, "WIFI_5G_CHANNEL=%d\n", b5 != NULL ? (int)lg_json_get_int(b5, "channel", 36) : 36);
        lg_buf_putf(&b, "WIFI_5G_WIDTH=%d\n", b5 != NULL ? (int)lg_json_get_int(b5, "width", 160) : 160);
    }
    if (b.failed || d->up.wifi_env == NULL ||
        ctl_put(d->up.wifi_env, b.data, b.len, 0600) != 0) {
        lg_buf_free(&b);
        snprintf(err, errsz, "wifi: cannot write %s", d->up.wifi_env != NULL ? d->up.wifi_env : "wifi.env");
        return -1;
    }
    lg_buf_free(&b);
    return 0;
}

static int wifi_view(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;
    struct lg_json *doc = NULL;
    const struct lg_json *data = NULL;
    struct stat st;
    int first = 1;

    (void)err;
    (void)errsz;
    if (d->up.wifi_user != NULL && ctl_slurp(d->up.wifi_user, text, sizeof(text), &len) == 0) {
        char perr[96];
        doc = lg_json_parse(text, perr, sizeof(perr));
        data = ctl_data_of(doc);
    }
    lg_buf_puts(out, "{\"data\":");
    if (data != NULL && data->type == LG_JSON_OBJ) {
        (void)lg_json_serialize(data, out);
    } else {
        lg_buf_puts(out, k_wifi_default);
    }
    lg_buf_puts(out, ",\"defaults\":");
    lg_buf_puts(out, k_wifi_default);
    /* The live half: what the kernel says each AP is beaconing. This is the
     * proof; the document is only the intention. */
    lg_buf_puts(out, ",\"live\":{\"ssids\":{");
    {
        static const char *names[4] = { "ap-mld0", "ap-guest", "wlan0", "wlan1" };

        for (int i = 0; i < 4; i++) {
            char raw[256], ssid[256];
            char *full[5] = { d->v5wifid, (char *)"dev", (char *)names[i], (char *)"ssid", NULL };

            if (run_tool(d->v5wifid, full, raw, sizeof(raw), 2000) != 0) {
                continue;
            }
            snprintf(ssid, sizeof(ssid), "%s", raw);
            if (!first) {
                lg_buf_putc(out, ',');
            }
            first = 0;
            lg_buf_put_json_string(out, names[i]);
            lg_buf_putc(out, ':');
            lg_buf_put_json_string(out, ssid);
        }
    }
    lg_buf_puts(out, "},\"topology\":");
    {
        /* Which AP netdevs exist right now. It is what S35lan leaves behind, so
         * it tells "the document asks for 5 GHz only" apart from "the driver
         * found no radio" - two states a page must not conflate. */
        struct stat s;
        int two = stat("/sys/class/net/wlan0", &s) == 0;
        int five = stat("/sys/class/net/wlan1", &s) == 0;
        int mld = stat("/sys/class/net/ap-mld0", &s) == 0;
        lg_buf_puts(out, "{\"mld\":");
        lg_buf_puts(out, mld ? "true" : "false");
        lg_buf_puts(out, ",\"wlan0\":");
        lg_buf_puts(out, two ? "true" : "false");
        lg_buf_puts(out, ",\"wlan1\":");
        lg_buf_puts(out, five ? "true" : "false");
        lg_buf_puts(out, "}");
    }
    lg_buf_puts(out, ",\"psk_set\":");
    lg_buf_puts(out, (stat(d->wifi_psk, &st) == 0 && st.st_size > 0) ? "true" : "false");
    lg_buf_puts(out, ",\"guest_psk_set\":");
    lg_buf_puts(out, (stat(d->wifi_guest_psk, &st) == 0 && st.st_size > 0) ? "true" : "false");
    /* Two braces: one closes "live", one closes the view. The single brace this
     * used to write left the body unterminated, so GET /api/v1/control/wifi
     * answered invalid JSON and the page's adopt() never ran - measured on
     * dev.16 (16 opens, 15 closes; the WiFi page showed empty fields). */
    lg_buf_puts(out, "}}");
    lg_json_free(doc);
    return 0;
}

static int wifi_apply(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                      size_t errsz)
{
    struct lg_json *doc = NULL;
    const struct lg_json *data = NULL;
    char jerr[96];
    char msg[1024];
    char *argv[3];
    const char *want_ssid;

    if (path == NULL) {
        data = lg_json_parse(k_wifi_default, jerr, sizeof(jerr));
        if (data == NULL) {
            snprintf(err, errsz, "wifi: the default document does not parse");
            return -1;
        }
        doc = (struct lg_json *)data;
    } else if (ctl_open_doc(path, &doc, &data, jerr, sizeof(jerr)) != 0 || data == NULL) {
        snprintf(err, errsz, "wifi: %s", jerr[0] != '\0' ? jerr : "the document does not parse");
        lg_json_free(doc);
        return -1;
    }
    if (ctl_wifi_env(d, data, err, errsz) != 0) {
        lg_json_free(doc);
        return -1;
    }
    want_ssid = lg_json_get_str(data, "ssid", "");
    argv[0] = d->wifi_script;
    argv[1] = NULL;
    if (ctl_run(d->wifi_script, argv, msg, sizeof(msg), 30000) != 0) {
        snprintf(err, errsz, "wifi: %s", msg);
        lg_json_free(doc);
        return -1;
    }
    /* The kernel's answer, per interface that exists. An absent interface is
     * not a failure (the band may be off); a present one with the wrong SSID is. */
    lg_buf_puts(verify, "{\"ssids\":{");
    {
        int first = 1, checked = 0;
        static const char *names[3] = { "ap-mld0", "ap-guest", "wlan0" };
        for (int i = 0; i < 3; i++) {
            char raw[256], ssid[256];
            char *full[5] = { d->v5wifid, (char *)"dev", (char *)names[i], (char *)"ssid", NULL };
            const char *want = want_ssid;

            if (run_tool(d->v5wifid, full, raw, sizeof(raw), 2000) != 0) {
                continue;
            }
            snprintf(ssid, sizeof(ssid), "%s", raw);
            checked++;
            if (strcmp(names[i], "ap-guest") == 0) {
                const struct lg_json *guest = lg_json_obj_get(data, "guest");
                want = lg_json_get_str(guest, "ssid", "");
            }
            if (!first) {
                lg_buf_putc(verify, ',');
            }
            first = 0;
            lg_buf_put_json_string(verify, names[i]);
            lg_buf_putc(verify, ':');
            lg_buf_put_json_string(verify, ssid);
            if (strcmp(ssid, want) != 0) {
                snprintf(err, errsz, "wifi: %s beacons \"%s\", the document asks for \"%s\"",
                         names[i], ssid, want);
                lg_buf_puts(verify, "}}");
                lg_json_free(doc);
                return -1;
            }
        }
        if (checked == 0) {
            /* No AP answered. Two very different states reach this line: a
             * radio that exists but refused the profile (a control failure the
             * page must show as one), and a box whose wireless hardware did not
             * probe at all - measured on this unit 2026-11-20: mt7996e failed
             * with "Failed to get patch semaphore", /sys/class/ieee80211 is
             * empty. The second is a hardware fact, not a verdict on the
             * document, so the document is accepted for the next boot and the
             * answer says why nothing was proved. */
            struct stat st_ap;
            int have_phy = 0;
            DIR *dphy = opendir("/sys/class/ieee80211");

            if (dphy != NULL) {
                struct dirent *e;
                while ((e = readdir(dphy)) != NULL) {
                    if (strncmp(e->d_name, "phy", 3) == 0) {
                        have_phy = 1;
                        break;
                    }
                }
                closedir(dphy);
            }
            if (!have_phy && stat("/sys/class/net/ap-mld0", &st_ap) != 0 &&
                stat("/sys/class/net/wlan0", &st_ap) != 0) {
                /* Close "ssids" and the object, then say what was proved:
                 * nothing, because there is no phy to prove it on. */
                lg_buf_puts(verify, "},\"radio\":\"absent\",\"note\":"
                                    "\"no phy: the document is saved for the next boot\"}");
                lg_json_free(doc);
                return 0;
            }
            snprintf(err, errsz, "wifi: no AP interface answered (the radio may be down)");
            lg_buf_puts(verify, "}}");
            lg_json_free(doc);
            return -1;
        }
    }
    lg_buf_puts(verify, "}}");
    lg_json_free(doc);
    return 0;
}

/* ---- dhcp -------------------------------------------------------------- */

static int dhcp_build(struct v5webd *d, const struct lg_json *data, struct ctl_out *o, char *err,
                      size_t errsz)
{
    (void)d;
    if (data == NULL || data->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "dhcp: data must be the v5.dhcp.v1 document");
        return -1;
    }
    if (strcmp(lg_json_get_str(data, "schema", ""), "v5.dhcp.v1") != 0) {
        snprintf(err, errsz, "dhcp: schema must be v5.dhcp.v1");
        return -1;
    }
    /* The document is the model's own format, byte for byte: the owner judges
     * it, and a re-serialization here would be a second opinion. */
    {
        struct lg_buf b;
        lg_buf_init(&b);
        if (lg_json_serialize(data, &b) != 0 || b.len + 1 > sizeof(o->doc)) {
            lg_buf_free(&b);
            snprintf(err, errsz, "dhcp: the document did not fit");
            return -1;
        }
        memcpy(o->doc, b.data, b.len);
        o->doc[b.len] = '\0';
        o->doclen = b.len;
        lg_buf_free(&b);
    }
    return 0;
}

static int dhcp_check(struct v5webd *d, const char *path, char *err, size_t errsz)
{
    char *argv[5];

    argv[0] = d->v5dhcp;
    argv[1] = (char *)"check";
    argv[2] = (char *)"--config";
    argv[3] = (char *)path;
    argv[4] = NULL;
    return ctl_run(d->v5dhcp, argv, err, errsz, 5000);
}

static int dhcp_view(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;
    struct lg_json *doc = NULL;
    const struct lg_json *data = NULL;
    struct stat st;
    char jerr[96];

    if (d->up.dhcp_user != NULL && ctl_slurp(d->up.dhcp_user, text, sizeof(text), &len) == 0) {
        doc = lg_json_parse(text, jerr, sizeof(jerr));
        data = ctl_data_of(doc);
    }
    lg_buf_puts(out, "{\"data\":");
    if (data != NULL && data->type == LG_JSON_OBJ) {
        (void)lg_json_serialize(data, out);
    } else {
        struct lg_json *def = NULL;
        const struct lg_json *dd = NULL;
        if (ctl_open_doc(d->up.dhcp_model, &def, &dd, jerr, sizeof(jerr)) == 0 && dd != NULL) {
            (void)lg_json_serialize(dd, out);
        } else {
            lg_buf_puts(out, "null");
        }
        lg_json_free(def);
    }
    lg_buf_puts(out, ",\"defaults\":");
    {
        struct lg_json *def = NULL;
        const struct lg_json *dd = NULL;
        if (ctl_open_doc(d->up.dhcp_model, &def, &dd, jerr, sizeof(jerr)) == 0 && dd != NULL) {
            (void)lg_json_serialize(dd, out);
        } else {
            lg_buf_puts(out, "null");
        }
        lg_json_free(def);
    }
    lg_buf_puts(out, ",\"live\":{\"config\":");
    lg_buf_put_json_string(out, d->dhcp_out);
    lg_buf_puts(out, ",\"config_present\":");
    lg_buf_puts(out, stat(d->dhcp_out, &st) == 0 ? "true" : "false");
    lg_buf_puts(out, "}");
    lg_buf_puts(out, "}");
    (void)err;
    (void)errsz;
    lg_json_free(doc);
    return 0;
}

static int dhcp_apply(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                      size_t errsz)
{
    const char *conf = path != NULL ? path : d->up.dhcp_model;
    char msg[2048];
    char range[96] = "";
    char *argv[10];
    int n = 0;
    int rc;

    argv[n++] = d->v5dhcp;
    argv[n++] = (char *)"apply";
    argv[n++] = (char *)"--config";
    argv[n++] = (char *)conf;
    argv[n++] = (char *)"--out";
    argv[n++] = d->dhcp_out;
    if (d->dhcp_pid[0] != '\0' && access(d->dhcp_pid, R_OK) == 0) {
        argv[n++] = (char *)"--reload-pid";
        argv[n++] = d->dhcp_pid;
    }
    argv[n] = NULL;
    rc = run_tool(d->v5dhcp, argv, msg, sizeof(msg), 10000);
    if (rc != 0) {
        snprintf(err, errsz, "dhcp: %s", msg[0] != '\0' ? msg : "apply failed");
        return -1;
    }
    /* The rendered file is the fact: the range the box would hand out. */
    {
        static char rendered[64 * 1024];
        size_t len = 0;
        struct lg_json *doc = NULL;
        const struct lg_json *data = NULL;
        char jerr[96];
        const struct lg_json *pools;
        const char *start = NULL, *end = NULL;

        if (ctl_slurp(conf, rendered, sizeof(rendered), &len) != 0) {
            snprintf(err, errsz, "dhcp: the document vanished after apply");
            return -1;
        }
        doc = lg_json_parse(rendered, jerr, sizeof(jerr));
        if (doc == NULL) {
            snprintf(err, errsz, "dhcp: %s", jerr);
            return -1;
        }
        data = ctl_data_of(doc);
        pools = data != NULL ? lg_json_obj_get(data, "pools") : NULL;
        for (size_t i = 0; pools != NULL && i < lg_json_len(pools); i++) {
            const struct lg_json *p = lg_json_at(pools, i);
            if (p == NULL || lg_json_get_bool(p, "enabled", 1) == 0) {
                continue;
            }
            if (strcmp(lg_json_get_str(p, "name", ""), "lan") == 0) {
                start = lg_json_get_str(p, "range_start", NULL);
                end = lg_json_get_str(p, "range_end", NULL);
            }
        }
        lg_json_free(doc);
        if (start != NULL && end != NULL) {
            static char rendered2[64 * 1024];
            size_t rlen = 0;
            if (ctl_slurp(d->dhcp_out, rendered2, sizeof(rendered2), &rlen) == 0 &&
                (strstr(rendered2, start) == NULL || strstr(rendered2, end) == NULL)) {
                snprintf(err, errsz, "dhcp: the rendered config does not carry %s-%s", start, end);
                return -1;
            }
            snprintf(range, sizeof(range), "%s-%s", start, end);
        }
    }
    lg_buf_puts(verify, "{\"config\":");
    lg_buf_put_json_string(verify, d->dhcp_out);
    lg_buf_puts(verify, ",\"range\":");
    lg_buf_put_json_string(verify, range);
    lg_buf_puts(verify, "}");
    return 0;
}

/* ---- ports (the forwards overlay and the DMZ) --------------------------- */

static int ports_build(struct v5webd *d, const struct lg_json *data, struct ctl_out *o, char *err,
                       size_t errsz)
{
    (void)d;
    if (data == NULL || data->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "ports: data must be the v5.portmap.v1 document");
        return -1;
    }
    if (strcmp(lg_json_get_str(data, "schema", ""), "v5.portmap.v1") != 0) {
        snprintf(err, errsz, "ports: schema must be v5.portmap.v1");
        return -1;
    }
    {
        struct lg_buf b;
        lg_buf_init(&b);
        if (lg_json_serialize(data, &b) != 0 || b.len + 1 > sizeof(o->doc)) {
            lg_buf_free(&b);
            snprintf(err, errsz, "ports: the document did not fit");
            return -1;
        }
        memcpy(o->doc, b.data, b.len);
        o->doc[b.len] = '\0';
        o->doclen = b.len;
        lg_buf_free(&b);
    }
    return 0;
}

static int ports_check(struct v5webd *d, const char *path, char *err, size_t errsz)
{
    char *argv[5];

    argv[0] = d->v5nft;
    argv[1] = (char *)"check";
    argv[2] = (char *)"--portmap";
    argv[3] = (char *)path;
    argv[4] = NULL;
    return ctl_run(d->v5nft, argv, err, errsz, 5000);
}

static int ports_view(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;
    struct lg_json *doc = NULL;
    const struct lg_json *data = NULL;
    char jerr[96];
    char msg[4096];
    char *argv[5];
    int rc;

    if (d->up.portmap != NULL && ctl_slurp(d->up.portmap, text, sizeof(text), &len) == 0) {
        doc = lg_json_parse(text, jerr, sizeof(jerr));
        data = ctl_data_of(doc);
    }
    lg_buf_puts(out, "{\"data\":");
    if (data != NULL && data->type == LG_JSON_OBJ) {
        (void)lg_json_serialize(data, out);
    } else {
        lg_buf_puts(out, "{\"schema\":\"v5.portmap.v1\",\"forwards\":[]}");
    }
    lg_buf_puts(out, ",\"defaults\":{\"schema\":\"v5.portmap.v1\",\"forwards\":[]}");
    /* live: the running table's own verdict about the overlay */
    argv[0] = d->v5nft;
    argv[1] = (char *)"status";
    argv[2] = (char *)"--portmap";
    argv[3] = (char *)(data != NULL ? d->up.portmap : "");
    argv[4] = NULL;
    rc = run_tool(d->v5nft, argv, msg, sizeof(msg), 5000);
    lg_buf_puts(out, ",\"live\":");
    if (rc == 0) {
        struct lg_json *st = lg_json_parse(msg, jerr, sizeof(jerr));
        if (st != NULL) {
            lg_buf_puts(out, "{\"table_present\":");
            lg_buf_puts(out, lg_json_get_bool(st, "table_present", 0) ? "true" : "false");
            lg_buf_puts(out, ",\"converged\":");
            {
                const struct lg_json *diff = lg_json_obj_get(st, "diff");
                lg_buf_puts(out, diff != NULL && lg_json_get_bool(diff, "converged", 0) ? "true"
                                                                                        : "false");
            }
            lg_buf_puts(out, "}");
            lg_json_free(st);
        } else {
            lg_buf_puts(out, "null");
        }
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "}");
    (void)err;
    (void)errsz;
    lg_json_free(doc);
    return 0;
}

static int ports_apply(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                       size_t errsz)
{
    const char *overlay = path != NULL ? path : "";
    char msg[2048];
    char *argv[5];
    int rc;

    argv[0] = d->v5nft;
    argv[1] = (char *)"apply";
    argv[2] = (char *)"--portmap";
    argv[3] = (char *)overlay;
    argv[4] = NULL;
    rc = run_tool(d->v5nft, argv, msg, sizeof(msg), 15000);
    if (rc != 0) {
        snprintf(err, errsz, "ports: %s", msg[0] != '\0' ? msg : "v5nft apply failed");
        return -1;
    }
    argv[1] = (char *)"status";
    rc = run_tool(d->v5nft, argv, msg, sizeof(msg), 5000);
    lg_buf_puts(verify, "{\"table_present\":false,\"converged\":false}");
    if (rc != 0) {
        snprintf(err, errsz, "ports: %s", msg[0] != '\0' ? msg : "status failed");
        return -1;
    }
    {
        char jerr[96];
        struct lg_json *st = lg_json_parse(msg, jerr, sizeof(jerr));
        const struct lg_json *diff;
        int present = st != NULL ? lg_json_get_bool(st, "table_present", 0) : 0;
        int converged = 0;

        diff = st != NULL ? lg_json_obj_get(st, "diff") : NULL;
        converged = diff != NULL ? lg_json_get_bool(diff, "converged", 0) : 0;
        lg_buf_free(verify);
        lg_buf_init(verify);
        lg_buf_puts(verify, "{\"table_present\":");
        lg_buf_puts(verify, present ? "true" : "false");
        lg_buf_puts(verify, ",\"converged\":");
        lg_buf_puts(verify, converged ? "true" : "false");
        lg_buf_puts(verify, "}");
        lg_json_free(st);
        if (!present || !converged) {
            snprintf(err, errsz, "ports: the running ruleset does not match the document");
            return -1;
        }
    }
    return 0;
}



/* ---- cellular (ADR-0032) ---------------------------------------------- *
 * The document is /data/v5/etc/modem.json (v5.modem.v1) and its owner is
 * v5modemd, the only process that speaks MIPC/AT: it validates the document
 * ("doc check"), applies it and reads every value back ("doc apply"), and
 * reports the live state ("doc show"). The view's "live" member is that
 * answer, so the page shows the modem's own numbers rather than the form's.
 */

static int modem_check(struct v5webd *d, const char *path, char *err, size_t errsz)
{
    char out[1024];
    char *argv[4];

    if (d->v5modemd[0] == '\0') {
        return 0;
    }
    argv[0] = d->v5modemd;
    argv[1] = (char *)"doc";
    argv[2] = (char *)"check";
    argv[3] = (char *)path;
    if (run_tool(d->v5modemd, argv, out, sizeof(out), 15000) != 0) {
        snprintf(err, errsz, "%s", out[0] != '\0' ? out : "the modem refused the document");
        return -1;
    }
    return 0;
}

static int modem_build(struct v5webd *d, const struct lg_json *data, struct ctl_out *o, char *err,
                       size_t errsz)
{
    struct lg_buf b;

    (void)d;
    if (data == NULL || data->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "modem: data must be an object");
        return -1;
    }
    lg_buf_init(&b);
    if (lg_json_serialize(data, &b) != 0 || b.len + 1 >= sizeof(o->doc)) {
        lg_buf_free(&b);
        snprintf(err, errsz, "modem: the document did not fit");
        return -1;
    }
    memcpy(o->doc, b.data, b.len);
    o->doc[b.len] = '\0';
    o->doclen = b.len;
    lg_buf_free(&b);
    return 0;
}

static void modem_live(struct v5webd *d, struct lg_buf *out)
{
    char raw[1024];
    char *argv[4];
    struct lg_json *doc;
    char jerr[96];

    if (d->v5modemd[0] == '\0') {
        lg_buf_puts(out, "null");
        return;
    }
    argv[0] = d->v5modemd;
    argv[1] = (char *)"doc";
    argv[2] = (char *)"show";
    argv[3] = NULL;
    if (run_tool(d->v5modemd, argv, raw, sizeof(raw), 15000) != 0) {
        lg_buf_puts(out, "null");
        return;
    }
    doc = lg_json_parse(raw, jerr, sizeof(jerr));
    if (doc == NULL) {
        lg_buf_puts(out, "null");
        return;
    }
    (void)lg_json_serialize(doc, out);
    lg_json_free(doc);
}

static int modem_view(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;
    struct lg_json *doc = NULL;
    const struct lg_json *data = NULL;
    char jerr[96] = "";

    (void)err;
    (void)errsz;
    if (d->up.modem_user != NULL && ctl_slurp(d->up.modem_user, text, sizeof(text), &len) == 0) {
        doc = lg_json_parse(text, jerr, sizeof(jerr));
        if (doc != NULL) {
            data = ctl_data_of(doc);
        }
    }
    lg_buf_puts(out, "{\"data\":");
    if (data != NULL && data->type == LG_JSON_OBJ) {
        (void)lg_json_serialize(data, out);
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, ",\"defaults\":{\"network_mode\":\"auto\",\"nr_mode\":\"sa_nsa\","
                     "\"band_lock\":{\"enabled\":false,\"lte\":\"\",\"nr\":\"\"},"
                     "\"cell_lock\":{\"enabled\":false,\"cells\":[]}}");
    lg_buf_puts(out, ",\"live\":");
    modem_live(d, out);
    lg_buf_puts(out, "}");
    lg_json_free(doc);
    return 0;
}

static int modem_apply(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                       size_t errsz)
{
    char out[2048];
    char *argv[4];

    if (path == NULL) {
        snprintf(err, errsz, "modem: the applier needs the document");
        return -1;
    }
    if (d->v5modemd[0] == '\0') {
        snprintf(err, errsz, "modem: no modem tool configured");
        return -1;
    }
    argv[0] = d->v5modemd;
    argv[1] = (char *)"doc";
    argv[2] = (char *)"apply";
    argv[3] = (char *)path;
    if (run_tool(d->v5modemd, argv, out, sizeof(out), 30000) != 0) {
        snprintf(err, errsz, "modem: %s", out[0] != '\0' ? out : "the modem refused the document");
        return -1;
    }
    /* The applier answers with the read-back the modem gave, including whether
     * a re-attach was started - the page shows that as "applied, re-selecting". */
    lg_buf_puts(verify, out[0] == '{' ? out : "{\"ok\":true}");
    return 0;
}

/* ---- egress modes (ADR-0032) ------------------------------------------ *
 * One document, five modes, two devices. The document is
 * /data/v5/etc/wan.policy, key=value, and its checker is v5netd's own parser -
 * the same code the arbiter runs at the next reconcile, so a page cannot save
 * a mode the box would then refuse. The applier is the shell script that
 * renders the runtime policy, hands the wire's default back to S36wan when a
 * mode change needs it, pokes the daemon and waits for the daemon's answer.
 */

static const char k_wan_default[] = "{\"mode\":\"cellular_preferred\",\"weight\":50}";

static const char *const k_wan_modes[] = { "cellular_only", "cellular_preferred",
                                           "ethernet_only", "ethernet_preferred", "split" };

static int wan_mode_known(const char *m)
{
    for (size_t i = 0; i < sizeof(k_wan_modes) / sizeof(k_wan_modes[0]); i++) {
        if (strcmp(m, k_wan_modes[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/* key=value lines, one key per line: the daemon's document, parsed with the
 * same discipline as uplink.conf (a value is never sourced as shell). */
static void wan_doc_parse(const char *text, char *mode, size_t modesz, int *weight)
{
    const char *p = text;

    *weight = 50;
    while (p != NULL && *p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t n = nl != NULL ? (size_t)(nl - p) : strlen(p);
        if (n > 5 && strncmp(p, "mode=", 5) == 0 && n - 5 < modesz) {
            memcpy(mode, p + 5, n - 5);
            mode[n - 5] = '\0';
        } else if (n > 7 && strncmp(p, "weight=", 7) == 0) {
            int w = atoi(p + 7);
            if (w > 0) {
                *weight = w;
            }
        }
        p = nl != NULL ? nl + 1 : NULL;
    }
}

static int wan_build(struct v5webd *d, const struct lg_json *data, struct ctl_out *o, char *err,
                     size_t errsz)
{
    const char *mode;
    long long weight = 50;

    (void)d;
    if (data == NULL || data->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "wan: data must be an object");
        return -1;
    }
    mode = lg_json_get_str(data, "mode", NULL);
    if (mode == NULL || !wan_mode_known(mode)) {
        snprintf(err, errsz,
                 "mode must be one of cellular_only, cellular_preferred, ethernet_only, "
                 "ethernet_preferred, split");
        return -1;
    }
    if (lg_json_obj_get(data, "weight") != NULL) {
        if (lg_json_get_int(data, "weight", 0) < 0) {
            snprintf(err, errsz, "weight must be a number");
            return -1;
        }
        weight = lg_json_get_int(data, "weight", 50);
    }
    if (weight < 5 || weight > 95) {
        snprintf(err, errsz, "weight must be 5..95 (the wire's share; the bearer takes the rest)");
        return -1;
    }
    snprintf(o->doc, sizeof(o->doc), "mode=%s\nweight=%lld\n", mode, weight);
    o->doclen = strlen(o->doc);
    return 0;
}

static int wan_check(struct v5webd *d, const char *path, char *err, size_t errsz)
{
    char out[1024];
    char *argv[4];

    if (d->v5netd[0] == '\0') {
        return 0;
    }
    argv[0] = d->v5netd;
    argv[1] = (char *)"check-policy";
    argv[2] = (char *)path;
    argv[3] = NULL;
    if (run_tool(d->v5netd, argv, out, sizeof(out), 5000) != 0) {
        snprintf(err, errsz, "%s", out[0] != '\0' ? out : "the egress checker refused it");
        return -1;
    }
    return 0;
}

/* The daemon's own answer, folded into the view's "live" member. */
static void wan_live(struct v5webd *d, struct lg_buf *out)
{
    struct lg_buf body;
    struct lg_json *doc = NULL;
    const struct lg_json *egress;
    char jerr[96];

    lg_buf_init(&body);
    if (d->up.netd_socket == NULL ||
        up_unix_json(d->up.netd_socket, "STATUS", &body, jerr, sizeof(jerr)) != 0) {
        lg_buf_puts(out, "null");
        lg_buf_free(&body);
        return;
    }
    doc = lg_json_parse(lg_buf_cstr(&body), jerr, sizeof(jerr));
    lg_buf_free(&body);
    if (doc == NULL) {
        lg_buf_puts(out, "null");
        return;
    }
    const struct lg_json *probe = lg_json_obj_get(doc, "probe");
    const char *path = probe != NULL ? lg_json_get_str(probe, "path", "") : "";

    lg_buf_puts(out, "{\"converged\":");
    lg_buf_puts(out, lg_json_get_bool(doc, "converged", 0) ? "true" : "false");
    lg_buf_puts(out, ",\"path\":");
    /* The path is the probe's own field in v5netd's status, not a top-level
     * one; a reader that looked at the top level showed "-" for a box that
     * knew its path (measured on dev.16). */
    lg_buf_put_json_string(out, path[0] != '\0' ? path : lg_json_get_str(doc, "path", ""));
    egress = lg_json_obj_get(doc, "egress");
    lg_buf_puts(out, ",\"egress\":");
    if (egress != NULL && egress->type == LG_JSON_OBJ) {
        (void)lg_json_serialize(egress, out);
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "}");
    lg_json_free(doc);
}

static int wan_view(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;
    char mode[32] = "";
    int weight = 50;
    int present = 0;

    (void)err;
    (void)errsz;
    if (d->up.wan_policy != NULL && ctl_slurp(d->up.wan_policy, text, sizeof(text), &len) == 0) {
        wan_doc_parse(text, mode, sizeof(mode), &weight);
        present = 1;
    }
    if (!present || !wan_mode_known(mode)) {
        snprintf(mode, sizeof(mode), "cellular_preferred");
        weight = 50;
    }
    lg_buf_puts(out, "{\"data\":{\"mode\":");
    lg_buf_put_json_string(out, mode);
    lg_buf_puts(out, ",\"weight\":");
    lg_buf_put_json_int(out, weight);
    lg_buf_puts(out, "},\"defaults\":");
    lg_buf_puts(out, k_wan_default);
    lg_buf_puts(out, ",\"live\":");
    wan_live(d, out);
    lg_buf_puts(out, "}");
    return 0;
}

static int wan_apply(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                     size_t errsz)
{
    char out[2048];
    char *argv[3];

    if (path == NULL) {
        snprintf(err, errsz, "wan: the applier needs the document");
        return -1;
    }
    if (d->wan_script[0] == '\0') {
        snprintf(err, errsz, "wan: no applier configured");
        return -1;
    }
    argv[0] = d->wan_script;
    argv[1] = (char *)path;
    argv[2] = NULL;
    if (run_tool(d->wan_script, argv, out, sizeof(out), 40000) != 0) {
        snprintf(err, errsz, "wan: %s", out[0] != '\0' ? out : "the applier failed");
        return -1;
    }
    /* The applier answers with one JSON object: the mode it proved, the weight
     * and whether the wired default is in place. */
    if (out[0] == '{') {
        lg_buf_puts(verify, out);
    }
    return 0;
}

/* ---- usb (Type-C LAN switch, ADR-0016 amendment 2026-12-07) -------------- *
 * One boolean key in /data/v5/etc/usb.conf: lan_bridge=1 (default) bridges
 * usb0 onto br-lan once S35lan establishes the bridge; lan_bridge=0 keeps usb0
 * on 169.254.9.1/16 in the usb mgmt zone.
 */

static int usb_doc_parse(const char *text, int *lan_bridge)
{
    const char *p = text;

    *lan_bridge = 1;
    while (p != NULL && *p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t n = nl != NULL ? (size_t)(nl - p) : strlen(p);
        if (n > 0 && p[n - 1] == '\r') {
            n--;
        }
        if (n == 12 && strncmp(p, "lan_bridge=0", 12) == 0) {
            *lan_bridge = 0;
        } else if (n == 12 && strncmp(p, "lan_bridge=1", 12) == 0) {
            *lan_bridge = 1;
        }
        p = nl != NULL ? nl + 1 : NULL;
    }
    return 0;
}

static int usb_build(struct v5webd *d, const struct lg_json *data, struct ctl_out *o, char *err,
                     size_t errsz)
{
    const struct lg_json *v;

    (void)d;
    if (data == NULL || data->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "usb: data must be an object");
        return -1;
    }
    v = lg_json_obj_get(data, "lan_bridge");
    if (v == NULL || v->type != LG_JSON_BOOL) {
        snprintf(err, errsz, "usb: lan_bridge must be a boolean");
        return -1;
    }
    snprintf(o->doc, sizeof(o->doc), "lan_bridge=%d\n", v->boolean ? 1 : 0);
    o->doclen = strlen(o->doc);
    return 0;
}

static int usb_view(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;
    int lan_bridge = 1;
    int present;
    int bridged;

    (void)err;
    (void)errsz;
    if (d->up.usb_conf != NULL && ctl_slurp(d->up.usb_conf, text, sizeof(text), &len) == 0) {
        (void)usb_doc_parse(text, &lan_bridge);
    }
    present = access("/sys/class/net/usb0", F_OK) == 0;
    bridged = access("/sys/class/net/br-lan/brif/usb0", F_OK) == 0;
    lg_buf_puts(out, "{\"data\":{\"lan_bridge\":");
    lg_buf_puts(out, lan_bridge ? "true" : "false");
    lg_buf_puts(out, "},\"defaults\":{\"lan_bridge\":true},\"live\":{\"present\":");
    lg_buf_puts(out, present ? "true" : "false");
    lg_buf_puts(out, ",\"bridged\":");
    lg_buf_puts(out, bridged ? "true" : "false");
    lg_buf_puts(out, "}}");
    return 0;
}

static int usb_apply(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                     size_t errsz)
{
    char out[2048];
    char *argv[3];

    if (d->usb_script[0] == '\0') {
        snprintf(err, errsz, "usb: no applier configured");
        return -1;
    }
    argv[0] = d->usb_script;
    argv[1] = (char *)path;
    argv[2] = NULL;
    if (run_tool(d->usb_script, argv, out, sizeof(out), 10000) != 0) {
        snprintf(err, errsz, "usb: %s", out[0] != '\0' ? out : "the applier failed");
        return -1;
    }
    if (out[0] == '{') {
        lg_buf_puts(verify, out);
    }
    return 0;
}

/* ---- uplink (the link: its address and its login) ----------------------- *
 * The document is the link's own, v5.uplink.doc.v1 (/data/v5/etc/uplink.json;
 * ADR-0054): one link, one way to get an address, one login or none. Its owner
 * is v5uplink, run with a fixed argv for everything only it knows - what the
 * document says when every default is written out, which settings a plugin's
 * manifest declares and whether a password's file is there, the two files the
 * boot chain reads, the image default, the packages installed - and the boot
 * script's own address path applies the address half, as v5wan-apply.sh
 * already calls it. This plane judges no setting and moves no route: it builds
 * the document from the page's data, keeps the passwords out of it, and proves
 * the box took the change by what v5netd reports and what the runner wrote.
 *
 * The address half is a trial (ADR-0055): an apply that moves it answers
 * `tentative`, and holds only when the operator confirms it inside the window.
 */

#define UPLINK_LINK_NAME "wan"           /* the one link this image ships */
#define UPLINK_SECRET_DIR "uplink/" UPLINK_LINK_NAME   /* a plugin's secrets, under the root */
#define UPLINK_LISTING_MAX (160 * 1024)  /* sixteen packages, each with a manifest */
#define UPLINK_DOC_MAX 16384             /* the document, as its owner bounds it */
#define UPLINK_TIMEOUT_MS 10000

static int json_same(const struct lg_json *a, const struct lg_json *b)
{
    struct lg_buf x, y;
    int same = 0;

    if (a == NULL || b == NULL) {
        return a == b;
    }
    lg_buf_init(&x);
    lg_buf_init(&y);
    if (lg_json_serialize(a, &x) == 0 && lg_json_serialize(b, &y) == 0 && x.len == y.len &&
        memcmp(x.data, y.data, x.len) == 0) {
        same = 1;
    }
    lg_buf_free(&x);
    lg_buf_free(&y);
    return same;
}

static const struct lg_json *uplink_link_of(const struct lg_json *doc)
{
    const struct lg_json *links = doc != NULL ? lg_json_obj_get(doc, "links") : NULL;

    return links != NULL && links->type == LG_JSON_OBJ
               ? lg_json_obj_get(links, UPLINK_LINK_NAME)
               : NULL;
}

/* The halves that moved between two documents: the address, the login, or
 * both - a link that came, went or was switched moves both, because the
 * address path and the restart each read the switch. */
static void uplink_changed(const struct lg_json *before, const struct lg_json *after,
                           struct lg_buf *out)
{
    static const char *const halves[] = { "address", "login" };
    const struct lg_json *b = uplink_link_of(before), *a = uplink_link_of(after);
    size_t n = 0;

    if (b == NULL || a == NULL ||
        !json_same(lg_json_obj_get(b, "enable"), lg_json_obj_get(a, "enable"))) {
        lg_buf_puts(out, "\"address\",\"login\"");
        return;
    }
    for (size_t i = 0; i < 2; i++) {
        if (!json_same(lg_json_obj_get(b, halves[i]), lg_json_obj_get(a, halves[i]))) {
            lg_buf_putf(out, "%s\"%s\"", n++ > 0 ? "," : "", halves[i]);
        }
    }
}

/* The owner's listing of its packages, kept while the directory keeps its
 * shape: the page asks with every refresh, and the owner is run only when
 * something there changed. */
static struct {
    char fingerprint[4096];
    char text[UPLINK_LISTING_MAX + 1];
    int have;
} g_plugins;

/* The directory's shape: every name, and for a package the time, size and
 * inode of its manifest - so a package installed, removed or replaced is seen. */
static void plugins_fingerprint(struct v5webd *d, struct lg_buf *fp)
{
    DIR *dir = d->up.uplink_dir != NULL ? opendir(d->up.uplink_dir) : NULL;
    struct dirent *ent;

    lg_buf_puts(fp, "none");
    while (dir != NULL && (ent = readdir(dir)) != NULL) {
        char path[512];
        struct stat st;

        lg_buf_putf(fp, "|%s", ent->d_name);
        if (snprintf(path, sizeof(path), "%s/%s/plugin.json", d->up.uplink_dir, ent->d_name) <
                (int)sizeof(path) &&
            stat(path, &st) == 0) {
            lg_buf_putf(fp, ":%lld:%lld:%llu", (long long)st.st_mtim.tv_sec, (long long)st.st_size,
                        (unsigned long long)st.st_ino);
        }
    }
    if (dir != NULL) {
        closedir(dir);
    }
}

/* The listing as the owner prints it, or NULL and the reason. One object, and
 * whole: a listing cut short is no listing. */
static const char *uplink_plugins_text(struct v5webd *d, char *err, size_t errsz)
{
    static char out[UPLINK_LISTING_MAX + 1];
    struct lg_buf fp;
    char jerr[96];
    char *argv[5];
    struct lg_json *probe;
    int rc;

    lg_buf_init(&fp);
    plugins_fingerprint(d, &fp);
    if (!g_plugins.have || fp.failed || strcmp(lg_buf_cstr(&fp), g_plugins.fingerprint) != 0) {
        argv[0] = d->uplink_tool;
        argv[1] = (char *)"plugins";
        argv[2] = (char *)"--plugins-dir";
        argv[3] = (char *)d->up.uplink_dir;
        argv[4] = NULL;
        rc = run_tool(d->uplink_tool, argv, out, sizeof(out), 3000);
        g_plugins.have = 0;
        probe = rc == 0 && out[0] == '{' ? lg_json_parse(out, jerr, sizeof(jerr)) : NULL;
        if (probe != NULL) {
            lg_json_free(probe);
            snprintf(g_plugins.fingerprint, sizeof(g_plugins.fingerprint), "%s", lg_buf_cstr(&fp));
            snprintf(g_plugins.text, sizeof(g_plugins.text), "%s", out);
            g_plugins.have = 1;
        } else {
            /* The owner's word is cut to the room there is, never past it. */
            snprintf(err, errsz, "the packages could not be listed: %.*s",
                     errsz > 36 ? (int)(errsz - 36) : 1,
                     rc != 0 ? (out[0] != '\0' ? out : "the owner did not answer")
                             : "the listing is not whole");
        }
    }
    lg_buf_free(&fp);
    return g_plugins.have ? g_plugins.text : NULL;
}

/* The fields the installed package `plugin` declares, from the owner's own
 * listing; NULL when it is not installed, or not valid. This plane reads a
 * manifest for one thing only - which keys are passwords - and never judges
 * one. */
static const struct lg_json *plugin_fields_of(const struct lg_json *listing, const char *plugin)
{
    const struct lg_json *list = lg_json_obj_get(listing, "plugins");

    if (list == NULL || list->type != LG_JSON_ARR) {
        return NULL;
    }
    for (size_t i = 0; i < list->count; i++) {
        const struct lg_json *p = lg_json_at(list, i);
        const struct lg_json *fields;

        if (p->type != LG_JSON_OBJ || strcmp(lg_json_get_str(p, "id", ""), plugin) != 0 ||
            !lg_json_get_bool(p, "ok", 0)) {
            continue;
        }
        fields = lg_json_obj_get(p, "fields");
        return fields != NULL && fields->type == LG_JSON_ARR ? fields : NULL;
    }
    return NULL;
}

static int plugin_key_is_password(const struct lg_json *fields, const char *key)
{
    if (fields == NULL) {
        return 0;
    }
    for (size_t i = 0; i < fields->count; i++) {
        const struct lg_json *f = lg_json_at(fields, i);

        if (f->type == LG_JSON_OBJ && strcmp(lg_json_get_str(f, "key", ""), key) == 0 &&
            strcmp(lg_json_get_str(f, "type", ""), "password") == 0) {
            return 1;
        }
    }
    return 0;
}

static const char *uplink_secrets_root(struct v5webd *d)
{
    return d->up.uplink_secrets;
}

/* data is {"links": {...}} - the document without its schema line. The
 * document is built from it with every password taken out: a password is a
 * file under the secrets root, which the owner's checker judges and a run
 * reads (ADR-0054). Which keys are passwords is the installed package's own
 * word, from the owner's listing. */
static int uplink_build(struct v5webd *d, const struct lg_json *data, struct ctl_out *o,
                        char *err, size_t errsz)
{
    struct lg_buf text;
    struct lg_json *listing = NULL, *links = NULL;
    const struct lg_json *src, *fields;
    const char *ltext, *plugin;
    char lerr[160], jerr[96];
    int rc = -1;

    lg_buf_init(&text);
    if (data == NULL || data->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "uplink: data must be an object");
        goto out;
    }
    src = lg_json_obj_get(data, "links");
    if (src == NULL || src->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "uplink: data must carry links, an object");
        goto out;
    }
    ltext = uplink_plugins_text(d, lerr, sizeof(lerr));
    if (ltext == NULL) {
        snprintf(err, errsz, "uplink: %s", lerr);
        goto out;
    }
    listing = lg_json_parse(ltext, jerr, sizeof(jerr));
    if (listing == NULL) {
        snprintf(err, errsz, "uplink: the owner's listing of its packages is not JSON");
        goto out;
    }
    /* A copy of the links, which this plane may cut the passwords out of. */
    if (lg_json_serialize(src, &text) != 0 ||
        (links = lg_json_parse(lg_buf_cstr(&text), jerr, sizeof(jerr))) == NULL) {
        snprintf(err, errsz, "uplink: data does not hold a document");
        goto out;
    }
    for (size_t i = 0; i < links->count; i++) {
        struct lg_json *link = links->values[i], *login, *settings;

        if (link->type != LG_JSON_OBJ) {
            continue;
        }
        login = (struct lg_json *)lg_json_obj_get(link, "login");
        if (login == NULL || login->type != LG_JSON_OBJ ||
            strcmp(lg_json_get_str(login, "mode", ""), "plugin") != 0) {
            continue;
        }
        plugin = lg_json_get_str(login, "plugin", "");
        fields = plugin_fields_of(listing, plugin);
        settings = (struct lg_json *)lg_json_obj_get(login, "settings");
        for (size_t k = 0;
             settings != NULL && settings->type == LG_JSON_OBJ && k < settings->count;) {
            const char *key = settings->keys[k];
            const struct lg_json *v = settings->values[k];
            size_t n = ctl_secrets_present(o);

            if (key == NULL || !plugin_key_is_password(fields, key)) {
                k++;
                continue;
            }
            if (v->type != LG_JSON_STR || v->str == NULL) {
                snprintf(err, errsz, "uplink: the password for \"%s\" must be a string", key);
                goto out;
            }
            if (strlen(v->str) > CTL_SECRET_VALUE_MAX) {
                snprintf(err, errsz, "uplink: the password for \"%s\" is over %d bytes", key,
                         CTL_SECRET_VALUE_MAX);
                goto out;
            }
            if (n >= CTL_FILE_SECRETS_MAX) {
                snprintf(err, errsz, "uplink: at most %d passwords in one document",
                         CTL_FILE_SECRETS_MAX);
                goto out;
            }
            snprintf(o->secrets[n].rel, sizeof(o->secrets[n].rel), "%s/%s/%s", UPLINK_SECRET_DIR,
                     plugin, key);
            snprintf(o->secrets[n].value, sizeof(o->secrets[n].value), "%s", v->str);
            o->secrets[n].present = 1;
            /* Out of the document for good: the owner judges it on the
             * checker's stdin, and a run reads it from its file. */
            lg_json_obj_del(settings, key);
        }
    }
    lg_buf_free(&text);
    lg_buf_init(&text);
    lg_buf_puts(&text, "{\"schema\":\"v5.uplink.doc.v1\",\"links\":");
    if (lg_json_serialize(links, &text) != 0) {
        lg_buf_puts(&text, "null");
    }
    lg_buf_puts(&text, "}");
    if (text.failed || text.len + 1 > sizeof(o->doc)) {
        snprintf(err, errsz, "uplink: the document did not fit");
        goto out;
    }
    memcpy(o->doc, text.data, text.len);
    o->doc[text.len] = '\0';
    o->doclen = text.len;
    rc = 0;
out:
    lg_buf_free(&text);
    lg_json_free(links);
    lg_json_free(listing);
    return rc;
}

/* The owner's checker on the staged document: its rules, and the settings
 * against the plugin's manifest. The passwords the page sent are on its
 * stdin, where a run would read them from their files - never a word of the
 * document, never a name on a command line. */
static int uplink_check(struct v5webd *d, const char *path, char *err, size_t errsz)
{
    static char out[2048];
    char *argv[10];
    struct lg_buf in;
    int rc;

    if (d->uplink_tool[0] == '\0') {
        return 0;
    }
    argv[0] = d->uplink_tool;
    argv[1] = (char *)"check";
    argv[2] = (char *)"--doc";
    argv[3] = (char *)path;
    argv[4] = (char *)"--plugins-dir";
    argv[5] = (char *)d->up.uplink_dir;
    argv[6] = (char *)"--secrets-dir";
    argv[7] = (char *)d->up.uplink_secrets;
    argv[8] = (char *)"--secrets-stdin";
    argv[9] = NULL;
    lg_buf_init(&in);
    ctl_secrets_json(&g_ctl, &in);
    rc = run_tool_feed(d->uplink_tool, argv, lg_buf_cstr(&in), in.len, out, sizeof(out),
                       UPLINK_TIMEOUT_MS);
    lg_buf_free(&in);
    if (rc != 0) {
        snprintf(err, errsz, "%s", out[0] != '\0' ? out : "the link document was refused");
        return -1;
    }
    return 0;
}

/* The staged document as its owner writes it - every default said, one order -
 * or the rule it breaks. What is installed is this form, so two documents that
 * say the same network are the same bytes, and "unchanged" is a comparison. */
static int uplink_canonical(struct v5webd *d, const char *stage, struct lg_buf *out, char *err,
                            size_t errsz)
{
    static char text[UPLINK_DOC_MAX];
    char jerr[96];
    char *argv[5];
    struct lg_json *doc;
    int ok, rc;

    argv[0] = d->uplink_tool;
    argv[1] = (char *)"canon";
    argv[2] = (char *)"--doc";
    argv[3] = (char *)stage;
    argv[4] = NULL;
    rc = run_tool(d->uplink_tool, argv, text, sizeof(text), UPLINK_TIMEOUT_MS);
    doc = rc == 0 && text[0] == '{' ? lg_json_parse(text, jerr, sizeof(jerr)) : NULL;
    ok = doc != NULL && uplink_link_of(doc) != NULL;
    lg_json_free(doc);
    if (!ok) {
        snprintf(err, errsz, "%s",
                 rc != 0 ? (text[0] != '\0' ? text : "the owner refused the document")
                         : "the owner did not write the document");
        return -1;
    }
    lg_buf_puts(out, text);
    return 0;
}

/* The owner's audit log, beside the control plane's own. */
static const char *uplink_log(struct v5webd *d)
{
    static char path[300];

    snprintf(path, sizeof(path), "%s/uplink.log", d->up.log_dir != NULL ? d->up.log_dir : ".");
    return path;
}

/* The image default as the owner writes it: enabled, unaddressed, no login. It
 * is read once - an image does not change its mind while it runs. */
static int uplink_default_doc(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[1024];
    static int have, asked;
    char jerr[96];
    char *argv[3];
    struct lg_json *doc;
    int ok = 0;

    if (!asked) {
        asked = 1;
        argv[0] = d->uplink_tool;
        argv[1] = (char *)"default";
        argv[2] = NULL;
        if (run_tool(d->uplink_tool, argv, text, sizeof(text), 5000) == 0 && text[0] == '{') {
            doc = lg_json_parse(text, jerr, sizeof(jerr));
            ok = doc != NULL && uplink_link_of(doc) != NULL;
            lg_json_free(doc);
            have = ok;
        }
    }
    if (!have) {
        snprintf(err, errsz, "uplink: the owner did not name the image default");
        return -1;
    }
    lg_buf_puts(out, text);
    return 0;
}

/* With no document yet, the baseline comes first: the owner adopts the older
 * files - the address from wan.env, and no login from uplink.conf - and
 * renders, with one row of its own. Nothing to adopt from: the baseline is the
 * image default. Either way nothing in force changes, and it is what an undo
 * returns to. */
static int uplink_baseline(struct v5webd *d, char *err, size_t errsz)
{
    static char out[1024];
    char *argv[9];
    struct lg_buf dflt;
    const char *doc = ctl_path(d, "uplink");
    int rc;

    argv[0] = d->uplink_tool;
    argv[1] = (char *)"render";
    argv[2] = (char *)"--doc";
    argv[3] = (char *)doc;
    argv[4] = (char *)"--plugins-dir";
    argv[5] = (char *)d->up.uplink_dir;
    argv[6] = (char *)"--log";
    argv[7] = (char *)uplink_log(d);
    argv[8] = NULL;
    rc = run_tool(d->uplink_tool, argv, out, sizeof(out), UPLINK_TIMEOUT_MS);
    if (rc != 0) {
        snprintf(err, errsz, "uplink: the baseline could not be rendered: %.160s",
                 out[0] != '\0' ? out : "the owner did not answer");
        return -1;
    }
    if (access(doc, R_OK) == 0) {
        return 0;
    }
    lg_buf_init(&dflt);
    if (uplink_default_doc(d, &dflt, err, errsz) != 0 ||
        ctl_put(doc, lg_buf_cstr(&dflt), dflt.len, 0600) != 0) {
        snprintf(err, errsz, "uplink: the image default could not be written as the baseline: %s",
                 strerror(errno));
        lg_buf_free(&dflt);
        return -1;
    }
    lg_buf_free(&dflt);
    return 0;
}

/* The link's device as its owner names it: the runner's own fact, asked once -
 * an image does not move a link to another device while it runs. */
static const char *uplink_device(struct v5webd *d, char *err, size_t errsz)
{
    static char out[4096], device[32];
    static int have, asked;
    char *argv[7];
    char jerr[96];
    struct lg_json *st;

    if (!asked) {
        asked = 1;
        argv[0] = d->uplink_tool;
        argv[1] = (char *)"status";
        argv[2] = (char *)"--doc";
        argv[3] = (char *)ctl_path(d, "uplink");
        argv[4] = (char *)"--plugins-dir";
        argv[5] = (char *)d->up.uplink_dir;
        argv[6] = NULL;
        if (run_tool(d->uplink_tool, argv, out, sizeof(out), 5000) == 0 && out[0] == '{') {
            st = lg_json_parse(out, jerr, sizeof(jerr));
            if (st != NULL) {
                const char *s = lg_json_get_str(st, "device", "");

                if (s[0] != '\0') {
                    snprintf(device, sizeof(device), "%s", s);
                    have = 1;
                }
                lg_json_free(st);
            }
        }
    }
    if (!have) {
        snprintf(err, errsz, "the owner did not name the link's device");
    }
    return have ? device : NULL;
}

/* v5netd's own state, read once per verify; NULL and the reason. */
static struct lg_json *netd_state(struct v5webd *d, char *err, size_t errsz)
{
    struct lg_buf body;
    struct lg_json *doc = NULL;
    char jerr[96];

    err[0] = '\0';
    lg_buf_init(&body);
    if (d->up.netd_socket == NULL || d->up.netd_socket[0] == '\0' ||
        up_unix_json(d->up.netd_socket, "DUMP", &body, jerr, sizeof(jerr)) != 0) {
        snprintf(err, errsz, "v5netd did not answer: %.100s", jerr);
    } else if ((doc = lg_json_parse(lg_buf_cstr(&body), jerr, sizeof(jerr))) == NULL) {
        snprintf(err, errsz, "v5netd's answer is not JSON");
    }
    lg_buf_free(&body);
    return doc;
}

/* The IPv4 addresses v5netd reports on one device: written to `out` as a JSON
 * array of "address/prefix", counted, and `found` says whether `find` (a
 * "address/prefix") is among them. */
static int netd_addresses(struct lg_json *st, const char *device, const char *find, int *found,
                          struct lg_buf *out)
{
    const struct lg_json *list = lg_json_obj_get(st, "addresses");
    char have[80];
    int n = 0;

    if (found != NULL) {
        *found = 0;
    }
    if (out != NULL) {
        lg_buf_putc(out, '[');
    }
    for (size_t i = 0; list != NULL && list->type == LG_JSON_ARR && i < list->count; i++) {
        const struct lg_json *a = lg_json_at(list, i);
        const char *addr;

        if (a->type != LG_JSON_OBJ || strcmp(lg_json_get_str(a, "interface", ""), device) != 0) {
            continue;
        }
        addr = lg_json_get_str(a, "address", "");
        if (addr[0] == '\0' || strchr(addr, ':') != NULL) {
            continue;                /* the document's addresses are IPv4 */
        }
        snprintf(have, sizeof(have), "%s/%lld", addr, lg_json_get_int(a, "prefix", 0));
        if (n++ > 0 && out != NULL) {
            lg_buf_putc(out, ',');
        }
        if (out != NULL) {
            lg_buf_put_json_string(out, have);
        }
        if (found != NULL && find != NULL && strcmp(have, find) == 0) {
            *found = 1;
        }
    }
    if (out != NULL) {
        lg_buf_putc(out, ']');
    }
    return n;
}

/* The runner's state file as an apply found it: the word that proves a restart
 * is a file that is not this one any more. The runner writes it by an atomic
 * rename, so a new write is a new file - another inode, or another moment -
 * and no clock of this plane's is compared with it. */
struct uplink_state_mark {
    int have;
    dev_t dev;
    ino_t ino;
    off_t size;
    long long mt_ns;
};

static long long uplink_mt_ns(const struct stat *st)
{
    return (long long)st->st_mtim.tv_sec * 1000000000LL + (long long)st->st_mtim.tv_nsec;
}

static void uplink_state_mark(const char *path, struct uplink_state_mark *m)
{
    struct stat st;

    memset(m, 0, sizeof(*m));
    if (path != NULL && lstat(path, &st) == 0) {
        m->have = 1;
        m->dev = st.st_dev;
        m->ino = st.st_ino;
        m->size = st.st_size;
        m->mt_ns = uplink_mt_ns(&st);
    }
}

static int uplink_state_moved(const char *path, const struct uplink_state_mark *m)
{
    struct stat st;

    if (path == NULL || lstat(path, &st) != 0) {
        return 0;
    }
    return !m->have || st.st_dev != m->dev || st.st_ino != m->ino || st.st_size != m->size ||
           uplink_mt_ns(&st) != m->mt_ns;
}

/* Wait for the runner's word after a restart: a state file the runner wrote
 * since the apply began, saying `absent` when the link has no login - with its
 * plan gone - and any word when it has one, because a failed login is not a
 * failed control. 0, or -1 and the reason. */
static int uplink_wait_state(struct v5webd *d, const struct uplink_state_mark *mark, int want_login,
                             char *word, size_t wordsz, char *err, size_t errsz)
{
    static char text[8192];
    unsigned long long deadline;
    struct lg_json *sj;
    size_t len;
    long long wait_ms = d->uplink_wait_ms;

    if (wait_ms < 100 || wait_ms > UPLINK_WAIT_MAX_MS) {
        wait_ms = UPLINK_WAIT_MAX_MS;
    }
    deadline = mono_ms() + (unsigned long long)wait_ms;
    for (;;) {
        word[0] = '\0';
        if (uplink_state_moved(d->up.uplink_state, mark) &&
            ctl_slurp(d->up.uplink_state, text, sizeof(text), &len) == 0) {
            sj = lg_json_parse(text, err, (int)errsz);
            if (sj != NULL) {
                snprintf(word, wordsz, "%s", lg_json_get_str(sj, "state", ""));
                lg_json_free(sj);
            }
            err[0] = '\0';
            if (word[0] != '\0' && (want_login || strcmp(word, "absent") == 0)) {
                if (want_login || d->up.uplink_plan == NULL || access(d->up.uplink_plan, F_OK) != 0) {
                    return 0;
                }
            }
        }
        if (mono_ms() >= deadline) {
            break;
        }
        usleep(100 * 1000);
    }
    if (!want_login && word[0] != '\0' && strcmp(word, "absent") != 0) {
        snprintf(err, errsz, "uplink: the link has no login, but the runner reports \"%s\"", word);
    } else if (!want_login && word[0] != '\0') {
        snprintf(err, errsz, "uplink: the link has no login and its runner withdrew, but the link's "
                             "plan is still in place");
    } else {
        int exists = d->up.uplink_state != NULL && access(d->up.uplink_state, F_OK) == 0;

        snprintf(err, errsz, "uplink: the runner wrote no state within %lld s (%s)", (wait_ms + 999) / 1000,
                 exists ? "its last word is the one it wrote before this apply" : "no state file");
    }
    return -1;
}

/* Apply, and prove it (the link design, section 7):
 *  1. the two files the boot chain reads, rendered from the document;
 *  2. when the address half moved, the boot script's own address path - called
 *     as v5wan-apply.sh calls it, and told not to undo a trial, which is the
 *     boot's step and never a live apply's (ADR-0055);
 *  3. when the login half moved, the runner restarted: it reads the document
 *     again, and runs at once when it changed since the last run;
 *  4. what the box says: v5netd's addresses on the link's device, and a
 *     state file the runner wrote since this apply began.
 * What the box reports is the proof; what this plane thinks is not. */
static int uplink_apply(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                        size_t errsz)
{
    static char text[CTL_DOC_MAX], out[2048];
    struct lg_json *doc = NULL, *before = NULL, *nst = NULL;
    const struct lg_json *link, *address, *login, *blink, *baddress;
    struct lg_buf addrs;
    char jerr[96], why[256], word[32] = "", want[80], bwant[80], prevpath[300];
    char *argv[11], *sargv[3];
    const char *mode, *device;
    size_t len = 0;
    struct uplink_state_mark mark;
    int moved_address, moved_login, want_login, n, found = 0, had_static = 0;
    int rc = -1;

    if (path == NULL) {
        snprintf(err, errsz, "uplink: the applier needs the document");
        return -1;
    }
    uplink_state_mark(d->up.uplink_state, &mark);
    if (d->uplink_tool[0] == '\0') {
        snprintf(err, errsz, "uplink: no owner configured");
        return -1;
    }
    moved_address = ctl_changed_has("address");
    moved_login = ctl_changed_has("login");

    /* 1. the two files the boot chain reads. */
    argv[0] = d->uplink_tool;
    argv[1] = (char *)"render";
    argv[2] = (char *)"--doc";
    argv[3] = (char *)path;
    argv[4] = (char *)"--plugins-dir";
    argv[5] = (char *)d->up.uplink_dir;
    argv[6] = (char *)"--log";
    argv[7] = (char *)uplink_log(d);
    argv[8] = NULL;
    if (run_tool(d->uplink_tool, argv, out, sizeof(out), UPLINK_TIMEOUT_MS) != 0) {
        snprintf(err, errsz, "uplink: the two files were not rendered: %.160s",
                 out[0] != '\0' ? out : "the owner did not answer");
        return -1;
    }
    /* 2. the address half: the boot script's own path. */
    if (moved_address) {
        if (d->s36wan[0] == '\0') {
            snprintf(err, errsz, "uplink: no address path configured");
            return -1;
        }
        sargv[0] = d->s36wan;
        sargv[1] = (char *)"--no-boot-undo";
        sargv[2] = NULL;
        if (run_tool(d->s36wan, sargv, out, sizeof(out), 40000) != 0) {
            snprintf(err, errsz, "uplink: the address path did not finish: %.160s",
                     out[0] != '\0' ? out : "it failed");
            return -1;
        }
    }
    /* 3. the login half: the runner, restarted. */
    if (moved_login) {
        char reply[64] = "";

        if (up_unix_line(d->up.super_socket, "RESTART v5uplink", reply, sizeof(reply), 2000) != 0 ||
            strncmp(reply, "OK", 2) != 0) {
            snprintf(err, errsz, "uplink: the supervisor did not accept the restart (%s)",
                     reply[0] != '\0' ? reply : "no answer");
            return -1;
        }
    }
    /* 4. the proof. */
    lg_buf_init(&addrs);
    if (ctl_slurp(path, text, sizeof(text), &len) != 0 ||
        (doc = lg_json_parse(text, jerr, sizeof(jerr))) == NULL ||
        (link = uplink_link_of(doc)) == NULL) {
        snprintf(err, errsz, "uplink: the document in force is not one to read");
        goto out;
    }
    int enabled = lg_json_get_bool(link, "enable", 1);
    const char *eff_mode;

    address = lg_json_obj_get(link, "address");
    login = lg_json_obj_get(link, "login");
    mode = lg_json_get_str(address, "mode", "none");
    eff_mode = enabled ? mode : "none";
    want_login = enabled && strcmp(lg_json_get_str(login, "mode", "none"), "none") != 0;
    lg_buf_puts(verify, "{\"mode\":");
    lg_buf_put_json_string(verify, eff_mode);
    if (moved_address) {
        /* What the previous document addressed, when it was a static one: it
         * must be gone when the document no longer says it. */
        snprintf(prevpath, sizeof(prevpath), "%s.prev", path);
        if (ctl_slurp(prevpath, text, sizeof(text), &len) == 0) {
            before = lg_json_parse(text, jerr, sizeof(jerr));
        }
        blink = uplink_link_of(before);
        baddress = blink != NULL ? lg_json_obj_get(blink, "address") : NULL;
        had_static = baddress != NULL && strcmp(lg_json_get_str(baddress, "mode", ""), "static") == 0;
        snprintf(bwant, sizeof(bwant), "%s/%lld", lg_json_get_str(baddress, "address", ""),
                 lg_json_get_int(baddress, "prefix", 0));
        device = uplink_device(d, why, sizeof(why));
        nst = device != NULL ? netd_state(d, why, sizeof(why)) : NULL;
        if (nst == NULL) {
            snprintf(err, errsz, "uplink: the address could not be read back: %s", why);
            goto out;
        }
        if (strcmp(eff_mode, "static") == 0) {
            snprintf(want, sizeof(want), "%s/%lld", lg_json_get_str(address, "address", ""),
                     lg_json_get_int(address, "prefix", 0));
            n = netd_addresses(nst, device, want, &found, &addrs);
            if (!found) {
                snprintf(err, errsz, "uplink: %s is not on %s (v5netd reports %s)", want, device,
                         n > 0 ? lg_buf_cstr(&addrs) : "nothing");
                goto out;
            }
        } else {
            n = netd_addresses(nst, device, had_static ? bwant : NULL, &found, &addrs);
            if (found) {
                snprintf(err, errsz, "uplink: the previous address %s is still on %s", bwant, device);
                goto out;
            }
            if (strcmp(eff_mode, "none") == 0 && n > 0) {
                snprintf(err, errsz, "uplink: %s should be unaddressed, but v5netd reports %s",
                         device, lg_buf_cstr(&addrs));
                goto out;
            }
        }
        lg_buf_puts(verify, ",\"addresses\":");
        lg_buf_puts(verify, lg_buf_cstr(&addrs));
        if (strcmp(eff_mode, "dhcp") == 0) {
            /* The lease is not judged: with no cable or no server the change
             * is applied, and the answer says there is none. */
            lg_buf_puts(verify, ",\"lease\":");
            lg_buf_puts(verify, n > 0 ? "true" : "false");
        }
    }
    if (moved_login) {
        if (uplink_wait_state(d, &mark, want_login, word, sizeof(word), err, errsz) != 0) {
            goto out;
        }
        lg_buf_puts(verify, ",\"state\":");
        lg_buf_put_json_string(verify, word);
    }
    lg_buf_puts(verify, "}");
    rc = 0;
out:
    lg_buf_free(&addrs);
    lg_json_free(doc);
    lg_json_free(before);
    lg_json_free(nst);
    return rc;
}

/* The runner's last word, and its age - the page's live member: the state and
 * the reason the state file names, whether a plan is in place (the login
 * owns the uplink while its plan stands), and the certificate's word - a run
 * that took one unverified says so here. */
static void uplink_live(struct v5webd *d, struct lg_buf *out)
{
    static char text[8192];
    struct lg_json *st = NULL;
    char jerr[96];
    struct stat stt;
    size_t len = 0;
    int have = 0;

    if (d->up.uplink_state != NULL && ctl_slurp(d->up.uplink_state, text, sizeof(text), &len) == 0) {
        st = lg_json_parse(text, jerr, sizeof(jerr));
        have = st != NULL;
    }
    lg_buf_puts(out, "{\"state\":");
    if (have) {
        lg_buf_put_json_string(out, lg_json_get_str(st, "state", ""));
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, ",\"state_age_ms\":");
    lg_buf_put_json_int(out, d->up.uplink_state != NULL && stat(d->up.uplink_state, &stt) == 0
                                 ? (long long)(lg_now_ms() - (long long)stt.st_mtime * 1000LL)
                                 : -1);
    lg_buf_puts(out, ",\"reason\":");
    if (have && lg_json_get_str(st, "reason", "")[0] != '\0') {
        lg_buf_put_json_string(out, lg_json_get_str(st, "reason", ""));
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, ",\"plan\":");
    if (d->up.uplink_plan == NULL) {
        lg_buf_puts(out, "null");
    } else {
        lg_buf_puts(out, access(d->up.uplink_plan, F_OK) == 0 ? "true" : "false");
    }
    lg_buf_puts(out, ",\"tls\":");
    if (have && lg_json_get_str(st, "tls", "")[0] != '\0') {
        lg_buf_put_json_string(out, lg_json_get_str(st, "tls", ""));
    } else {
        lg_buf_puts(out, "null");
    }
    lg_json_free(st);
    lg_buf_puts(out, "}");
}

/* The view: the document's links (the image default's while there is no
 * document), the defaults as the owner writes them, the runner's last word,
 * the owner's listing of its packages, which passwords are set - a file is
 * there or it is not, never a value - and, while the engine counts a window,
 * the trial. There is no trial member when none is open. */
static int uplink_view(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX], rec[CTL_TRIAL_RECORD_MAX];
    struct lg_buf dflt;
    struct lg_json *doc = NULL, *dfltdoc = NULL, *listing = NULL, *record = NULL, *prevdoc = NULL;
    const struct lg_json *links, *flist, *fields, *address, *paddress, *changed;
    struct ctl_trial *t;
    char jerr[96], lerr[160], path[512];
    const char *docpath = ctl_path(d, "uplink"), *ptext, *plugin;
    size_t len = 0;
    unsigned long long left;
    int rc = -1, n, m;

    (void)err;
    (void)errsz;
    lg_buf_init(&dflt);
    if (docpath != NULL && ctl_slurp(docpath, text, sizeof(text), &len) == 0) {
        doc = lg_json_parse(text, jerr, sizeof(jerr));
    }
    if (uplink_default_doc(d, &dflt, lerr, sizeof(lerr)) == 0) {
        dfltdoc = lg_json_parse(lg_buf_cstr(&dflt), jerr, sizeof(jerr));
    }
    links = doc != NULL ? lg_json_obj_get(doc, "links") : NULL;
    if (links == NULL && dfltdoc != NULL) {
        links = lg_json_obj_get(dfltdoc, "links");
    }
    lg_buf_puts(out, "{\"data\":{\"links\":");
    if (links != NULL) {
        lg_json_serialize(links, out);
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "},\"defaults\":{\"links\":");
    if (dfltdoc != NULL && lg_json_obj_get(dfltdoc, "links") != NULL) {
        lg_json_serialize(lg_json_obj_get(dfltdoc, "links"), out);
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "},\"live\":");
    uplink_live(d, out);
    /* The packages as the owner lists them: ids, names, versions, verdicts
     * and the fields a valid one declares - and nothing else. */
    ptext = uplink_plugins_text(d, lerr, sizeof(lerr));
    lg_buf_puts(out, ",\"plugins\":");
    lg_buf_puts(out, ptext != NULL ? ptext : "null");
    lg_buf_puts(out, ",\"secrets\":{");
    if (ptext != NULL && d->up.uplink_secrets != NULL &&
        (listing = lg_json_parse(ptext, jerr, sizeof(jerr))) != NULL &&
        (flist = lg_json_obj_get(listing, "plugins")) != NULL && flist->type == LG_JSON_ARR) {
        n = 0;
        for (size_t i = 0; i < flist->count; i++) {
            const struct lg_json *p = lg_json_at(flist, i);

            if (p->type != LG_JSON_OBJ || !lg_json_get_bool(p, "ok", 0)) {
                continue;
            }
            fields = lg_json_obj_get(p, "fields");
            if (fields == NULL || fields->type != LG_JSON_ARR) {
                continue;
            }
            plugin = lg_json_get_str(p, "id", "");
            m = 0;
            for (size_t k = 0; k < fields->count; k++) {
                const struct lg_json *f = lg_json_at(fields, k);
                const char *key = lg_json_get_str(f, "key", "");

                if (f->type != LG_JSON_OBJ || key[0] == '\0' ||
                    strcmp(lg_json_get_str(f, "type", ""), "password") != 0) {
                    continue;
                }
                if (m == 0) {
                    if (n > 0) {
                        lg_buf_putc(out, ',');
                    }
                    lg_buf_put_json_string(out, plugin);
                    lg_buf_puts(out, ":{");
                } else {
                    lg_buf_putc(out, ',');
                }
                lg_buf_put_json_string(out, key);
                lg_buf_puts(out, ":");
                snprintf(path, sizeof(path), "%s/%s/%s/%s", d->up.uplink_secrets, UPLINK_SECRET_DIR,
                         plugin, key);
                lg_buf_puts(out, access(path, R_OK) == 0 ? "true" : "false");
                m++;
            }
            if (m > 0) {
                lg_buf_puts(out, "}");
                n++;
            }
        }
    }
    lg_buf_puts(out, "}");
    /* A trial, while its record is on the disk: the record's own words - so
     * every browser shows the same trial - and what is left of the window
     * from memory. A record with no window is an undo on its way (the engine
     * restarted, or it forked the job already): nothing is left to confirm,
     * and the page reads that as 0. */
    t = trial_find("uplink");
    if (docpath != NULL) {
        snprintf(path, sizeof(path), "%s.pending", docpath);
        if (ctl_slurp(path, rec, sizeof(rec), &len) == 0) {
            record = lg_json_parse(rec, jerr, sizeof(jerr));
        }
    }
    if (record != NULL) {
        left = t != NULL && t->ends_ms > mono_ms() ? (t->ends_ms - mono_ms() + 999) / 1000 : 0;
        changed = lg_json_obj_get(record, "changed");
        lg_buf_puts(out, ",\"trial\":{\"changed\":");
        if (changed != NULL && changed->type == LG_JSON_ARR) {
            lg_json_serialize(changed, out);
        } else {
            lg_buf_puts(out, "[]");
        }
        lg_buf_putf(out, ",\"confirm_by_s\":%llu,\"on_trial\":", left);
        address = uplink_link_of(doc) != NULL ? lg_json_obj_get(uplink_link_of(doc), "address") : NULL;
        if (address != NULL) {
            lg_json_serialize(address, out);
        } else {
            lg_buf_puts(out, "null");
        }
        lg_buf_puts(out, ",\"previous\":");
        snprintf(path, sizeof(path), "%s.prev", docpath);
        if (ctl_slurp(path, text, sizeof(text), &len) == 0) {
            prevdoc = lg_json_parse(text, jerr, sizeof(jerr));
        }
        paddress = uplink_link_of(prevdoc) != NULL
                       ? lg_json_obj_get(uplink_link_of(prevdoc), "address")
                       : NULL;
        if (paddress != NULL) {
            lg_json_serialize(paddress, out);
        } else {
            lg_buf_puts(out, "null");
        }
        lg_buf_puts(out, "}");
    }
    lg_buf_puts(out, "}");
    rc = 0;
    lg_buf_free(&dflt);
    lg_json_free(doc);
    lg_json_free(dfltdoc);
    lg_json_free(listing);
    lg_json_free(record);
    lg_json_free(prevdoc);
    return rc;
}

/* ---- qos (the shaping document) ---------------------------------------- *
 * v5.qos.v1 is the image's document under /etc/v5/net/qos.json, overlaid by the
 * operator's copy under /data/v5/etc/qos.json - exactly the pair v5qos reads.
 * The owner is v5qos: it validates the staged document with its own parser
 * (`check`), applies one pass with tc (`apply`) and prints the kernel's own
 * verdict. This plane installs the file and reads that verdict back, so "saved"
 * and "in force" stay one answer.
 *
 * The whole verdict is also /run/v5/qos.json, which v5qos writes on every pass:
 * a fact value is bounded to 192 bytes (v5state.h), so the per-device answer
 * cannot ride the state plane (`net.qos` was rejected on every tick before
 * this round). The page reads that file as the owner's document, and net.qos_ok
 * stays the one-byte fact the health row judges.
 */

/* Parse the JSON object in a tool's merged output: v5qos prints its answer on
 * stdout and run_tool folds stderr in, so the object is taken by brace and
 * string-aware scan rather than assumed to be the whole buffer. */
static struct lg_json *qos_json_of(const char *text)
{
    static char doc[CTL_DOC_MAX];
    char jerr[64];
    const char *start;
    size_t i, n = 0;
    int depth = 0, in_str = 0, esc = 0;

    if (text == NULL || (start = strchr(text, '{')) == NULL) {
        return NULL;
    }
    for (i = 0; start[i] != '\0' && n + 1 < sizeof(doc); i++) {
        char c = start[i];

        doc[n++] = c;
        if (in_str) {
            if (esc) {
                esc = 0;
            } else if (c == '\\') {
                esc = 1;
            } else if (c == '"') {
                in_str = 0;
            }
        } else if (c == '"') {
            in_str = 1;
        } else if (c == '{') {
            depth++;
        } else if (c == '}' && --depth == 0) {
            break;
        }
    }
    doc[n] = '\0';
    return lg_json_parse(doc, jerr, sizeof(jerr));
}

static int qos_build(struct v5webd *d, const struct lg_json *data, struct ctl_out *o, char *err,
                     size_t errsz)
{
    struct lg_buf b;

    (void)d;
    if (data == NULL || data->type != LG_JSON_OBJ) {
        snprintf(err, errsz, "qos: data must be the v5.qos.v1 document");
        return -1;
    }
    /* The shape is checked here because the envelope needs a document; every
     * field is v5qos's to judge, and this plane does not grow a second opinion
     * about a rate or a mode. */
    if (strcmp(lg_json_get_str(data, "schema", ""), "v5.qos.v1") != 0) {
        snprintf(err, errsz, "qos: schema must be v5.qos.v1");
        return -1;
    }
    lg_buf_init(&b);
    if (lg_json_serialize(data, &b) != 0 || b.len + 1 > sizeof(o->doc)) {
        lg_buf_free(&b);
        snprintf(err, errsz, "qos: the document did not fit");
        return -1;
    }
    memcpy(o->doc, b.data, b.len);
    o->doc[b.len] = '\0';
    o->doclen = b.len;
    lg_buf_free(&b);
    return 0;
}

/* The checker is v5qos's own parser. --user-config "" pins it to the staged
 * file: without that, the installed operator document would win and the answer
 * would be about the wrong document. */
static int qos_check(struct v5webd *d, const char *path, char *err, size_t errsz)
{
    char out[4096];
    char *argv[7];
    struct lg_json *doc;
    const char *why;
    int rc;

    argv[0] = d->v5qos;
    argv[1] = (char *)"check";
    argv[2] = (char *)"--config";
    argv[3] = (char *)path;
    argv[4] = (char *)"--user-config";
    argv[5] = (char *)"";
    argv[6] = NULL;
    rc = run_tool(d->v5qos, argv, out, sizeof(out), 5000);
    if (rc == 0) {
        return 0;
    }
    doc = qos_json_of(out);
    why = doc != NULL ? lg_json_get_str(doc, "error", NULL) : NULL;
    snprintf(err, errsz, "qos: %s",
             why != NULL && why[0] != '\0' ? why
                                           : (out[0] != '\0' ? out : "the checker refused the document"));
    lg_json_free(doc);
    return -1;
}

/* The daemon's own per-device answer, as {"state":…,"state_age_ms":…}. A missing
 * or unparsable file is not an error: a box that has not finished its first pass
 * has no verdict yet, and the page says so. */
static int qos_state_json(struct v5webd *d, struct lg_buf *out, long long *age_ms)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;
    struct lg_json *doc;
    struct stat st;
    char jerr[96];

    *age_ms = -1;
    if (d->up.qos_state == NULL || ctl_slurp(d->up.qos_state, text, sizeof(text), &len) != 0) {
        return -1;
    }
    doc = lg_json_parse(text, jerr, sizeof(jerr));
    if (doc == NULL) {
        return -1;
    }
    if (stat(d->up.qos_state, &st) == 0) {
        *age_ms = (long long)(lg_now_ms() - (long long)st.st_mtime * 1000LL);
    }
    (void)lg_json_serialize(doc, out);
    lg_json_free(doc);
    return 0;
}

static int qos_view(struct v5webd *d, struct lg_buf *out, char *err, size_t errsz)
{
    static char text[CTL_DOC_MAX];
    size_t len = 0;
    struct lg_json *doc = NULL;
    const struct lg_json *data = NULL;
    struct lg_json *def = NULL;
    const struct lg_json *dd = NULL;
    struct lg_buf state;
    long long state_age = -1;
    char jerr[96] = "";
    char merr[96] = "";
    int have_state;
    int broken = 0;

    if (d->up.qos_user != NULL && ctl_slurp(d->up.qos_user, text, sizeof(text), &len) == 0) {
        doc = lg_json_parse(text, jerr, sizeof(jerr));
        if (doc == NULL) {
            /* A broken operator document is an error the daemon also refuses;
             * the page must not be handed the image's default as if it were
             * what is installed. */
            broken = 1;
        } else {
            data = ctl_data_of(doc);
        }
    }
    if (ctl_open_doc(d->up.qos_model, &def, &dd, merr, sizeof(merr)) != 0) {
        dd = NULL;
    }
    lg_buf_init(&state);
    have_state = qos_state_json(d, &state, &state_age) == 0;

    lg_buf_puts(out, "{\"data\":");
    if (data != NULL && data->type == LG_JSON_OBJ) {
        (void)lg_json_serialize(data, out);
    } else if (!broken && dd != NULL && dd->type == LG_JSON_OBJ) {
        (void)lg_json_serialize(dd, out);
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, ",\"defaults\":");
    if (dd != NULL && dd->type == LG_JSON_OBJ) {
        (void)lg_json_serialize(dd, out);
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, ",\"live\":{\"state_file\":");
    lg_buf_put_json_string(out, d->up.qos_state != NULL ? d->up.qos_state : "");
    lg_buf_puts(out, ",\"state\":");
    if (have_state) {
        lg_buf_puts(out, lg_buf_cstr(&state));
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, ",\"state_age_ms\":");
    lg_buf_put_json_int(out, state_age);
    lg_buf_puts(out, ",\"document_error\":");
    if (broken) {
        lg_buf_put_json_string(out, jerr);
    } else {
        lg_buf_puts(out, "null");
    }
    lg_buf_puts(out, "}}");
    lg_buf_free(&state);
    lg_json_free(doc);
    lg_json_free(def);
    (void)err;
    (void)errsz;
    return 0;
}

/* Apply: one pass of the owner's own applier. v5qos reads the operator's copy
 * (the engine has just installed it, or removed it on a reset), renders tc,
 * reads the kernel back and prints v5.qos.status.v1 - which is the read-back
 * this control answers with. */
static int qos_apply(struct v5webd *d, const char *path, struct lg_buf *verify, char *err,
                     size_t errsz)
{
    char out[16384];
    char *argv[12];
    struct lg_json *doc;
    const struct lg_json *devs;
    int n = 0;
    int rc, ok = 0;

    (void)path;
    argv[n++] = d->v5qos;
    argv[n++] = (char *)"apply";
    argv[n++] = (char *)"--config";
    argv[n++] = (char *)d->up.qos_model;
    argv[n++] = (char *)"--user-config";
    argv[n++] = (char *)d->up.qos_user;
    if (d->up.qos_state != NULL && d->up.qos_state[0] != '\0') {
        argv[n++] = (char *)"--state-file";
        argv[n++] = (char *)d->up.qos_state;
    }
    if (d->up.state_socket != NULL && d->up.state_socket[0] != '\0') {
        argv[n++] = (char *)"--state-socket";
        argv[n++] = (char *)d->up.state_socket;
    }
    argv[n] = NULL;
    rc = run_tool(d->v5qos, argv, out, sizeof(out), 10000);
    doc = qos_json_of(out);
    if (doc == NULL) {
        snprintf(err, errsz, "qos: v5qos printed no verdict (%s)",
                 rc == 127 ? "it cannot be run" : "its answer did not parse");
        return -1;
    }
    ok = lg_json_get_bool(doc, "ok", 0);
    if (rc != 0 || !ok) {
        const char *perr = lg_json_get_str(doc, "error", NULL);
        char why[256];
        int named = 0;

        why[0] = '\0';
        devs = lg_json_obj_get(doc, "devices");
        for (size_t i = 0; devs != NULL && i < lg_json_len(devs) && !named; i++) {
            const struct lg_json *dev = lg_json_at(devs, i);

            if (dev == NULL || lg_json_get_bool(dev, "ok", 1)) {
                continue;
            }
            snprintf(why, sizeof(why), "%s is %s (%s), want %lld kbit, the kernel has %lld",
                     lg_json_get_str(dev, "dev", "?"), lg_json_get_str(dev, "state", "?"),
                     lg_json_get_str(dev, "code", "?"),
                     lg_json_get_int(dev, "want_kbit", 0),
                     lg_json_get_int(dev, "have_kbit", -1));
            named = 1;
        }
        snprintf(err, errsz, "qos: %s",
                 named ? why
                       : (perr != NULL && perr[0] != '\0'
                              ? perr
                              : (rc == 0 ? "the kernel does not match the document"
                                         : "the apply failed")));
        lg_json_free(doc);
        return -1;
    }
    (void)lg_json_serialize(doc, verify);
    lg_json_free(doc);
    return 0;
}

static const struct ctl_domain k_domains[] = {
    { .name = "ports",
      .why = "the operator's forwards overlay (v5.portmap.v1): v5nft judges it and "
             "applies it in the same call, and the DMZ is one field of it",
      .build = ports_build, .check = ports_check, .view = ports_view, .apply = ports_apply,
      .deadline_ms = 20000 },
    { .name = "dhcp",
      .why = "the LAN's DHCP/DNS model (v5.dhcp.v1): v5dhcp renders, tests and reloads "
             "dnsmasq, and the boot chain prefers the operator's copy",
      .build = dhcp_build, .check = dhcp_check, .view = dhcp_view, .apply = dhcp_apply,
      .deadline_ms = 15000 },
    { .name = "wifi",
      .why = "the AP's identity (v5.wifi.v1): the box renders hostapd's configs, restarts "
             "the AP, and proves it with the SSID the kernel reports",
      .build = wifi_build, .view = wifi_view, .apply = wifi_apply, .deadline_ms = 35000 },
    { .name = "uplink",
      .why = "the link - its address and its login (v5.uplink.doc.v1, ADR-0054): v5uplink judges "
             "the document and its settings, renders the two files the boot chain reads and lists "
             "its packages; the boot script's address path applies the address, and a change of "
             "it is a trial the operator confirms (ADR-0055)",
      .build = uplink_build, .check = uplink_check, .view = uplink_view, .apply = uplink_apply,
      .deadline_ms = 45000,
      .canonical = uplink_canonical, .changed = uplink_changed, .baseline = uplink_baseline,
      .default_doc = uplink_default_doc, .secrets_root = uplink_secrets_root,
      .secrets_half = "login", .trial_half = "address" },
    { .name = "qos",
      .why = "the traffic-shaping document (v5.qos.v1): v5qos judges it, applies one pass "
             "with tc and reads the kernel back, so the rate the page shows is the rate in force",
      .build = qos_build, .check = qos_check, .view = qos_view, .apply = qos_apply,
      .deadline_ms = 15000 },
    { .name = "wan",
      .why = "the egress plan (ADR-0032): five modes over the cellular bearer and the wired "
             "uplink, one key=value document v5netd reads. The daemon judges it, applies it, "
             "and the applier waits for the mode the daemon reports",
      .build = wan_build, .check = wan_check, .view = wan_view, .apply = wan_apply,
      .deadline_ms = 45000 },
    { .name = "modem",
      .why = "the cellular document (v5.modem.v1): v5modemd - the only process that speaks "
             "AT/MIPC - judges it, applies it, reads every value back, and reports what the "
             "modem camps on",
      .build = modem_build, .check = modem_check, .view = modem_view, .apply = modem_apply,
      .deadline_ms = 40000 },
    { .name = "usb",
      .why = "Type-C USB LAN switch (ADR-0016 2026-12-07 amendment): v5usb-apply.sh "
             "bridges usb0 onto br-lan when enabled or keeps 169.254.9.1/16 OOB",
      .build = usb_build, .view = usb_view, .apply = usb_apply, .deadline_ms = 10000 },
};

static const struct ctl_domain *ctl_find(const char *name)
{
    for (size_t i = 0; i < sizeof(k_domains) / sizeof(k_domains[0]); i++) {
        if (strcmp(k_domains[i].name, name) == 0) {
            return &k_domains[i];
        }
    }
    return NULL;
}

/* The secrets of one apply, beside the document: each file written with what
 * was there kept as <file>.prev, and a file the apply made new remembered in
 * g_ctl_added, because an undo removes it (ADR-0055). */
static int g_ctl_added[CTL_FILE_SECRETS_MAX];

/* A path under the secrets root that this plane may write: no way out of it.
 * The list comes from this plane's own build, or from a record this plane
 * wrote - which is read all the same, and never obeyed. */
static int ctl_secret_rel_ok(const char *rel)
{
    size_t n = strlen(rel), i;

    if (n == 0 || n > CTL_SECRET_REL_MAX - 1 || rel[0] == '/' || strstr(rel, "..") != NULL) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        char c = rel[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-' || c == '/')) {
            return 0;
        }
        if (c == '/' && (rel[i - 1] == '/' || i == n - 1)) {
            return 0;
        }
    }
    return 1;
}

static int ctl_secret_path(char *out, size_t outsz, struct v5webd *d, const struct ctl_domain *dom,
                           const char *rel)
{
    const char *root = dom->secrets_root != NULL ? dom->secrets_root(d) : NULL;

    if (root == NULL || !ctl_secret_rel_ok(rel) ||
        snprintf(out, outsz, "%s/%s", root, rel) >= (int)outsz) {
        return -1;
    }
    return 0;
}

/* The directories a secret's file needs under the root, each 0700: the owner
 * of the secret (a plugin's key, under uplink/<link>/<plugin>) makes none of
 * them itself, and the first one this plane writes may be the first there is. */
static int ctl_secret_mkdirs(char *path, char *err, size_t errsz)
{
    for (char *p = strchr(path + 1, '/'); p != NULL; p = strchr(p + 1, '/')) {
        *p = '\0';
        if (mkdir(path, 0700) != 0 && errno != EEXIST) {
            snprintf(err, errsz, "%s could not be made: %s", path, strerror(errno));
            *p = '/';
            return -1;
        }
        *p = '/';
    }
    return 0;
}

/* A secret that was made new is gone, and so is its directory when nothing
 * else is in it: rmdir, never more. */
static void ctl_secret_dir_remove(const char *path)
{
    char dir[512];

    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');

    if (slash != NULL && slash > dir) {
        *slash = '\0';
        (void)rmdir(dir);
    }
}

static int ctl_secrets_install(struct v5webd *d, const struct ctl_domain *dom,
                               const struct ctl_out *o, char *err, size_t errsz)
{
    memset(g_ctl_added, 0, sizeof(g_ctl_added));
    for (size_t i = 0; o != NULL && i < CTL_FILE_SECRETS_MAX; i++) {
        char path[512], prev[520];
        struct stat st;

        if (!o->secrets[i].present) {
            continue;
        }
        if (ctl_secret_path(path, sizeof(path), d, dom, o->secrets[i].rel) != 0) {
            snprintf(err, errsz, "a secret's path is not one this plane writes");
            return -1;
        }
        if (ctl_secret_mkdirs(path, err, errsz) != 0) {
            return -1;
        }
        snprintf(prev, sizeof(prev), "%s.prev", path);
        if (lstat(path, &st) == 0) {
            if (rename(path, prev) != 0) {
                snprintf(err, errsz, "%s could not be kept as it was: %s", path, strerror(errno));
                return -1;
            }
        } else {
            g_ctl_added[i] = 1;
        }
        if (ctl_put(path, o->secrets[i].value, strlen(o->secrets[i].value), 0600) != 0) {
            snprintf(err, errsz, "%s could not be written: %s", path, strerror(errno));
            return -1;
        }
    }
    return 0;
}

/* An apply that did not hold: the secrets back the way it found them. */
static void ctl_secrets_restore(struct v5webd *d, const struct ctl_domain *dom,
                                const struct ctl_out *o)
{
    for (size_t i = 0; o != NULL && i < CTL_FILE_SECRETS_MAX; i++) {
        char path[512], prev[520];
        struct stat st;

        if (!o->secrets[i].present || ctl_secret_path(path, sizeof(path), d, dom, o->secrets[i].rel) != 0) {
            continue;
        }
        snprintf(prev, sizeof(prev), "%s.prev", path);
        if (g_ctl_added[i]) {
            (void)unlink(path);
            ctl_secret_dir_remove(path);
        } else if (lstat(prev, &st) == 0) {
            (void)rename(prev, path);
        }
    }
}

/* An apply that is no trial: nothing is left to go back to. */
static void ctl_secrets_drop_prev(struct v5webd *d, const struct ctl_domain *dom,
                                  const struct ctl_out *o)
{
    for (size_t i = 0; o != NULL && i < CTL_FILE_SECRETS_MAX; i++) {
        char path[512], prev[520];

        if (!o->secrets[i].present || ctl_secret_path(path, sizeof(path), d, dom, o->secrets[i].rel) != 0) {
            continue;
        }
        snprintf(prev, sizeof(prev), "%s.prev", path);
        (void)unlink(prev);
    }
}

/* The record of an open trial, beside the document: what is on trial, every
 * secret the apply wrote, and those it made new. It holds no time - the
 * window is the engine's memory, so a clock that steps changes nothing. */
static int ctl_trial_record_write(struct v5webd *d, const struct ctl_domain *dom,
                                  const struct ctl_out *o, char *err, size_t errsz)
{
    struct lg_buf b;
    char path[300];
    const char *doc = ctl_path(d, dom->name);
    size_t n = 0;
    int rc = -1;

    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":\"v5.control.pending.v1\",\"domain\":");
    lg_buf_put_json_string(&b, dom->name);
    lg_buf_puts(&b, ",\"changed\":[");
    lg_buf_puts(&b, g_ctl_changed);
    lg_buf_puts(&b, "],\"secrets\":[");
    for (size_t i = 0; o != NULL && i < CTL_FILE_SECRETS_MAX; i++) {
        if (!o->secrets[i].present) {
            continue;
        }
        if (n++ > 0) {
            lg_buf_putc(&b, ',');
        }
        lg_buf_put_json_string(&b, o->secrets[i].rel);
    }
    lg_buf_puts(&b, "],\"secrets_added\":[");
    n = 0;
    for (size_t i = 0; o != NULL && i < CTL_FILE_SECRETS_MAX; i++) {
        if (!o->secrets[i].present || !g_ctl_added[i]) {
            continue;
        }
        if (n++ > 0) {
            lg_buf_putc(&b, ',');
        }
        lg_buf_put_json_string(&b, o->secrets[i].rel);
    }
    lg_buf_puts(&b, "]}");
    snprintf(path, sizeof(path), "%s.pending", doc);
    if (b.failed || ctl_put(path, lg_buf_cstr(&b), b.len, 0600) != 0) {
        snprintf(err, errsz, "the trial's record could not be written: %s", strerror(errno));
    } else {
        rc = 0;
    }
    lg_buf_free(&b);
    return rc;
}

/* The keys that differ between two documents: the domain's own halves when it
 * names them, else the top-level keys of the data. */
static void ctl_changed_of(const struct ctl_domain *dom, const char *before, const char *after,
                           struct lg_buf *out)
{
    struct lg_json *b = NULL, *a = NULL;
    char jerr[96];

    if (before != NULL) {
        b = lg_json_parse(before, jerr, sizeof(jerr));
    }
    a = lg_json_parse(after, jerr, sizeof(jerr));
    if (dom->changed != NULL) {
        dom->changed(b, a, out);
    } else {
        ctl_key_diff(ctl_data_of(b), ctl_data_of(a), out);
    }
    lg_json_free(b);
    lg_json_free(a);
}

/* The engine: stage, check, install, apply, verify - and on any failure put the
 * previous document back and re-apply it, so a control reverts within one
 * attempt rather than at the next boot. A domain that is a trial ends with the
 * record on the disk and `tentative` in the answer instead (ADR-0055). */
static int ctl_apply(struct v5webd *d, const struct ctl_domain *dom, const char *doc,
                     size_t len, const struct ctl_out *o, struct lg_buf *out, int *status)
{
    char path[256], stage[300], prev[300];
    static char old[CTL_DOC_MAX];
    size_t oldlen = 0;
    char err[1024];
    struct lg_buf verify, changed, canon;
    unsigned long long t0 = mono_ms();
    int have_old, secret_change = 0, ok = 0, reverted = 0, tentative = 0;

    *status = 200;
    err[0] = '\0';
    lg_buf_init(&verify);
    lg_buf_init(&canon);
    snprintf(path, sizeof(path), "%s", ctl_path(d, dom->name));
    if (path[0] == '\0') {
        *status = 500;
        error_body(out, "unconfigured", "this domain has no document path");
        goto out;
    }
    /* A domain with no document yet takes its baseline first (ADR-0055): what
     * the box is doing today, written down. It changes nothing in force, and
     * it is what an undo returns to. */
    if (dom->baseline != NULL && ctl_slurp(path, old, sizeof(old), &oldlen) != 0) {
        if (dom->baseline(d, err, sizeof(err)) != 0) {
            *status = 502;
            error_body(out, "baseline", err[0] != '\0' ? err : "the baseline could not be written");
            goto out;
        }
    }
    have_old = ctl_slurp(path, old, sizeof(old), &oldlen) == 0;
    if (o != NULL) {
        secret_change = o->psk.present || o->guest_psk.present || ctl_secrets_present(o) > 0;
    }
    if (len == 0) {
        *status = 400;
        error_body(out, "empty", "the document is empty");
        goto out;
    }
    if (len + 1 >= sizeof(old)) {
        *status = 413;
        error_body(out, "too_large", "the document is bounded to 32 KiB");
        goto out;
    }
    snprintf(stage, sizeof(stage), "%s.stage", path);
    snprintf(prev, sizeof(prev), "%s.prev", path);
    if (dom->canonical != NULL) {
        /* The page's document is staged only to be read back in its owner's
         * form: what follows compares, installs and keeps that form. */
        if (ctl_put(stage, doc, len, 0600) != 0) {
            *status = 500;
            error_body(out, "write", "cannot stage the document");
            goto out;
        }
        if (dom->canonical(d, stage, &canon, err, sizeof(err)) != 0) {
            (void)unlink(stage);
            *status = 400;
            error_body(out, "invalid", err[0] != '\0' ? err : "the owner refused the document");
            goto out;
        }
        doc = lg_buf_cstr(&canon);
        len = canon.len;
    }
    if (have_old && oldlen == len && memcmp(old, doc, len) == 0 && !secret_change) {
        (void)unlink(stage);
        lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":true,\"applied\":false,"
                         "\"unchanged\":true,\"audit_ms\":0}");
        goto out;
    }
    /* changed: the keys that differ - the domain's own halves when it names
     * them - for the ledger's row, the page, and a trial's record. The
     * applier reads the same list. */
    lg_buf_init(&changed);
    ctl_changed_of(dom, have_old ? old : NULL, doc, &changed);
    snprintf(g_ctl_changed, sizeof(g_ctl_changed), "%s", lg_buf_cstr(&changed));
    lg_buf_free(&changed);
    /* A request's secret moved its half, though the document's bytes say
     * nothing of it: so the applier restarts the runner, and the login runs at
     * once with what was sent. Without this the runner kept its cadence, and
     * a password saved in the page was first read at the next run, up to a
     * cadence later (alpha.43.dev.9, 2026-12-05). */
    if (o != NULL && dom->secrets_half != NULL && ctl_secrets_present(o) > 0 &&
        !ctl_changed_has(dom->secrets_half)) {
        size_t used = strlen(g_ctl_changed);

        snprintf(g_ctl_changed + used, sizeof(g_ctl_changed) - used, "%s\"%s\"",
                 used > 0 ? "," : "", dom->secrets_half);
    }
    tentative = dom->trial_half != NULL && ctl_changed_has(dom->trial_half);
    if (tentative && !have_old) {
        /* A trial always has a previous document (ADR-0055): with nothing to
         * return to, nothing is tried. */
        (void)unlink(stage);
        *status = 500;
        error_body(out, "baseline", "a trial needs a previous document, and there is none");
        goto out;
    }
    if (ctl_put(stage, doc, len, 0600) != 0) {
        *status = 500;
        error_body(out, "write", "cannot stage the document");
        goto out;
    }
    if (dom->check != NULL && dom->check(d, stage, err, sizeof(err)) != 0) {
        (void)unlink(stage);
        *status = 400;
        error_body(out, "invalid", err[0] != '\0' ? err : "the checker refused the document");
        goto out;
    }
    if (mono_ms() - t0 > (unsigned long long)dom->deadline_ms) {
        (void)unlink(stage);
        *status = 504;
        error_body(out, "timeout", "the checker ran past the deadline");
        goto out;
    }
    /* Install. The previous document stays as .prev until the apply proves the
     * new one, which is what makes the revert a rename instead of a rewrite -
     * and for a trial, until the operator keeps it. */
    if (have_old) {
        (void)rename(path, prev);
    }
    if (rename(stage, path) != 0) {
        if (have_old) {
            (void)rename(prev, path);
        }
        *status = 500;
        error_body(out, "write", "cannot install the document");
        goto out;
    }
    if (o != NULL && o->psk.present &&
        ctl_put(d->wifi_psk, o->psk.value, strlen(o->psk.value), 0600) != 0) {
        snprintf(err, sizeof(err), "the passphrase could not be written");
    } else if (o != NULL && o->guest_psk.present &&
               ctl_put(d->wifi_guest_psk, o->guest_psk.value, strlen(o->guest_psk.value), 0600) !=
                   0) {
        snprintf(err, sizeof(err), "the guest passphrase could not be written");
    }
    /* The document's own secrets, each with what was there kept beside it. */
    if (err[0] == '\0' && ctl_secrets_install(d, dom, o, err, sizeof(err)) != 0) {
        /* err says which file, and why */
    }

    if (err[0] == '\0' && dom->apply(d, path, &verify, err, sizeof(err)) == 0 &&
        mono_ms() - t0 <= (unsigned long long)dom->deadline_ms) {
        ok = 1;
        if (tentative && ctl_trial_record_write(d, dom, o, err, sizeof(err)) != 0) {
            ok = 0;                  /* a trial nobody could undo is not applied */
        }
    } else if (err[0] == '\0') {
        snprintf(err, sizeof(err), "the apply ran past the deadline");
    }

    if (!ok) {
        /* Revert: the previous document, applied again, before the answer. */
        struct lg_buf v2;
        char err2[512];
        int back = 0;

        lg_buf_init(&v2);
        ctl_secrets_restore(d, dom, o);
        if (have_old) {
            back = rename(prev, path) == 0 &&
                   dom->apply(d, path, &v2, err2, sizeof(err2)) == 0;
        } else {
            back = unlink(path) == 0 && dom->apply(d, NULL, &v2, err2, sizeof(err2)) == 0;
        }
        reverted = back;
        lg_buf_free(&v2);
        ctl_audit(d, dom->name, "-", reverted ? "reverted" : "error", reverted ? 1 : 0);
        *status = 502;
        lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":false,\"reverted\":");
        lg_buf_puts(out, reverted ? "true" : "false");
        lg_buf_puts(out, ",\"reason\":");
        lg_buf_put_json_string(out, err);
        lg_buf_puts(out, "}");
        goto out;
    }

    if (tentative) {
        /* The trial is open: the record on the disk says what is on trial and
         * what the undo needs; the window is the engine's memory, which starts
         * when this job's answer lands. */
        ctl_audit(d, dom->name, g_ctl_changed, "tentative", 0);
        lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":true,\"applied\":true,"
                         "\"tentative\":true,\"confirm_by_s\":");
        lg_buf_put_json_int(out, ((long long)d->trial_window_ms + 999) / 1000);
    } else {
        /* No trial: nothing is left to go back to. */
        if (dom->trial_half != NULL) {
            (void)unlink(prev);
        }
        ctl_secrets_drop_prev(d, dom, o);
        ctl_audit(d, dom->name, g_ctl_changed, "ok", 0);
        lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":true,\"applied\":true");
    }
    lg_buf_puts(out, ",\"changed\":[");
    if (g_ctl_changed[0] != '\0') {
        lg_buf_puts(out, g_ctl_changed);
    }
    lg_buf_puts(out, "],\"verify\":");
    lg_buf_puts(out, verify.len > 0 ? lg_buf_cstr(&verify) : "null");
    lg_buf_puts(out, ",\"audit_ms\":");
    lg_buf_put_json_int(out, (long long)(mono_ms() - t0));
    lg_buf_puts(out, "}");
out:
    lg_buf_free(&verify);
    lg_buf_free(&canon);
    return 0;
}

/* ---- control jobs (ADR-0034) ------------------------------------------ */

/* One job per domain, eight slots for the seven domains plus slack. The
 * asking connection parks until the engine child answers on its pipe; the
 * loop serves everything else meanwhile. */
#define V5WEB_CTL_JOBS 8
#define CTLJOB_MAGIC "V5JOB1\n"
#define CTLJOB_DEADLINE_SLACK_MS 15000

enum {
    CTLJOB_APPLY,
    CTLJOB_RESET,
    CTLJOB_UNDO,        /* ADR-0055: an open trial back, and the previous document applied again */
    CTLJOB_RECORD,      /* ADR-0055: the row of a trial undone or kept, and its record removed */
    CTLJOB_SMS_LIST,
    CTLJOB_SMS_SEND,
    CTLJOB_SMS_DELETE,
};

struct ctl_job {
    int used;
    int pipe_fd;
    pid_t pid;
    unsigned long long deadline_ms;
    unsigned long long started_ms;
    char domain[V5WEB_DOMAIN_MAX];
    int kind;
    int conn_slot; /* -1: the client left; run to completion for the audit */
    char *out;
    size_t outlen;
    size_t outcap;
};

static struct ctl_job g_ctl_jobs[V5WEB_CTL_JOBS];
/* What a job child closes before it runs the engine: the listeners, the
 * control socket and every client - it serves nobody. Set by main. */
static int g_job_lfd = -1, g_job_hfd = -1, g_job_ufd = -1;
static struct client *g_job_clients;

/* defined below the request cycle; the job paths answer parked connections */
static int client_write(struct client *c, const char *data, size_t len);
static void close_client(struct client *c);

/* The reset engine, extracted so the forked child can run it: remove the
 * operator's document, apply the image default, revert on failure. The
 * caller owns the domain lookup and the 404. */
static int ctl_reset_engine(struct v5webd *d, const struct ctl_domain *dom, struct lg_buf *out,
                            int *status)
{
    const char *path;
    char prev[300], err[512];
    struct lg_buf verify;
    struct stat st;

    *status = 200;
    if (dom->default_doc != NULL) {
        /* A domain whose image default is a document (the link's) always has
         * one: DELETE installs the default through the engine, so it is a
         * trial too when it moves the address (ADR-0055). */
        struct lg_buf dflt;
        int rc;

        lg_buf_init(&dflt);
        if (dom->default_doc(d, &dflt, err, sizeof(err)) != 0) {
            lg_buf_free(&dflt);
            *status = 502;
            error_body(out, "default",
                       err[0] != '\0' ? err : "the image default could not be read");
            return 0;
        }
        rc = ctl_apply(d, dom, lg_buf_cstr(&dflt), dflt.len, NULL, out, status);
        lg_buf_free(&dflt);
        return rc;
    }
    path = ctl_path(d, dom->name);
    if (path == NULL || stat(path, &st) != 0) {
        lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":true,\"applied\":false,"
                         "\"unchanged\":true,\"audit_ms\":0}");
        return 0;
    }
    snprintf(prev, sizeof(prev), "%s.prev", path);
    if (rename(path, prev) != 0) {
        *status = 500;
        error_body(out, "write", "cannot move the document aside");
        return 0;
    }
    lg_buf_init(&verify);
    if (dom->apply(d, NULL, &verify, err, sizeof(err)) != 0) {
        struct lg_buf v2;
        char err2[512];
        int back;

        lg_buf_init(&v2);
        back = rename(prev, path) == 0 && dom->apply(d, path, &v2, err2, sizeof(err2)) == 0;
        lg_buf_free(&v2);
        ctl_audit(d, dom->name, "-", back ? "reverted" : "error", back ? 1 : 0);
        *status = 502;
        lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":false,\"reverted\":");
        lg_buf_puts(out, back ? "true" : "false");
        lg_buf_puts(out, ",\"reason\":");
        lg_buf_put_json_string(out, err[0] != '\0' ? err : "the default did not apply");
        lg_buf_puts(out, "}");
        lg_buf_free(&verify);
        return 0;
    }
    ctl_audit(d, dom->name, "reset", "ok", 0);
    lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":true,\"applied\":true,"
                     "\"changed\":[\"reset\"],\"verify\":");
    lg_buf_puts(out, verify.len > 0 ? lg_buf_cstr(&verify) : "null");
    lg_buf_puts(out, ",\"audit_ms\":0}");
    lg_buf_free(&verify);
    return 0;
}

/* Extract the first JSON object from tool output (ignoring any diagnostic
 * prefix on stderr when stdout+stderr are merged by run_tool). */
static const char *sms_find_json(const char *raw)
{
    const char *p = strchr(raw, '{');
    return p != NULL ? p : "";
}

static void sms_job_run(struct v5webd *d, int kind, const char *body, size_t len,
                        struct lg_buf *out, int *status)
{
    static char raw[CTL_DOC_MAX];
    char jerr[96];

    *status = 502;
    if (d->v5modemd[0] == '\0') {
        *status = 501;
        error_body(out, "unconfigured", "no modem tool configured");
        return;
    }

    if (kind == CTLJOB_SMS_LIST) {
        char *argv[4];
        int rc;
        const char *js;
        struct lg_json *doc;

        argv[0] = d->v5modemd;
        argv[1] = (char *)"sms";
        argv[2] = (char *)"list";
        argv[3] = NULL;
        rc = run_tool(d->v5modemd, argv, raw, sizeof(raw), 25000);
        js = sms_find_json(raw);
        doc = js[0] == '{' ? lg_json_parse(js, jerr, sizeof(jerr)) : NULL;
        if (rc == 0 && doc != NULL) {
            *status = 200;
            (void)lg_json_serialize(doc, out);
            lg_json_free(doc);
            return;
        }
        if (doc != NULL) {
            const char *msg = lg_json_get_str(doc, "error", "SMS inbox unavailable");
            *status = 502;
            error_body(out, "sms_list", msg);
            lg_json_free(doc);
            return;
        }
        *status = 502;
        error_body(out, "sms_list", "SMS inbox unavailable");
        return;
    }

    if (kind == CTLJOB_SMS_SEND) {
        char *copy = malloc(len + 1);
        struct lg_json *req;
        const char *to;
        const char *text;
        char *argv[6];
        int rc;
        const char *js;
        struct lg_json *doc;

        if (copy == NULL) {
            *status = 500;
            error_body(out, "oom", "out of memory");
            return;
        }
        memcpy(copy, body, len);
        copy[len] = '\0';
        req = lg_json_parse(copy, jerr, sizeof(jerr));
        free(copy);
        if (req == NULL || req->type != LG_JSON_OBJ) {
            lg_json_free(req);
            *status = 400;
            error_body(out, "bad_request", "invalid JSON body");
            return;
        }
        to = lg_json_get_str(req, "to", "");
        text = lg_json_get_str(req, "text", "");
        argv[0] = d->v5modemd;
        argv[1] = (char *)"sms";
        argv[2] = (char *)"send";
        argv[3] = (char *)to;
        argv[4] = (char *)text;
        argv[5] = NULL;
        rc = run_tool(d->v5modemd, argv, raw, sizeof(raw), 30000);
        lg_json_free(req);
        js = sms_find_json(raw);
        doc = js[0] == '{' ? lg_json_parse(js, jerr, sizeof(jerr)) : NULL;
        if (rc == 0 && doc != NULL) {
            *status = 200;
            (void)lg_json_serialize(doc, out);
            lg_json_free(doc);
            return;
        }
        if (doc != NULL) {
            const char *msg = lg_json_get_str(doc, "error", "SMS send failed");
            *status = rc == 2 ? 400 : 502;
            error_body(out, rc == 2 ? "bad_request" : "sms_send", msg);
            lg_json_free(doc);
            return;
        }
        *status = 502;
        error_body(out, "sms_send", "SMS send failed");
        return;
    }

    if (kind == CTLJOB_SMS_DELETE) {
        char *copy = malloc(len + 1);
        struct lg_json *req;
        const struct lg_json *arr;
        char idxbuf[8][12];
        char *argv[12];
        int argc = 0;
        int rc;
        const char *js;
        struct lg_json *doc;

        if (copy == NULL) {
            *status = 500;
            error_body(out, "oom", "out of memory");
            return;
        }
        memcpy(copy, body, len);
        copy[len] = '\0';
        req = lg_json_parse(copy, jerr, sizeof(jerr));
        free(copy);
        arr = req != NULL ? lg_json_obj_get(req, "indices") : NULL;
        if (arr == NULL || arr->type != LG_JSON_ARR || arr->count == 0 || arr->count > 8) {
            lg_json_free(req);
            *status = 400;
            error_body(out, "bad_request", "indices must be a non-empty array of 1..8 slot numbers");
            return;
        }
        argv[argc++] = d->v5modemd;
        argv[argc++] = (char *)"sms";
        argv[argc++] = (char *)"delete";
        for (size_t i = 0; i < arr->count; i++) {
            long long v = lg_json_int(lg_json_at(arr, i), -1);
            if (v < 1 || v > 255) {
                lg_json_free(req);
                *status = 400;
                error_body(out, "bad_request", "slot index must be between 1 and 255");
                return;
            }
            snprintf(idxbuf[i], sizeof(idxbuf[i]), "%lld", v);
            argv[argc++] = idxbuf[i];
        }
        argv[argc] = NULL;
        lg_json_free(req);
        rc = run_tool(d->v5modemd, argv, raw, sizeof(raw), 20000);
        js = sms_find_json(raw);
        doc = js[0] == '{' ? lg_json_parse(js, jerr, sizeof(jerr)) : NULL;
        if (rc == 0 && doc != NULL) {
            *status = 200;
            (void)lg_json_serialize(doc, out);
            lg_json_free(doc);
            return;
        }
        if (doc != NULL) {
            const char *msg = lg_json_get_str(doc, "error", "SMS delete failed");
            *status = rc == 2 ? 400 : 502;
            error_body(out, rc == 2 ? "bad_request" : "sms_delete", msg);
            lg_json_free(doc);
            return;
        }
        *status = 502;
        error_body(out, "sms_delete", "SMS delete failed");
        return;
    }
}

static int ctl_undo_engine(struct v5webd *d, const struct ctl_domain *dom, struct lg_buf *out,
                           int *status);
static int ctl_record_engine(struct v5webd *d, const struct ctl_domain *dom, struct lg_buf *out,
                             int *status);

/* The child: nobody to serve, so every socket closes first; then the real
 * engine, unmodified, and its answer framed onto the pipe. */
static void ctl_job_child(struct v5webd *d, const struct ctl_domain *dom, int kind, int wrfd,
                          const char *doc, size_t len, const struct ctl_out *o)
{
    struct lg_buf out;
    int status = 200;
    char head[32];
    int n;

    if (g_job_lfd >= 0) {
        close(g_job_lfd);
    }
    if (g_job_hfd >= 0) {
        close(g_job_hfd);
    }
    if (g_job_ufd >= 0) {
        close(g_job_ufd);
    }
    if (g_job_clients != NULL) {
        for (int i = 0; i < V5WEB_MAX_CONN; i++) {
            if (g_job_clients[i].fd >= 0) {
                close(g_job_clients[i].fd);
            }
        }
    }
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    lg_buf_init(&out);
    if (kind == CTLJOB_APPLY) {
        (void)ctl_apply(d, dom, doc, len, o, &out, &status);
    } else if (kind == CTLJOB_RESET) {
        (void)ctl_reset_engine(d, dom, &out, &status);
    } else if (kind == CTLJOB_UNDO) {
        (void)ctl_undo_engine(d, dom, &out, &status);
    } else if (kind == CTLJOB_RECORD) {
        (void)ctl_record_engine(d, dom, &out, &status);
    } else {
        sms_job_run(d, kind, doc, len, &out, &status);
    }
    n = snprintf(head, sizeof(head), CTLJOB_MAGIC "%d\n", status);
    if (n > 0 && (size_t)n < sizeof(head) && write_all(wrfd, head, (size_t)n) == 0) {
        (void)write_all(wrfd, lg_buf_cstr(&out), out.len);
    }
    close(wrfd);
    _exit(0);
}

static struct client *client_of_slot(int slot)
{
    if (slot < 0 || g_job_clients == NULL) {
        return NULL;
    }
    return &g_job_clients[slot];
}

/* Fork the engine for one domain and park the asking connection. 0: spawned
 * (the caller answers with the deferred sentinel); -1: a live job already
 * holds this domain, and out/status carry the 409. */
static int ctl_spawn(struct v5webd *d, const struct ctl_domain *dom, int kind, struct client *c,
                     const char *doc, size_t len, const struct ctl_out *o, struct lg_buf *out,
                     int *status)
{
    int fds[2];
    pid_t pid;
    int slot = -1;

    for (int i = 0; i < V5WEB_CTL_JOBS; i++) {
        if (!g_ctl_jobs[i].used) {
            if (slot < 0) {
                slot = i;
            }
            continue;
        }
        if (strcmp(g_ctl_jobs[i].domain, dom->name) == 0) {
            *status = 409;
            error_body(out, "busy", "an apply for this domain is already running");
            return -1;
        }
    }
    if (slot < 0 || pipe2(fds, O_CLOEXEC) != 0) {
        *status = 503;
        error_body(out, "busy", "no job slot available");
        return -1;
    }
    /* The read end never waits: the loop drains what is there and returns to
     * its poll. A blocking read on an empty pipe - a job's answer still being
     * written - would hold the whole GUI for the engine (ADR-0034). The write
     * end is its own open file description and stays blocking. */
    (void)fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        *status = 500;
        error_body(out, "fork", "cannot start the engine");
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        ctl_job_child(d, dom, kind, fds[1], doc, len, o);
    }
    close(fds[1]);
    /* One row when the apply starts, before the child can hang. The 2026-11-23
     * wedge left no row at all for the apply that stopped the serve loop,
     * because the ledger only ever wrote on completion (wedge open item 4).
     * A start row names the domain that was in flight even if the answer
     * never comes; the completion row still follows on the normal path. */
    if (kind != CTLJOB_RECORD) {
        ctl_audit(d, dom->name, "-", "started", 0);
    }
    {
        struct ctl_job *job = &g_ctl_jobs[slot];
        int conn_slot = -1;

        if (c != NULL && g_job_clients != NULL && c >= g_job_clients &&
            c < g_job_clients + V5WEB_MAX_CONN) {
            conn_slot = (int)(c - g_job_clients);
        }
        memset(job, 0, sizeof(*job));
        job->used = 1;
        job->pipe_fd = fds[0];
        job->pid = pid;
        job->started_ms = mono_ms();
        /* The backstop has to bound a whole failure chain - check, apply and
         * the revert's second apply - each of which the engine's own
         * deadline only bounds singly. */
        job->deadline_ms = job->started_ms + 2ULL * (unsigned long long)dom->deadline_ms +
                           CTLJOB_DEADLINE_SLACK_MS;
        snprintf(job->domain, sizeof(job->domain), "%s", dom->name);
        job->kind = kind;
        job->conn_slot = conn_slot;
        job->out = malloc(CTL_DOC_MAX + 512);
        job->outcap = job->out != NULL ? CTL_DOC_MAX + 512 : 0;
        job->outlen = 0;
        if (job->out != NULL) {
            job->out[0] = '\0';
        }
    }
    if (c != NULL) {
        c->parked = 1;
    }
    return 0;
}

static int sms_spawn(struct v5webd *d, int kind, struct client *c,
                     const char *body, size_t len, struct lg_buf *out, int *status)
{
    int fds[2];
    pid_t pid;
    int slot = -1;

    for (int i = 0; i < V5WEB_CTL_JOBS; i++) {
        if (!g_ctl_jobs[i].used) {
            if (slot < 0) {
                slot = i;
            }
            continue;
        }
        if (strcmp(g_ctl_jobs[i].domain, "sms") == 0) {
            *status = 409;
            error_body(out, "busy", "an SMS operation is already running");
            return -1;
        }
    }
    if (slot < 0 || pipe2(fds, O_CLOEXEC) != 0) {
        *status = 503;
        error_body(out, "busy", "no job slot available");
        return -1;
    }
    (void)fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK); /* as ctl_spawn */
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        *status = 500;
        error_body(out, "fork", "cannot start SMS job");
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        ctl_job_child(d, NULL, kind, fds[1], body, len, NULL);
    }
    close(fds[1]);
    {
        struct ctl_job *job = &g_ctl_jobs[slot];
        int conn_slot = -1;

        if (c != NULL && g_job_clients != NULL && c >= g_job_clients &&
            c < g_job_clients + V5WEB_MAX_CONN) {
            conn_slot = (int)(c - g_job_clients);
        }
        memset(job, 0, sizeof(*job));
        job->used = 1;
        job->pipe_fd = fds[0];
        job->pid = pid;
        job->started_ms = mono_ms();
        job->deadline_ms = job->started_ms + 35000ULL;
        snprintf(job->domain, sizeof(job->domain), "sms");
        job->kind = kind;
        job->conn_slot = conn_slot;
        job->out = malloc(CTL_DOC_MAX + 512);
        job->outcap = job->out != NULL ? CTL_DOC_MAX + 512 : 0;
        job->outlen = 0;
        if (job->out != NULL) {
            job->out[0] = '\0';
        }
    }
    if (c != NULL) {
        c->parked = 1;
    }
    return 0;
}

static int p_sms_list(struct v5web_app *app, struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;

    *status = 200;
    if (sms_spawn(d, CTLJOB_SMS_LIST, d->cur_client, NULL, 0, out, status) == 0) {
        *status = 0;
    }
    return 0;
}

static int p_sms_send(struct v5web_app *app, const char *body, size_t len,
                      struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    char *copy;
    struct lg_json *req;
    char jerr[96];
    const char *to;
    const char *text;

    copy = malloc(len + 1);
    if (copy == NULL) {
        *status = 500;
        error_body(out, "oom", "out of memory");
        return 0;
    }
    memcpy(copy, body, len);
    copy[len] = '\0';
    req = lg_json_parse(copy, jerr, sizeof(jerr));
    free(copy);
    if (req == NULL || req->type != LG_JSON_OBJ) {
        lg_json_free(req);
        *status = 400;
        error_body(out, "bad_request", "body must be JSON {\"to\":\"...\",\"text\":\"...\"}");
        return 0;
    }
    to = lg_json_get_str(req, "to", "");
    text = lg_json_get_str(req, "text", "");
    if (to[0] == '\0' || text[0] == '\0') {
        lg_json_free(req);
        *status = 400;
        error_body(out, "bad_request", "both 'to' and 'text' are required");
        return 0;
    }
    lg_json_free(req);

    *status = 200;
    if (sms_spawn(d, CTLJOB_SMS_SEND, d->cur_client, body, len, out, status) == 0) {
        *status = 0;
    }
    return 0;
}

static int p_sms_delete(struct v5web_app *app, const char *body, size_t len,
                        struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    char *copy;
    struct lg_json *req;
    const struct lg_json *arr;
    char jerr[96];

    copy = malloc(len + 1);
    if (copy == NULL) {
        *status = 500;
        error_body(out, "oom", "out of memory");
        return 0;
    }
    memcpy(copy, body, len);
    copy[len] = '\0';
    req = lg_json_parse(copy, jerr, sizeof(jerr));
    free(copy);
    arr = req != NULL ? lg_json_obj_get(req, "indices") : NULL;
    if (arr == NULL || arr->type != LG_JSON_ARR || arr->count == 0 || arr->count > 8) {
        lg_json_free(req);
        *status = 400;
        error_body(out, "bad_request", "indices must be a non-empty array of 1..8 slot numbers");
        return 0;
    }
    for (size_t i = 0; i < arr->count; i++) {
        long long v = lg_json_int(lg_json_at(arr, i), -1);
        if (v < 1 || v > 255) {
            lg_json_free(req);
            *status = 400;
            error_body(out, "bad_request", "slot index must be between 1 and 255");
            return 0;
        }
    }
    lg_json_free(req);

    *status = 200;
    if (sms_spawn(d, CTLJOB_SMS_DELETE, d->cur_client, body, len, out, status) == 0) {
        *status = 0;
    }
    return 0;
}

/* ---- trials (ADR-0055) -------------------------------------------------- *
 * A control that can move the operator's own path to the box is applied as a
 * trial. The record is on the disk - <document>.pending while the trial is
 * open, .pending.undone after the owner's boot-time undo, .pending.confirmed
 * after a keep - and holds no time: the window is the engine's memory alone,
 * the poll closes it, and a record an engine finds at its start is by
 * definition unconfirmed. Every row of the ledger comes from a job, so the
 * serve loop only renames a record, drops a window and forks: never an undo,
 * never a row, never at start - only from inside the loop, which is what
 * keeps an undo from being stopped by the web.serve row it would starve. */

/* The record's list, as the ledger's row and the applier read it: "a","b". */
static void ctl_record_list(const struct lg_json *rec, const char *key, struct lg_buf *out)
{
    const struct lg_json *list = rec != NULL ? lg_json_obj_get(rec, key) : NULL;

    for (size_t i = 0; list != NULL && list->type == LG_JSON_ARR && i < list->count; i++) {
        const struct lg_json *v = lg_json_at(list, i);

        if (v->type != LG_JSON_STR || v->str == NULL) {
            continue;
        }
        if (out->len > 0) {
            lg_buf_putc(out, ',');
        }
        lg_buf_put_json_string(out, v->str);
    }
}

static int ctl_record_has(const struct lg_json *rec, const char *key, const char *rel)
{
    const struct lg_json *list = rec != NULL ? lg_json_obj_get(rec, key) : NULL;

    for (size_t i = 0; list != NULL && list->type == LG_JSON_ARR && i < list->count; i++) {
        const struct lg_json *v = lg_json_at(list, i);

        if (v->type == LG_JSON_STR && v->str != NULL && strcmp(v->str, rel) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The undo, as a forked job runs it: the previous document back, each secret
 * the trial overwrote back from its .prev and each one it made new removed,
 * then the applier on the restored document - which renders again, runs the
 * address path and the restart for the halves that had moved. With no .prev
 * beside the record nothing is deleted and what is in place is rendered: the
 * previous document is lost, or the owner's boot verb has already put it back.
 * The row says unconfirmed, and whether there was a previous document. */
static int ctl_undo_engine(struct v5webd *d, const struct ctl_domain *dom, struct lg_buf *out,
                           int *status)
{
    static char record[CTL_TRIAL_RECORD_MAX];
    struct lg_buf verify, changed;
    struct lg_json *rec = NULL;
    const struct lg_json *list;
    const char *docpath = ctl_path(d, dom->name);
    char pending[300], prev[300], path[512], sprev[520], err[512], jerr[96];
    struct stat st;
    size_t len = 0;
    int have_prev, rc = 0;

    lg_buf_init(&verify);
    lg_buf_init(&changed);
    err[0] = '\0';
    *status = 200;
    if (docpath == NULL || docpath[0] == '\0') {
        goto done;
    }
    trial_path(pending, sizeof(pending), docpath, ".pending");
    trial_path(prev, sizeof(prev), docpath, ".prev");
    if (ctl_slurp(pending, record, sizeof(record), &len) != 0) {
        goto done;                   /* nothing is open: nothing to answer */
    }
    rec = lg_json_parse(record, jerr, sizeof(jerr));
    have_prev = lstat(prev, &st) == 0;
    if (have_prev) {
        (void)rename(prev, docpath);
        list = lg_json_obj_get(rec, "secrets");
        for (size_t i = 0; list != NULL && list->type == LG_JSON_ARR && i < list->count; i++) {
            const struct lg_json *v = lg_json_at(list, i);

            if (v->type != LG_JSON_STR || v->str == NULL ||
                ctl_secret_path(path, sizeof(path), d, dom, v->str) != 0) {
                continue;
            }
            snprintf(sprev, sizeof(sprev), "%s.prev", path);
            if (ctl_record_has(rec, "secrets_added", v->str)) {
                (void)unlink(path);
                (void)unlink(sprev);
                ctl_secret_dir_remove(path);
            } else if (lstat(sprev, &st) == 0) {
                (void)rename(sprev, path);
            }
        }
    }
    ctl_record_list(rec, "changed", &changed);
    snprintf(g_ctl_changed, sizeof(g_ctl_changed), "%s", lg_buf_cstr(&changed));
    rc = dom->apply(d, docpath, &verify, err, sizeof(err));
    (void)unlink(pending);
    ctl_audit(d, dom->name, g_ctl_changed[0] != '\0' ? g_ctl_changed : "-", "unconfirmed",
              have_prev ? 1 : 0);
    if (rc != 0) {
        logmsg(d, "error", err);
    }
    lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":");
    lg_buf_puts(out, rc == 0 ? "true" : "false");
    lg_buf_puts(out, ",\"undone\":true,\"reverted\":");
    lg_buf_puts(out, have_prev ? "true" : "false");
    lg_buf_puts(out, ",\"changed\":[");
    lg_buf_puts(out, g_ctl_changed);
    lg_buf_puts(out, "],\"verify\":");
    lg_buf_puts(out, verify.len > 0 ? lg_buf_cstr(&verify) : "null");
    if (rc != 0) {
        lg_buf_puts(out, ",\"reason\":");
        lg_buf_put_json_string(out, err);
    }
    lg_buf_puts(out, "}");
done:
    lg_buf_free(&verify);
    lg_buf_free(&changed);
    lg_json_free(rec);
    return 0;
}

/* A record whose file work is done is recorded once, by this job, and goes:
 * .undone - the owner's verb undid it at boot, and says whether there was a
 * previous document to come back; .confirmed - kept, and every previous copy
 * goes with it. The loop's keep already removed those; a power cut between
 * that and this job is why it is done again. */
static int ctl_record_engine(struct v5webd *d, const struct ctl_domain *dom, struct lg_buf *out,
                             int *status)
{
    static char record[CTL_TRIAL_RECORD_MAX];
    static const char *const suffix[2] = { ".pending.undone", ".pending.confirmed" };
    struct lg_buf changed;
    struct lg_json *rec;
    const struct lg_json *list;
    const char *docpath = ctl_path(d, dom->name), *row;
    char rpath[300], path[512], sprev[520], jerr[96];
    size_t len;
    int n = 0;

    lg_buf_init(&changed);
    (void)status;
    if (docpath == NULL || docpath[0] == '\0') {
        goto done;
    }
    for (int k = 0; k < 2; k++) {
        trial_path(rpath, sizeof(rpath), docpath, suffix[k]);
        if (ctl_slurp(rpath, record, sizeof(record), &len) != 0) {
            continue;
        }
        rec = lg_json_parse(record, jerr, sizeof(jerr));
        lg_buf_free(&changed);
        lg_buf_init(&changed);
        ctl_record_list(rec, "changed", &changed);
        row = changed.len > 0 ? lg_buf_cstr(&changed) : dom->trial_half;
        if (k == 0) {
            int no_previous = rec == NULL || lg_json_get_bool(rec, "no_previous", 0);

            ctl_audit(d, dom->name, row, "unconfirmed", no_previous ? 0 : 1);
        } else {
            list = rec != NULL ? lg_json_obj_get(rec, "secrets") : NULL;
            for (size_t i = 0; list != NULL && list->type == LG_JSON_ARR && i < list->count; i++) {
                const struct lg_json *v = lg_json_at(list, i);

                if (v->type != LG_JSON_STR || v->str == NULL ||
                    ctl_secret_path(path, sizeof(path), d, dom, v->str) != 0) {
                    continue;
                }
                snprintf(sprev, sizeof(sprev), "%s.prev", path);
                (void)unlink(sprev);
            }
            trial_path(path, sizeof(path), docpath, ".prev");
            (void)unlink(path);
            ctl_audit(d, dom->name, row, "confirmed", 0);
        }
        (void)unlink(rpath);
        n++;
        lg_json_free(rec);
        rec = NULL;
    }
done:
    lg_buf_free(&changed);
    lg_buf_putf(out, "{\"schema\":\"v5.control.record.v1\",\"ok\":true,\"recorded\":%d}", n);
    return 0;
}

static int ctl_job_holds(const char *domain)
{
    for (int i = 0; i < V5WEB_CTL_JOBS; i++) {
        if (g_ctl_jobs[i].used && strcmp(g_ctl_jobs[i].domain, domain) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Whether a trial's record is on the disk. */
static int trial_pending(struct v5webd *d, const struct ctl_domain *dom)
{
    char path[300];
    struct stat st;

    if (dom->trial_half == NULL || ctl_path(d, dom->name) == NULL) {
        return 0;
    }
    trial_path(path, sizeof(path), ctl_path(d, dom->name), ".pending");
    return lstat(path, &st) == 0;
}

/* Whether a kept/undone trial still waits for its ledger job (CTLJOB_RECORD)
 * to finish cleaning up .prev files. */
static int trial_settling(struct v5webd *d, const struct ctl_domain *dom)
{
    char path[320];
    struct stat st;
    const char *docpath = ctl_path(d, dom->name);

    if (dom->trial_half == NULL || docpath == NULL) {
        return 0;
    }
    trial_path(path, sizeof(path), docpath, ".pending.confirmed");
    if (lstat(path, &st) == 0) {
        return 1;
    }
    trial_path(path, sizeof(path), docpath, ".pending.undone");
    return lstat(path, &st) == 0;
}

/* Keeping a trial is one operation: the record is renamed, and with it the
 * window ends. The job that finds the record renamed writes the row and lets
 * the previous copies go - so a power cut right after the rename leaves the
 * next start to finish it. 0 kept; 1 no trial is open; -1 and the reason. */
static int trial_keep(struct v5webd *d, const struct ctl_domain *dom, char *err, size_t errsz)
{
    char pending[300], confirmed[300];
    const char *docpath = ctl_path(d, dom->name);

    if (trial_find(dom->name) == NULL || docpath == NULL) {
        return 1;
    }
    trial_path(pending, sizeof(pending), docpath, ".pending");
    trial_path(confirmed, sizeof(confirmed), docpath, ".pending.confirmed");
    if (rename(pending, confirmed) != 0) {
        if (errno == ENOENT) {
            trial_drop(dom->name);
            return 1;
        }
        snprintf(err, errsz, "the trial's record could not be renamed: %s", strerror(errno));
        return -1;
    }
    trial_drop(dom->name);
    return 0;
}

/* The window starts when the job's answer says the trial is open: the loop
 * learns it from the record on the disk, never from work of its own. */
static void trial_open(struct v5webd *d, const char *domain, unsigned long long window_ms)
{
    struct ctl_trial *t = trial_find(domain);

    (void)d;
    if (t == NULL) {
        for (int i = 0; i < CTL_TRIALS_MAX && t == NULL; i++) {
            if (!g_trials[i].used) {
                t = &g_trials[i];
            }
        }
    }
    if (t == NULL) {
        return;
    }
    t->used = 1;
    snprintf(t->domain, sizeof(t->domain), "%s", domain);
    t->ends_ms = mono_ms() + window_ms;
}

/* Once every turn of the loop, for each domain that has trials. A job that
 * just landed opened one; a window that closed, a record found with no window
 * of its own, and a record whose file work is done are each a job, forked
 * from here and never run here. A job that already holds the domain is left
 * to finish first: the next turn asks again. */
static void trial_scan(struct v5webd *d)
{
    struct lg_buf out;
    struct stat st;
    int status;

    if (g_landed_tentative) {
        g_landed_tentative = 0;
        trial_open(d, g_landed_domain, (unsigned long long)d->trial_window_ms);
    }
    for (size_t i = 0; i < sizeof(k_domains) / sizeof(k_domains[0]); i++) {
        const struct ctl_domain *dom = &k_domains[i];
        struct ctl_trial *t;
        const char *docpath;
        char path[300];
        int has_pending;

        if (dom->trial_half == NULL || ctl_job_holds(dom->name)) {
            continue;
        }
        docpath = ctl_path(d, dom->name);
        if (docpath == NULL || docpath[0] == '\0') {
            continue;
        }
        trial_path(path, sizeof(path), docpath, ".pending");
        has_pending = lstat(path, &st) == 0;
        t = trial_find(dom->name);
        if (t != NULL && !has_pending) {
            /* Kept by hand while the socket was silent: the renamed record is
             * all that is left, and the job below takes it. */
            trial_drop(dom->name);
            t = NULL;
        }
        if (has_pending && (t == NULL || mono_ms() >= t->ends_ms)) {
            /* The window closed, or a record nobody counts: unconfirmed. */
            trial_drop(dom->name);
            lg_buf_init(&out);
            status = 200;
            if (ctl_spawn(d, dom, CTLJOB_UNDO, NULL, NULL, 0, NULL, &out, &status) != 0) {
                logmsg(d, "error", lg_buf_cstr(&out));
            }
            lg_buf_free(&out);
            continue;
        }
        if (t != NULL) {
            continue;                /* the window still counts */
        }
        trial_path(path, sizeof(path), docpath, ".pending.undone");
        if (lstat(path, &st) != 0) {
            trial_path(path, sizeof(path), docpath, ".pending.confirmed");
            if (lstat(path, &st) != 0) {
                continue;
            }
        }
        lg_buf_init(&out);
        status = 200;
        if (ctl_spawn(d, dom, CTLJOB_RECORD, NULL, NULL, 0, NULL, &out, &status) != 0) {
            logmsg(d, "error", lg_buf_cstr(&out));
        }
        lg_buf_free(&out);
    }
}

/* Deliver one finished job's answer to its parked connection (or reap an
 * orphan quietly). framing: CTLJOB_MAGIC, the status line, then the body. */
static void ctl_job_answer(struct ctl_job *job, int fallback_status, const char *fallback_body)
{
    struct client *c = client_of_slot(job->conn_slot);
    struct lg_buf b;
    int status = fallback_status;
    const char *body = fallback_body;
    size_t body_len = strlen(fallback_body);
    int keep = 1;

    /* The answer is complete at EOF; the child may still be on its way out,
     * and a child the kernel holds is parked, never waited for. */
    (void)end_child(job->pid, 0, V5WEB_NATURAL_MS,
                    (long long)(job->deadline_ms - mono_ms()), "control job", NULL);
    if (job->out != NULL && job->outlen > strlen(CTLJOB_MAGIC) &&
        memcmp(job->out, CTLJOB_MAGIC, strlen(CTLJOB_MAGIC)) == 0) {
        char *p = job->out + strlen(CTLJOB_MAGIC);
        char *nl = strchr(p, '\n');

        if (nl != NULL) {
            *nl = '\0';
            status = atoi(p);
            body = nl + 1;
            body_len = job->outlen - (size_t)(body - job->out);
        }
    }
    /* A trial opens with the answer that says so, whether the apply was a POST
     * or a DELETE (the image default can move the address too). */
    if ((job->kind == CTLJOB_APPLY || job->kind == CTLJOB_RESET) && status == 200 &&
        body_len > 0 && strstr(body, "\"tentative\":true") != NULL) {
        g_landed_tentative = 1;
        snprintf(g_landed_domain, sizeof(g_landed_domain), "%s", job->domain);
    }
    if (c != NULL && c->parked && c->fd >= 0) {
        lg_buf_init(&b);
        v5web_head(&b, status, "application/json", body_len, 1, NULL, c->keep_after,
                   c->tls != NULL ? 1 : 0);
        if (body_len > 0) {
            lg_buf_puts(&b, body);
        }
        if (client_write(c, b.data, b.len) != 0) {
            keep = 0;
        }
        lg_buf_free(&b);
        c->requests++;
        c->len = 0;
        c->have_head = 0;
        c->head_end = 0;
        c->total = 0;
        c->last_ms = mono_ms();
        c->parked = 0;
        if (!keep || !c->keep_after) {
            close_client(c);
        }
    }
    if (job->out != NULL) {
        free(job->out);
        job->out = NULL;
    }
    if (job->pipe_fd >= 0) {
        close(job->pipe_fd);
    }
    job->used = 0;
}

/* Drain one job's pipe; the answer is delivered when the child closes it. */
static void ctl_job_readable(struct ctl_job *job)
{
    for (;;) {
        ssize_t n;

        if (job->out == NULL || job->outlen + 4096 > job->outcap) {
            break;
        }
        n = read(job->pipe_fd, job->out + job->outlen, job->outcap - job->outlen);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;                 /* EAGAIN: the answer is not all here yet */
        }
        if (n == 0) {
            ctl_job_answer(job, 502, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":"
                                     "\"control\",\"message\":\"the engine closed early\"}}");
            return;
        }
        job->outlen += (size_t)n;
        job->out[job->outlen] = '\0';
    }
}

/* The deadline backstop and shutdown both land here. The backstop bounds the
 * job, and so must bound itself: the SIGKILL is sent, the child is asked
 * without waiting, and one the kernel still holds is parked. A blocking wait
 * here turned the backstop into the hang (2026-11-23). */
static void ctl_job_kill(struct ctl_job *job, int status, const char *body)
{
    (void)end_child(job->pid, 1, 0, 0, "control job", NULL);
    if (job->out != NULL) {
        free(job->out);
        job->out = NULL;
    }
    if (job->pipe_fd >= 0) {
        close(job->pipe_fd);
    }
    job->used = 0;
    {
        struct client *c = client_of_slot(job->conn_slot);

        if (c != NULL && c->parked && c->fd >= 0) {
            struct lg_buf b;
            size_t body_len = strlen(body);

            lg_buf_init(&b);
            v5web_head(&b, status, "application/json", body_len, 1, NULL, c->keep_after,
                       c->tls != NULL ? 1 : 0);
            lg_buf_puts(&b, body);
            (void)client_write(c, b.data, b.len);
            lg_buf_free(&b);
            c->requests++;
            c->len = 0;
            c->have_head = 0;
            c->head_end = 0;
            c->total = 0;
            c->last_ms = mono_ms();
            c->parked = 0;
            close_client(c);
        }
    }
}

static void ctl_jobs_shutdown(void)
{
    for (int i = 0; i < V5WEB_CTL_JOBS; i++) {
        if (g_ctl_jobs[i].used) {
            ctl_job_kill(&g_ctl_jobs[i], 503,
                         "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"stopping\","
                         "\"message\":\"the daemon stopped before the engine answered\"}}");
        }
    }
}

/* The last audit row for one domain, as {"ts_ms","changed","result","reverted"}. */
static void ctl_last(struct v5webd *d, const char *domain, struct lg_buf *out)
{
    static char text[8192];
    size_t len = 0;
    ssize_t found = -1;
    size_t start;

    if (d->up.control_audit == NULL || ctl_slurp(d->up.control_audit, text, sizeof(text), &len) != 0 ||
        len == 0) {
        lg_buf_puts(out, "null");
        return;
    }
    /* Walk the whole (bounded) tail: the file is short by construction and one
     * 8 KiB window holds hundreds of rows. */
    for (size_t i = 0; i + 1 < len; i++) {
        if ((i == 0 || text[i - 1] == '\n')) {
            size_t j = i;
            while (j < len && text[j] != '\t' && j - i < 32) {
                j++;
            }
            if (j < len && text[j] == '\t' && strlen(domain) == j - i &&
                memcmp(text + i, domain, j - i) == 0) {
                found = (ssize_t)i;
            }
        }
    }
    if (found < 0) {
        lg_buf_puts(out, "null");
        return;
    }
    start = (size_t)found;
    {
        char row[512];
        size_t n = 0;
        while (start + n < len && text[start + n] != '\n' && n + 1 < sizeof(row)) {
            row[n] = text[start + n];
            n++;
        }
        row[n] = '\0';
        {
            /* ts_ms, domain, changed, result, reverted */
            char *fields[5] = { NULL };
            int nf = 0;
            char *p = row;
            fields[nf++] = p;
            for (; *p != '\0' && nf < 5; p++) {
                if (*p == '\t') {
                    *p = '\0';
                    fields[nf++] = p + 1;
                }
            }
            if (nf >= 4) {
                lg_buf_puts(out, "{\"ts_ms\":");
                lg_buf_put_json_int(out, atoll(fields[0]));
                lg_buf_puts(out, ",\"changed\":");
                lg_buf_put_json_string(out, fields[2]);
                lg_buf_puts(out, ",\"result\":");
                lg_buf_put_json_string(out, fields[3]);
                lg_buf_puts(out, ",\"reverted\":");
                lg_buf_puts(out, nf >= 5 && atoi(fields[4]) != 0 ? "true" : "false");
                lg_buf_puts(out, "}");
                return;
            }
        }
    }
    lg_buf_puts(out, "null");
}

/* POST /api/v1/forwards: the body is the v5.portmap.v1 document. It becomes
 * the overlay only after v5nft has judged it, and the same call applies it -
 * so "saved" and "in force" are one answer, not two. */
static int p_forwards_write(struct v5web_app *app, const char *body, size_t len,
                            struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    const struct ctl_domain *dom = ctl_find("ports");

    /* The legacy route is the ports domain with the document as the body: one
     * applier, one audit row, one answer shape. */
    if (dom == NULL) {
        *status = 500;
        error_body(out, "unconfigured", "the ports domain is missing from this build");
        return 0;
    }
    *status = 200;
    if (ctl_spawn(d, dom, CTLJOB_APPLY, d->cur_client, body, len, NULL, out, status) == 0) {
        *status = 0; /* deferred (ADR-0034): the loop owns the answer */
    }
    return 0;
}

/* ---- the control routes (ADR-0030) ------------------------------------- */

static int p_control_list(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    size_t n = sizeof(k_domains) / sizeof(k_domains[0]);

    lg_buf_puts(out, "{\"schema\":\"v5.web.control.v1\",\"version\":1,\"domains\":[");
    for (size_t i = 0; i < n; i++) {
        const struct ctl_domain *dom = &k_domains[i];
        const char *path = ctl_path(d, dom->name);
        struct stat st;

        if (i > 0) {
            lg_buf_putc(out, ',');
        }
        lg_buf_puts(out, "{\"name\":");
        lg_buf_put_json_string(out, dom->name);
        lg_buf_puts(out, ",\"doc\":");
        lg_buf_put_json_string(out, path != NULL ? path : "");
        lg_buf_puts(out, ",\"present\":");
        lg_buf_puts(out, path != NULL && stat(path, &st) == 0 ? "true" : "false");
        lg_buf_puts(out, ",\"editable\":true,\"last\":");
        ctl_last(d, dom->name, out);
        lg_buf_puts(out, "}");
    }
    lg_buf_puts(out, "]}");
    return 0;
}

static int p_control_get(struct v5web_app *app, const char *domain, struct lg_buf *out,
                         int *status)
{
    struct v5webd *d = app->ctx;
    const struct ctl_domain *dom = ctl_find(domain);
    const char *path;
    struct lg_buf body;
    struct stat st;
    char err[256];

    if (dom == NULL) {
        *status = 404;
        error_body(out, "not_found", "no such control domain");
        return 0;
    }
    path = ctl_path(d, dom->name);
    lg_buf_init(&body);
    if (dom->view(d, &body, err, sizeof(err)) != 0) {
        *status = 502;
        error_body(out, "internal", err);
        lg_buf_free(&body);
        return 0;
    }
    lg_buf_puts(out, "{\"schema\":\"v5.control.view.v1\",\"version\":1,\"name\":");
    lg_buf_put_json_string(out, dom->name);
    lg_buf_puts(out, ",\"doc\":");
    lg_buf_put_json_string(out, path != NULL ? path : "");
    lg_buf_puts(out, ",\"present\":");
    lg_buf_puts(out, path != NULL && stat(path, &st) == 0 ? "true" : "false");
    lg_buf_puts(out, ",\"editable\":true,\"why\":");
    lg_buf_put_json_string(out, dom->why);
    lg_buf_puts(out, ",\"last\":");
    ctl_last(d, dom->name, out);
    /* body is {"data":…,"defaults":…,"live":…}; splice it without its brace. */
    if (body.len > 1 && body.data[0] == '{') {
        lg_buf_putc(out, ',');
        lg_buf_puts(out, lg_buf_cstr(&body) + 1);
    } else {
        lg_buf_puts(out, "}");
    }
    lg_buf_free(&body);
    return 0;
}

/* ---- the operator SSH keys ------------------------------------------- *
 *
 * A prod image carries no baked key (ADR-0058): the public keys of the
 * operator live in /data/v5/etc/authorized_keys and are staged into the
 * dropbear paths /etc/dropbear and /root/.ssh at boot. This pair is the one
 * writer of that file: GET lists it, POST replaces it, validates every line
 * (no authorized_keys options), writes 0600 atomically and runs the fixed
 * stager. The private key never reaches the box; the page accepts the public
 * half only.
 */
#define SSH_KEYS_MAX 16
#define SSH_FILE_MAX 65536

static int p_ssh_keys(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    char *text;
    size_t len = 0, i, count = 0, start = 0;
    int present;
    char num[24];

    text = malloc(SSH_FILE_MAX + 1);
    if (text == NULL) {
        return -1;
    }
    present = lg_read_file(d->ssh_keys, text, SSH_FILE_MAX, &len) == 0;
    if (!present) {
        len = 0;
    }
    text[len] = 0;
    lg_buf_puts(out, "{\"schema\":\"v5.web.ssh.v1\",\"path\":");
    lg_buf_put_json_string(out, d->ssh_keys);
    lg_buf_puts(out, ",\"present\":");
    lg_buf_puts(out, present ? "true" : "false");
    lg_buf_puts(out, ",\"keys\":[");
    for (i = 0; i <= len; i++) {
        if (i == len || text[i] == '\n') {
            size_t end = i;
            char saved;

            while (start < end && (text[start] == ' ' || text[start] == '\t')) start++;
            while (end > start && (text[end - 1] == '\r' || text[end - 1] == ' ' ||
                                   text[end - 1] == '\t')) end--;
            if (end > start && text[start] != '#') {
                if (count++ > 0) lg_buf_putc(out, ',');
                saved = text[end];
                text[end] = 0;
                lg_buf_put_json_string(out, text + start);
                text[end] = saved;
            }
            start = i + 1;
        }
    }
    snprintf(num, sizeof(num), "%zu", count);
    lg_buf_puts(out, "],\"count\":");
    lg_buf_puts(out, num);
    lg_buf_putc(out, '}');
    free(text);
    return 0;
}

static int p_ssh_keys_write(struct v5web_app *app, const char *body, size_t len,
                            struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    char *copy, err[160], sout[512], num[24];
    struct lg_json *req;
    const struct lg_json *arr;
    struct lg_buf text;
    const char *seen[SSH_KEYS_MAX];
    size_t n = 0, i;
    int rc;

    *status = 200;
    if (len == 0 || len > SSH_FILE_MAX) {
        *status = 413;
        error_body(out, "too_large", "the key document is bounded to 64 KiB");
        return 0;
    }
    copy = malloc(len + 1);
    if (copy == NULL) {
        *status = 500;
        error_body(out, "oom", "out of memory");
        return 0;
    }
    memcpy(copy, body, len);
    copy[len] = 0;
    req = lg_json_parse(copy, err, sizeof(err));
    free(copy);
    if (req == NULL || req->type != LG_JSON_OBJ) {
        *status = 400;
        error_body(out, "bad_request", req != NULL ? "body must be a JSON object" : err);
        lg_json_free(req);
        return 0;
    }
    if (strcmp(lg_json_get_str(req, "schema", ""), "v5.ssh.v1") != 0) {
        *status = 400;
        error_body(out, "bad_request", "schema must be v5.ssh.v1");
        lg_json_free(req);
        return 0;
    }
    arr = lg_json_obj_get(req, "keys");
    if (arr == NULL || arr->type != LG_JSON_ARR || arr->count > SSH_KEYS_MAX) {
        *status = 400;
        error_body(out, "bad_request", "keys must be an array of at most 16 public-key lines");
        lg_json_free(req);
        return 0;
    }
    lg_buf_init(&text);
    for (i = 0; i < arr->count; i++) {
        const char *key = lg_json_str(arr->values[i]);
        size_t j;
        int dup = 0;

        if (key == NULL) {
            *status = 400;
            error_body(out, "bad_request", "every key must be a string");
            goto done;
        }
        if (!v5ssh_key_line_ok(key, strlen(key), err, sizeof(err))) {
            char why[220];
            snprintf(why, sizeof(why), "key %zu: %s", i + 1, err);
            *status = 400;
            error_body(out, "invalid", why);
            goto done;
        }
        for (j = 0; j < n; j++) {
            if (strcmp(seen[j], key) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;
        if (n > 0) lg_buf_putc(&text, '\n');
        lg_buf_puts(&text, key);
        seen[n++] = key;
    }
    if (lg_atomic_write_path_mode(d->ssh_keys, text.len > 0 ? text.data : "", text.len, 0600) != 0) {
        *status = 500;
        error_body(out, "write_failed", "the key file could not be written");
        goto done;
    }
    {
        char *argv[] = { d->ssh_stager, NULL };
        rc = run_tool(d->ssh_stager, argv, sout, sizeof(sout), 5000);
    }
    lg_buf_puts(out, "{\"schema\":\"v5.web.ssh.v1\",\"path\":");
    lg_buf_put_json_string(out, d->ssh_keys);
    lg_buf_puts(out, ",\"keys\":[");
    for (i = 0; i < n; i++) {
        if (i > 0) lg_buf_putc(out, ',');
        lg_buf_put_json_string(out, seen[i]);
    }
    snprintf(num, sizeof(num), "%zu", n);
    lg_buf_puts(out, "],\"count\":");
    lg_buf_puts(out, num);
    lg_buf_puts(out, ",\"applied\":");
    lg_buf_puts(out, rc == 0 ? "true" : "false");
    if (rc != 0) {
        lg_buf_puts(out, ",\"error\":");
        lg_buf_put_json_string(out, sout[0] != 0 ? sout : "the stager did not run");
    }
    lg_buf_putc(out, '}');
    *status = 200;
done:
    lg_buf_free(&text);
    lg_json_free(req);
    return 0;
}

static int p_control_post(struct v5web_app *app, const char *domain, const char *body, size_t len,
                          struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    const struct ctl_domain *dom = ctl_find(domain);
    struct lg_json *root;
    const struct lg_json *data;
    char err[256];

    if (dom == NULL) {
        *status = 404;
        error_body(out, "not_found", "no such control domain");
        return 0;
    }
    if (trial_pending(d, dom)) {
        *status = 409;
        error_body(out, "pending", "a trial is open on this domain: confirm it, or undo it, first");
        return 0;
    }
    if (trial_settling(d, dom)) {
        *status = 409;
        error_body(out, "busy", "a trial on this domain is settling: try again in a moment");
        return 0;
    }
    if (len > CTL_DOC_MAX) {
        *status = 413;
        error_body(out, "too_large", "the body is bounded to 32 KiB");
        return 0;
    }
    root = lg_json_parse(body, err, sizeof(err));
    if (root == NULL) {
        *status = 400;
        error_body(out, "bad_request", err);
        return 0;
    }
    if (strcmp(lg_json_get_str(root, "schema", ""), "v5.control.v1") != 0) {
        *status = 400;
        error_body(out, "bad_request", "schema must be v5.control.v1");
        lg_json_free(root);
        return 0;
    }
    if (lg_json_get_int(root, "version", 0) != 1) {
        *status = 400;
        error_body(out, "bad_request", "version must be 1");
        lg_json_free(root);
        return 0;
    }
    data = lg_json_obj_get(root, "data");
    if (data == NULL || data->type != LG_JSON_OBJ) {
        *status = 400;
        error_body(out, "bad_request", "data must be an object");
        lg_json_free(root);
        return 0;
    }
    memset(&g_ctl, 0, sizeof(g_ctl));
    if (dom->build(d, data, &g_ctl, err, sizeof(err)) != 0) {
        *status = 400;
        error_body(out, "invalid", err);
        lg_json_free(root);
        return 0;
    }
    lg_json_free(root);
    if (ctl_spawn(d, dom, CTLJOB_APPLY, d->cur_client, g_ctl.doc, g_ctl.doclen, &g_ctl, out,
                  status) == 0) {
        *status = 0; /* deferred (ADR-0034): the loop owns the answer */
    }
    return 0;
}

/* DELETE: back to the image default. The user document goes, the owner applies
 * the built-in one, and a failure puts the operator's document back. */
static int p_control_reset(struct v5web_app *app, const char *domain, struct lg_buf *out,
                           int *status)
{
    struct v5webd *d = app->ctx;
    const struct ctl_domain *dom = ctl_find(domain);

    if (dom == NULL) {
        *status = 404;
        error_body(out, "not_found", "no such control domain");
        return 0;
    }
    if (trial_pending(d, dom)) {
        *status = 409;
        error_body(out, "pending", "a trial is open on this domain: confirm it, or undo it, first");
        return 0;
    }
    if (trial_settling(d, dom)) {
        *status = 409;
        error_body(out, "busy", "a trial on this domain is settling: try again in a moment");
        return 0;
    }
    if (ctl_spawn(d, dom, CTLJOB_RESET, d->cur_client, NULL, 0, NULL, out, status) == 0) {
        *status = 0; /* deferred (ADR-0034): the loop owns the answer */
    }
    return 0;
}

/* POST /api/v1/control/<domain>/confirm (ADR-0055): keep the trial that is
 * open, or undo it now. The loop answers at once: keeping is one rename - the
 * record's - and the job that finds it renamed writes the row and lets the
 * previous copies go; undoing is a job like the window's own close. */
static int p_control_confirm(struct v5web_app *app, const char *domain, const char *body,
                             size_t len, struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    const struct ctl_domain *dom = ctl_find(domain);
    struct lg_json *req;
    char jerr[96], err[160];
    const struct lg_json *keep;
    int rc;

    *status = 200;
    if (dom == NULL || dom->trial_half == NULL) {
        *status = 404;
        error_body(out, "not_found", "no such control domain with a trial");
        return 0;
    }
    req = len > 0 && len <= 4096 ? lg_json_parse(body, jerr, sizeof(jerr)) : NULL;
    keep = req != NULL ? lg_json_obj_get(req, "keep") : NULL;
    if (req == NULL || req->type != LG_JSON_OBJ || keep == NULL || keep->type != LG_JSON_BOOL) {
        lg_json_free(req);
        *status = 400;
        error_body(out, "bad_request", "the body must be {\"keep\":true} or {\"keep\":false}");
        return 0;
    }
    rc = keep->boolean;
    lg_json_free(req);
    if (rc) {
        rc = trial_keep(d, dom, err, sizeof(err));
        if (rc == 1) {
            *status = 409;
            error_body(out, "no_trial", "no trial is open on this domain");
            return 0;
        }
        if (rc != 0) {
            *status = 500;
            error_body(out, "write", err);
            return 0;
        }
        lg_buf_puts(out, "{\"schema\":\"v5.control.confirm.v1\",\"ok\":true,\"kept\":true}");
        return 0;
    }
    if (!trial_pending(d, dom)) {
        *status = 409;
        error_body(out, "no_trial", "no trial is open on this domain");
        return 0;
    }
    trial_drop(dom->name);
    if (ctl_spawn(d, dom, CTLJOB_UNDO, NULL, NULL, 0, NULL, out, status) != 0) {
        return 0;                   /* 409 busy, or 503: out and status say which */
    }
    *status = 202;
    lg_buf_puts(out, "{\"schema\":\"v5.control.confirm.v1\",\"ok\":true,\"kept\":false,"
                     "\"undoing\":true}");
    return 0;
}

/* POST /api/v1/system/reboot: answered 202, then the poll loop acts, because a
 * request path that reboots the box never gets to send its answer. */
static int p_reboot(struct v5web_app *app, struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;

    d->reboot_at_ms = mono_ms() + 300;
    ctl_audit(d, "system", "reboot", "scheduled", 0);
    lg_buf_puts(out, "{\"schema\":\"v5.web.reboot.v1\",\"ok\":true,\"reboot\":\"scheduled\","
                     "\"in_ms\":300}");
    *status = 202;
    return 0;
}

static int p_forwards(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    struct lg_buf doc;
    long long age = -1;
    char err[96];
    int ok;

    lg_buf_init(&doc);
    ok = up_json_file(d->up.portmap, &doc, &age, err, sizeof(err)) == 0;
    lg_buf_puts(out, "{\"schema\":\"v5.web.forwards.v1\",\"present\":");
    lg_buf_puts(out, ok ? "true" : "false");
    lg_buf_puts(out, ",\"age_ms\":");
    lg_buf_put_json_int(out, age);
    lg_buf_puts(out, ",\"doc\":");
    lg_buf_puts(out, ok ? lg_buf_cstr(&doc) : "null");
    lg_buf_puts(out, ",\"editable\":true,\"why\":");
    lg_buf_put_json_string(out,
                           "a forward may only name a host on this LAN and a port the image does "
                           "not serve; the box judges the document with v5nft and applies it in "
                           "the same call (docs/archive/reference/port-forwards.md)");
    lg_buf_puts(out, ",\"rows\":0}");
    lg_buf_free(&doc);
    return 0;
}

static int p_config(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    return up_config_view(&d->up, out) == 0 ? 0 : -1;
}

static int p_config_write(struct v5web_app *app, const char *body, int reset,
                          struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    return up_config_write(&d->up, body, reset, out, status);
}

static int p_services(struct v5web_app *app, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    char line[V5WEB_JSON_MAX];
    lg_buf_puts(out, "{\"schema\":\"v5.web.services.v1\",\"ok\":");
    if (up_unix_line(d->up.super_socket, "STATUS", line, sizeof(line), 500) == 0 &&
        strncmp(line, "OK ", 3) == 0) {
        lg_buf_puts(out, "true,\"doc\":");
        lg_buf_puts(out, line + 3);
    } else {
        lg_buf_puts(out, "false,\"doc\":null");
    }
    lg_buf_puts(out, "}");
    return 0;
}

static int unit_exists(const char *dir, const char *unit)
{
    char path[512];
    struct stat st;
    if (unit == NULL || strchr(unit, '/') != NULL || strstr(unit, "..") != NULL) {
        return 0;
    }
    if (strlen(unit) + 5 > sizeof(path)) {
        return 0;
    }
    if (lg_path_join(path, sizeof(path), dir, unit) != 0) {
        return 0;
    }
    strncat(path, ".svc", sizeof(path) - strlen(path) - 1);
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int core_unit(const char *unit)
{
    return strcmp(unit, "v5super") == 0 || strcmp(unit, "v5state") == 0 ||
           strcmp(unit, "v5health") == 0 || strcmp(unit, "v5logd") == 0;
}

static int p_action(struct v5web_app *app, const char *unit, const char *action,
                    struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    char line[256];
    char reply[4096];
    int rc;

    if (!unit_exists(d->manifest_dir, unit)) {
        *status = 404;
        lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"not_found\","
                         "\"message\":\"no such unit\"}}");
        return -1;
    }
    if (strcmp(action, "stop") == 0 && core_unit(unit)) {
        *status = 403;
        lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"core_unit\","
                         "\"message\":");
        lg_buf_put_json_string(out,
                               "a browser must not remove the plane's own supervision; restart it "
                               "or use SSH");
        lg_buf_puts(out, "}}");
        return -1;
    }
    if (strcmp(action, "start") == 0) {
        snprintf(line, sizeof(line), "START %s", unit);
    } else if (strcmp(action, "stop") == 0) {
        snprintf(line, sizeof(line), "STOP %s", unit);
    } else {
        snprintf(line, sizeof(line), "RESTART %s", unit);
    }
    rc = up_unix_line(d->up.super_socket, line, reply, sizeof(reply), 800);
    lg_buf_puts(out, "{\"schema\":\"v5.web.action.v1\",\"unit\":");
    lg_buf_put_json_string(out, unit);
    lg_buf_puts(out, ",\"action\":");
    lg_buf_put_json_string(out, action);
    lg_buf_puts(out, ",\"accepted\":");
    lg_buf_puts(out, (rc == 0 && strncmp(reply, "OK", 2) == 0) ? "true" : "false");
    lg_buf_puts(out, ",\"reply\":");
    lg_buf_put_json_string(out, rc == 0 ? reply : "supervisor unreachable");
    lg_buf_puts(out, ",\"status\":");
    {
        char one[4096];
        char cmd[96];
        snprintf(cmd, sizeof(cmd), "STATUS %s", unit);
        if (up_unix_line(d->up.super_socket, cmd, one, sizeof(one), 500) == 0 &&
            strncmp(one, "OK ", 3) == 0) {
            (void)lg_buf_puts(out, one + 3);
        } else {
            lg_buf_puts(out, "null");
        }
    }
    lg_buf_puts(out, "}");
    if (rc != 0) {
        *status = 502;
        return -1;
    }
    return 0;
}

static int p_logs(struct v5web_app *app, const char *file, int n, struct lg_buf *out,
                  int *status)
{
    struct v5webd *d = app->ctx;
    char err[128];
    struct lg_buf tail;

    if (file == NULL || file[0] == '\0') {
        DIR *dir = opendir(d->up.log_dir);
        int first = 1;
        struct dirent *de;
        lg_buf_puts(out, "{\"schema\":\"v5.web.logs.v1\",\"files\":[");
        while (dir != NULL && (de = readdir(dir)) != NULL) {
            size_t len = strlen(de->d_name);
            if (len < 5 || strstr(de->d_name, "..") != NULL || strchr(de->d_name, '/') != NULL) {
                continue;
            }
            if (strstr(de->d_name, ".jsonl") == NULL && strstr(de->d_name, ".log") == NULL &&
                strstr(de->d_name, ".tsv") == NULL) {
                continue;
            }
            if (!first) {
                lg_buf_putc(out, ',');
            }
            first = 0;
            lg_buf_put_json_string(out, de->d_name);
        }
        if (dir != NULL) {
            (void)closedir(dir);
        }
        lg_buf_puts(out, "]}");
        return 0;
    }
    lg_buf_init(&tail);
    if (up_log_tail(d->up.log_dir, file, n, &tail, err, sizeof(err)) != 0) {
        lg_buf_free(&tail);
        *status = 404;
        lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"log\",\"message\":");
        lg_buf_put_json_string(out, err);
        lg_buf_puts(out, "}}");
        return -1;
    }
    lg_buf_puts(out, "{\"schema\":\"v5.web.logs.v1\",\"file\":");
    lg_buf_put_json_string(out, file);
    lg_buf_puts(out, ",\"lines\":");
    (void)lg_buf_puts(out, lg_buf_cstr(&tail));
    lg_buf_puts(out, "}");
    lg_buf_free(&tail);
    return 0;
}

static int p_incidents(struct v5web_app *app, int n, struct lg_buf *out)
{
    struct v5webd *d = app->ctx;
    struct lg_buf tail;
    char err[128];
    lg_buf_init(&tail);
    lg_buf_puts(out, "{\"schema\":\"v5.web.incidents.v1\",\"rows\":");
    if (up_incident_tail(d->up.incident_file, n, &tail, err, sizeof(err)) == 0) {
        (void)lg_buf_puts(out, lg_buf_cstr(&tail));
    } else {
        lg_buf_puts(out, "[]");
        lg_buf_puts(out, ",\"error\":");
        lg_buf_put_json_string(out, err);
    }
    lg_buf_puts(out, "}");
    lg_buf_free(&tail);
    return 0;
}

static int p_render(struct v5web_app *app, const char *body, const char *src,
                    struct lg_buf *out, int *status)
{
    struct v5webd *d = app->ctx;
    char perr[64];
    struct lg_json *root = lg_json_parse(body != NULL ? body : "", perr, sizeof(perr));
    long long generation = 0, client_ms = 0, age = -1;
    struct lg_buf state;
    char err[96];
    char line[256];

    (void)out;
    (void)src;
    if (root != NULL) {
        generation = lg_json_get_int(root, "generation", 0);
        client_ms = lg_json_get_int(root, "t_client_ms", 0);
        lg_json_free(root);
    }
    lg_buf_init(&state);
    (void)up_json_file(join_tmp(d->up.state_dir, "state.json"), &state, &age, err,
                       sizeof(err));
    lg_buf_free(&state);
    {
        /* At most one row per second across the whole box: a page repainting
         * once a second is the intended rate, and eight sessions must not turn
         * the ledger into a write amplifier (gui-plane.md: 60 rows/min). */
        static unsigned long long last_lag_ms;
        unsigned long long now = lg_now_ms();
        if (last_lag_ms != 0 && now - last_lag_ms < 1000) {
            *status = 204;
            return 0;
        }
        last_lag_ms = now;
        g_last_render_ms = now;
        snprintf(line, sizeof(line), "%llu\t%lld\t%lld\t%lld\t%s\t%s\n", now, generation,
                 client_ms, age, "web", "rendered");
        (void)up_lag_append(d->up.lag_file, line);
    }
    *status = 204;
    return 0;
}

/* ---- request cycle --------------------------------------------------- */

/* The two seams TLS needs. Everything above them is HTTP; nothing above them
 * knows whether the bytes crossed a socket or a session. */
static ssize_t client_read(struct client *c, char *buf, size_t cap)
{
    if (c->tls != NULL) {
        return v5tls_read(c->tls, buf, cap);   /* -2 means "would block" */
    }
    return read(c->fd, buf, cap);
}

static int client_write(struct client *c, const char *data, size_t len)
{
    if (c->tls != NULL) {
        return v5tls_write(c->tls, data, len, REQUEST_DEADLINE_MS) == (long)len ? 0 : -1;
    }
    return lg_write_all(c->fd, data, len);
}

static void close_client(struct client *c)
{
    if (c->parked) {
        /* The client left before the engine answered (ADR-0034). The job is
         * orphaned, not killed: a control mutation runs to completion so the
         * audit row lands and the document is either in force or reverted -
         * only the HTTP answer is lost. */
        for (int i = 0; i < V5WEB_CTL_JOBS; i++) {
            if (g_ctl_jobs[i].used && g_ctl_jobs[i].conn_slot >= 0 &&
                &g_job_clients[g_ctl_jobs[i].conn_slot] == c) {
                g_ctl_jobs[i].conn_slot = -1;
            }
        }
        c->parked = 0;
    }
    if (c->tls != NULL) {
        v5tls_free(c->tls);
        c->tls = NULL;
    }
    c->plain = 0;
    c->hs_done = 0;
    if (c->fd >= 0) {
        (void)close(c->fd);
        c->fd = -1;
    }
    free(c->buf);
    c->buf = NULL;
    c->len = 0;
    c->cap = 0;
    c->have_head = 0;
}

/* ---- the cleartext redirect (ADR-0029) ------------------------------- */

/* The only thing port 80 ever sends: a head, never a body. */
static size_t head_only(int status, char *out, size_t outsz)
{
    struct lg_buf b;
    size_t n;

    lg_buf_init(&b);
    v5web_head(&b, status, "text/plain", 0, 1, NULL, 0, 0);
    n = b.len <= outsz ? b.len : 0;
    if (n > 0) {
        memcpy(out, b.data, n);
    }
    lg_buf_free(&b);
    return n;
}

static void redirect_note(struct v5webd *d, int status)
{
    unsigned long long now = mono_ms();
    g_redir_count++;
    g_redir_window++;
    if (g_redir_log_ms == 0) {
        g_redir_log_ms = now;
    }
    if (now - g_redir_log_ms >= 60000) {
        char line[180];
        snprintf(line, sizeof(line),
                 "port %d: %llu answers in the last %llu s (last status %d)", d->http_port,
                 g_redir_window, (now - g_redir_log_ms) / 1000, status);
        logmsg(d, "info", line);
        g_redir_window = 0;
        g_redir_log_ms = now;
    }
}

static void handle_redirect(struct v5webd *d, struct client *c)
{
    struct v5web_req req;
    struct v5web_app app;
    char out[4096];
    size_t n = 0;
    int status = 400;

    if (c->head_end > 1024) {
        status = 431;
        n = head_only(status, out, sizeof(out));
    } else if (v5web_parse_request(c->buf, c->head_end, NULL, 0, &req) != 0) {
        status = req.status > 0 ? req.status : 400;
        n = head_only(status, out, sizeof(out));
    } else {
        memset(&app, 0, sizeof(app));
        app.hostname = d->hostname;
        app.peer = c->peer;
        app.tls = 0;
        app.tls_port = d->tls_port;
        n = v5web_redirect_answer(&app, &req, out, sizeof(out), &status);
    }
    if (n > 0) {
        (void)client_write(c, out, n);
    }
    redirect_note(d, status);
}

/* One request, one answer, then the socket closes: there is no keep-alive on a
 * port that exists to be left. */
static void on_readable_plain(struct v5webd *d, struct client *c)
{
    ssize_t n;
    int end;

    if (c->buf == NULL) {
        c->cap = 2048;
        c->buf = malloc(c->cap);
        if (c->buf == NULL) {
            close_client(c);
            return;
        }
        c->len = 0;
    }
    if (c->len >= c->cap - 1) {
        char out[1024];
        size_t k = head_only(431, out, sizeof(out));
        if (k > 0) {
            (void)client_write(c, out, k);
        }
        redirect_note(d, 431);
        close_client(c);
        return;
    }
    n = read(c->fd, c->buf + c->len, c->cap - 1 - c->len);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            c->last_ms = mono_ms();
            return;
        }
        close_client(c);
        return;
    }
    if (n == 0) {
        close_client(c);
        return;
    }
    c->len += (size_t)n;
    c->buf[c->len] = '\0';
    c->last_ms = mono_ms();
    end = read_head_end(c->buf, c->len);
    if (end == 0) {
        if (c->len > 1024) {
            char out[1024];
            size_t k = head_only(431, out, sizeof(out));
            if (k > 0) {
                (void)client_write(c, out, k);
            }
            redirect_note(d, 431);
            close_client(c);
        }
        return;
    }
    c->head_end = (size_t)end;
    handle_redirect(d, c);
    close_client(c);
}

static int handle_one(struct v5webd *d, struct client *c)
{
    struct v5web_req req;
    struct v5web_app app;
    struct lg_buf out;
    struct v5web_result res;
    int rc;

    memset(&app, 0, sizeof(app));
    memset(&res, 0, sizeof(res));
    rc = v5web_parse_request(c->buf, c->head_end, c->buf + c->head_end, c->len - c->head_end,
                             &req);
    app.www = d->www;
    app.hostname = d->hostname;
    app.peer = c->peer;
    app.tls = c->tls != NULL ? 1 : 0;
    app.auth = &d->auth;
    app.now_ms = lg_now_ms();
    app.keep_alive = 1;
    app.src.snapshot = p_snapshot;
    app.src.facts = p_facts;
    app.src.doc = p_doc;
    app.src.net = p_net;
    app.src.dhcp = p_dhcp;
    app.src.traffic = p_traffic;
    app.src.forwards = p_forwards;
    app.src.forwards_write = p_forwards_write;
    app.src.ssh_keys = p_ssh_keys;
    app.src.ssh_keys_write = p_ssh_keys_write;
    app.src.config = p_config;
    app.src.config_write = p_config_write;
    app.src.services = p_services;
    app.src.service_action = p_action;
    app.src.logs = p_logs;
    app.src.incidents = p_incidents;
    app.src.render = p_render;
    app.src.cred_store = p_cred_store;
    app.src.control_list = p_control_list;
    app.src.control_get = p_control_get;
    app.src.control_post = p_control_post;
    app.src.control_reset = p_control_reset;
    app.src.control_confirm = p_control_confirm;
    app.src.system_reboot = p_reboot;
    app.src.sms_list = p_sms_list;
    app.src.sms_send = p_sms_send;
    app.src.sms_delete = p_sms_delete;
    app.ctx = d;
    if (rc == 0 &&
        (strcmp(req.path, "/api/v1/session") == 0 ||
         strcmp(req.path, "/api/v1/password") == 0)) {
        /* An offline --reset-password must take effect at the next attempt, not
         * at the next restart. One stat, and only on the two auth routes. */
        cred_refresh(d);
    }
    if (rc == 0) {
        if (has_connection_close(&req) || c->requests >= V5WEB_REQ_PER_CONN) {
            app.keep_alive = 0;
        }
        if (strcmp(req.method, "HEAD") == 0) {
            /* A HEAD answer carries the head and no body; the core builds the body,
             * so the length must stay honest: handled below by dropping the payload. */
        }
    }
    if (rc != 0 && d->verbose) {
        char dbg[256];
        snprintf(dbg, sizeof(dbg), "parse failed: status=%d reason=%s head_len=%zu len=%zu",
                 req.status, req.reason, c->head_end, c->len);
        logmsg(d, "warn", dbg);
        if (write(2, c->buf, c->len < 400 ? c->len : 400) < 0) {
            /* ignore */
        }
    }
    lg_buf_init(&out);
    d->cur_client = c; /* the control callbacks park the asking connection */
    (void)v5web_handle(&app, &req, &out, &res);
    d->cur_client = NULL;
    if (c->parked) {
        /* ADR-0034: a forked engine owns this request's answer. Keep the
         * connection and its request state exactly as they are; the loop
         * writes the answer when the job's pipe closes. */
        c->keep_after = app.keep_alive;
        c->last_ms = mono_ms();
        lg_buf_free(&out);
        return 1;
    }
    if (res.kind == 1) {
        lg_buf_free(&out);
        lg_buf_init(&out);
        (void)serve_static(&app, &req, &res, &out);
    }
    if (out.len > 0) {
        if (client_write(c, out.data, out.len) != 0) {
            app.keep_alive = 0;
        }
    }
    lg_buf_free(&out);
    c->requests++;
    c->len = 0;
    c->have_head = 0;
    c->head_end = 0;
    c->total = 0;
    c->last_ms = mono_ms();
    return app.keep_alive;
}

static void on_readable(struct v5webd *d, struct client *c)
{
    ssize_t n;
    size_t cap;

    if (c->parked) {
        /* The engine owns the answer (ADR-0034); bytes that arrive now wait
         * in the socket buffer until the request cycle restarts. The loop
         * stops polling this fd for input while parked. */
        c->last_ms = mono_ms();
        return;
    }
    if (c->plain) {
        on_readable_plain(d, c);
        return;
    }
    if (c->tls != NULL && !c->hs_done) {
        int hs = v5tls_handshake(c->tls);
        if (hs == 0) {
            c->last_ms = mono_ms();
            return;   /* wants more bytes; the deadline above reaps a silent peer */
        }
        if (hs < 0) {
            close_client(c);
            return;
        }
        c->hs_done = 1;
        c->last_ms = mono_ms();
        /* Fall through: OpenSSL may already hold the request that rode in on
         * the last handshake flight, and POLLIN will not fire again for it. */
    }
    if (!c->have_head) {
        cap = V5WEB_HEAD_MAX;
    } else {
        cap = c->head_end + V5WEB_BODY_MAX + 1;
    }
    if (c->buf == NULL) {
        c->cap = V5WEB_HEAD_MAX + V5WEB_BODY_MAX + 2;
        c->buf = malloc(c->cap);
        if (c->buf == NULL) {
            close_client(c);
            return;
        }
        c->len = 0;
    }
    if (c->len >= c->cap - 1) {
        close_client(c);
        return;
    }
    n = client_read(c, c->buf + c->len, c->cap - 1 - c->len);
    if (n == -2) {
        c->last_ms = mono_ms();
        return;   /* TLS wants another readable event; nothing is lost */
    }
    if (n <= 0) {
        close_client(c);
        return;
    }
    c->len += (size_t)n;
    c->buf[c->len] = '\0';
    c->last_ms = mono_ms();

    if (!c->have_head) {
        int end = read_head_end(c->buf, c->len);
        long cl;
        if (end == 0) {
            if (c->len >= V5WEB_HEAD_MAX) {
                close_client(c);
            }
            return;
        }
        c->head_end = (size_t)end;
        cl = parse_content_length(c->buf, c->head_end);
        if (cl < 0 || cl > V5WEB_BODY_MAX) {
            close_client(c);
            return;
        }
        c->total = c->head_end + (size_t)cl;
        c->have_head = 1;
        if (cap != c->head_end + V5WEB_BODY_MAX + 1) {
            /* The first allocation is already the maximum; nothing to grow. */
        }
    }
    if (c->len >= c->total) {
        if (handle_one(d, c) == 0) {
            close_client(c);
        }
    }
}

/* ---- listeners ------------------------------------------------------- */

static int listen_tcp(const char *spec, char *bound, size_t boundsz, char *err, size_t errsz)
{
    char host[V5WEB_LISTEN_MAX] = "";
    char port[16] = "80";
    char *colon;
    struct addrinfo hints, *res = NULL, *rp;
    int fd = -1;

    snprintf(host, sizeof(host), "%s", spec != NULL ? spec : "");
    colon = strrchr(host, ':');
    if (colon == NULL) {
        snprintf(err, errsz, "listen spec must be ADDR:PORT");
        return -1;
    }
    *colon = '\0';
    snprintf(port, sizeof(port), "%s", colon + 1);
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
    if (getaddrinfo(host[0] != '\0' ? host : NULL, port, &hints, &res) != 0) {
        snprintf(err, errsz, "cannot resolve %s:%s", host, port);
        return -1;
    }
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype | SOCK_CLOEXEC, rp->ai_protocol);
        if (fd < 0) {
            continue;
        }
        {
            int one = 1;
            (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            if (rp->ai_family == AF_INET6) {
                int off = 0;
                (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
            }
        }
        if (bind(fd, rp->ai_addr, rp->ai_addrlen) == 0 && listen(fd, 32) == 0) {
            break;
        }
        (void)close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, errsz, "cannot bind %s", spec);
        return -1;
    }
    {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof(ss);
        char name[64] = "?";
        if (getsockname(fd, (struct sockaddr *)&ss, &sl) == 0) {
            if (ss.ss_family == AF_INET) {
                struct sockaddr_in *in = (struct sockaddr_in *)&ss;
                (void)inet_ntop(AF_INET, &in->sin_addr, name, sizeof(name));
                snprintf(bound, boundsz, "%s:%u", name, (unsigned)ntohs(in->sin_port));
            } else if (ss.ss_family == AF_INET6) {
                struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&ss;
                (void)inet_ntop(AF_INET6, &in6->sin6_addr, name, sizeof(name));
                snprintf(bound, boundsz, "[%s]:%u", name, (unsigned)ntohs(in6->sin6_port));
            }
        }
    }
    return fd;
}

/* The port a bound spec names ("1.2.3.4:443", "[::]:8443"). */
static int port_of(const char *bound)
{
    const char *colon = strrchr(bound, ':');
    return colon != NULL ? atoi(colon + 1) : 0;
}

static int accept_client(struct v5webd *d, int lfd, struct client *clients, int plain)
{
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    int fd = accept(lfd, (struct sockaddr *)&ss, &sl);
    char peer[64] = "-";

    if (fd < 0) {
        return 0;
    }
    for (int i = 0; i < V5WEB_MAX_CONN; i++) {
        if (clients[i].fd < 0) {
            if (ss.ss_family == AF_INET) {
                (void)inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, peer,
                                sizeof(peer));
            } else if (ss.ss_family == AF_INET6) {
                (void)inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&ss)->sin6_addr, peer,
                                sizeof(peer));
            }
            (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            memset(&clients[i], 0, sizeof(clients[i]));
            clients[i].fd = fd;
            clients[i].last_ms = mono_ms();
            clients[i].tls = NULL;
            clients[i].plain = plain;
            clients[i].hs_done = 0;
            snprintf(clients[i].peer, sizeof(clients[i].peer), "%s", peer);
            if (plain) {
                return 1;   /* cleartext redirect: no session, no bytes to hold */
            }
            if (d->serve_cleartext) {
                /* ADR-0039: the serving listener is cleartext, so the first
                 * byte on this fd is already HTTP. No context, no handshake,
                 * and the request path below needs neither. */
                clients[i].hs_done = 1;
                return 1;
            }
            if (d->tls_on) {
                clients[i].tls = v5tls_session(&d->tls, fd);
                if (clients[i].tls == NULL) {
                    logmsg(d, "warn", "no TLS session for a new connection; dropped");
                    (void)close(fd);
                    clients[i].fd = -1;
                    return 0;
                }
            } else {
                /* The listener only opens with a context; a slot without one
                 * would be a cleartext hole, so it is closed, not served. */
                logmsg(d, "warn", "connection on a listener with no TLS context; dropped");
                (void)close(fd);
                clients[i].fd = -1;
                return 0;
            }
            return 1;
        }
    }
    (void)close(fd);
    return 0;
}

static void accept_control(struct v5webd *d, int lfd)
{
    char line[256];
    char reply[1024];
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) {
        return;
    }
    if (lg_recv_line(fd, line, sizeof(line), 800) != 0) {
        (void)close(fd);
        return;
    }
    if (strcmp(line, "PING") == 0) {
        snprintf(reply, sizeof(reply), "OK\n");
    } else if (strcmp(line, "STATUS") == 0) {
        snprintf(reply, sizeof(reply),
                 "OK {\"schema\":\"v5.webd.status.v1\",\"version\":\"%s\",\"state\":\"%s\","
                 "\"listen\":\"%s\",\"provisioned\":%s,\"sessions\":%d,\"auth_failures\":%llu,"
                 "\"stale_ms\":%lld,\"tls\":%s,\"tls_fingerprint\":\"%s\","
                 "\"transport\":\"%s\"}\n",
                 V5WEB_VERSION, g_state_word, d->bound, g_provisioned ? "true" : "false",
                 v5web_session_count(&d->auth), d->auth.failures, d->stale_ms,
                 d->tls_on ? "true" : "false", d->tls_on ? d->tls.fp : "-",
                 !g_listening ? "none" : (d->tls_on ? "https" : "http"));
    } else if (strncmp(line, "CONFIRM ", 8) == 0) {
        /* The owner's verb, over SSH (ADR-0055): OK means the record is
         * renamed; the row follows from a job, like every row. */
        const struct ctl_domain *dom = ctl_find(line + 8);
        char terr[128];
        int rc;

        if (dom == NULL || dom->trial_half == NULL) {
            snprintf(reply, sizeof(reply), "ERR domain\n");
        } else if ((rc = trial_keep(d, dom, terr, sizeof(terr))) == 0) {
            snprintf(reply, sizeof(reply), "OK\n");
        } else if (rc == 1) {
            snprintf(reply, sizeof(reply), "ERR no trial\n");
        } else {
            snprintf(reply, sizeof(reply), "ERR %.100s\n", terr);
        }
    } else if (strcmp(line, "QUIT") == 0) {
        snprintf(reply, sizeof(reply), "BYE\n");
    } else {
        snprintf(reply, sizeof(reply), "ERR command\n");
    }
    (void)lg_write_all(fd, reply, strlen(reply));
    (void)close(fd);
}

/* ---- the credential -------------------------------------------------- */

static void ensure_parent_dir(const char *path)
{
    char dir[256];
    const char *slash = strrchr(path, '/');
    size_t n;

    if (slash == NULL || slash == path) {
        return;
    }
    n = (size_t)(slash - path);
    if (n >= sizeof(dir)) {
        return;
    }
    memcpy(dir, path, n);
    dir[n] = '\0';
    (void)lg_mkdir_p(dir, 0700);
}

/* Write the image default as a fresh record. must_change=1, always: the default
 * is a handover credential and the first sign-in has to replace it. */
static int write_default_credential(const struct v5webd *d, int overwrite, char *err,
                                    size_t errsz)
{
    char dflt[64];
    unsigned char salt[V5CRED_SALT_BYTES];
    struct v5cred rec;
    struct lg_buf body;
    int rc = -1;

    if (!overwrite && access(d->cred_path, F_OK) == 0) {
        snprintf(err, errsz, "refusing to overwrite %.120s", d->cred_path);
        return -1;
    }
    v5cred_default_pass(dflt, sizeof(dflt));
    if (v5web_random_bytes(salt, sizeof(salt)) != 0) {
        snprintf(err, errsz, "no entropy for a salt");
        return -1;
    }
    if (v5cred_make(&rec, dflt, strlen(dflt), 1, salt, lg_now_ms()) != 0) {
        snprintf(err, errsz, "could not build the credential");
        return -1;
    }
    lg_buf_init(&body);
    if (v5cred_format(&rec, &body) != 0) {
        lg_buf_free(&body);
        snprintf(err, errsz, "could not serialize the credential");
        return -1;
    }
    ensure_parent_dir(d->cred_path);
    if (lg_atomic_write_path_mode(d->cred_path, lg_buf_cstr(&body), body.len, 0600) != 0) {
        snprintf(err, errsz, "cannot write %.120s: %s", d->cred_path, strerror(errno));
    } else {
        rc = 0;
    }
    lg_buf_free(&body);
    memset(dflt, 0, sizeof(dflt));
    return rc;
}

static void remember_cred_stat(struct v5webd *d)
{
    struct stat st;
    if (stat(d->cred_path, &st) == 0) {
        d->cred_sec = (long long)st.st_mtim.tv_sec;
        d->cred_nsec = (long long)st.st_mtim.tv_nsec;
        d->cred_size = (long long)st.st_size;
    }
}

/* The credential is the GUI's whole authorisation state, so an offline change
 * (an operator's --reset-password over SSH) must take effect without a signal.
 * One stat per login attempt, and a reload only when the file really moved. */
static void cred_refresh(struct v5webd *d)
{
    struct stat st;
    char err[160];

    if (stat(d->cred_path, &st) != 0) {
        if (d->auth.provisioned) {
            v5web_auth_init(&d->auth);
            g_provisioned = 0;
            snprintf(g_state_word, sizeof(g_state_word), "unprovisioned");
            logmsg(d, "warn", "the credential vanished; login is closed until it returns");
            publish(d);
        }
        return;
    }
    if ((long long)st.st_mtim.tv_sec == d->cred_sec &&
        (long long)st.st_mtim.tv_nsec == d->cred_nsec &&
        (long long)st.st_size == d->cred_size) {
        return;
    }
    if (v5web_cred_load(d->cred_path, &d->auth, err, sizeof(err)) == 0) {
        remember_cred_stat(d);
        v5web_sessions_drop_all(&d->auth);
        g_provisioned = 1;
        snprintf(g_state_word, sizeof(g_state_word), "listening");
        logmsg(d, "info", "credential changed on disk; sessions dropped");
    } else {
        g_provisioned = 0;
        snprintf(g_state_word, sizeof(g_state_word), "unprovisioned");
        logmsg(d, "warn", err);
    }
    publish(d);
}

static int p_cred_store(struct v5web_app *app, const char *text, size_t len, int *status)
{
    struct v5webd *d = app->ctx;
    char err[320];

    ensure_parent_dir(d->cred_path);
    if (lg_atomic_write_path_mode(d->cred_path, text, len, 0600) != 0) {
        snprintf(err, sizeof(err), "cannot write %.120s: %s", d->cred_path, strerror(errno));
        logmsg(d, "error", err);
        *status = 500;
        return -1;
    }
    remember_cred_stat(d);
    logmsg(d, "info", "password replaced; the image default no longer signs in");
    *status = 200;
    return 0;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "  --listen ADDR:PORT   serving listener (default 0.0.0.0:80, or :443 with --tls on)\n"
            "  --tls on|off         serve TLS with the box's own certificate; off (the\n"
            "                       default) serves the GUI in cleartext on the LAN (ADR-0039)\n"
            "  --http-port PORT     with --tls on, the cleartext port that answers one 308\n"
            "                       (default 80); meaningless without it\n"
            "  --www DIR            static bundle (default /usr/share/v5web)\n"
            "  --release PATH       firmware release identity (default /etc/v5-release)\n"
            "  --passwd PATH        credential record (default /data/v5/secrets/gui.passwd)\n"
            "  --cert PATH          certificate (default /data/v5/secrets/gui.crt)\n"
            "  --key PATH           private key (default /data/v5/secrets/gui.key)\n"
            "  --san NAME           DNS name or IP the certificate must cover (repeatable)\n"
            "  --regen-cert         mint a new certificate and key before serving\n"
            "  --state-dir DIR      state.json/health.json (default /run/v5)\n"
            "  --state-socket PATH  v5state socket (default /run/v5/state.sock)\n"
            "  --super-socket PATH  supervisor socket (default /run/v5/super.sock)\n"
            "  --netd-socket PATH   v5netd socket (default /run/v5netd.sock)\n"
            "  --socket PATH        unix control socket (default /run/v5/webd.sock)\n"
            "  --log-dir DIR        logs and lag ledger (default /data/v5/logs)\n"
            "  --config PATH        user document (default /data/v5/cfg/v5.json)\n"
            "  --defaults PATH      image defaults (default /etc/v5/cfg/v5.default.json)\n"
            "  --schema PATH        declared schema (default /etc/v5/cfg/v5.schema.json)\n"
            "  --uplink-conf PATH   plugin config (default /data/v5/etc/uplink.conf)\n"
            "  --uplink-env PATH    the link document's rendered login file"
            " (default /data/v5/etc/uplink.env)\n"
            "  --plugins-dir DIR    plugin directory (default /data/v5/plugins)\n"
            "  --uplink-doc PATH    the link document (default /data/v5/etc/uplink.json)\n"
            "  --uplink-secrets DIR the root of the link's secret files (default /data/v5/secrets)\n"
            "  --uplink-run-dir DIR the link's runtime files (default /run/v5/uplink.d)\n"
            "  --uplink-tool PATH   the link document's owner (default /usr/sbin/v5uplink)\n"
            "  --s36wan PATH        the boot script's address path (default /etc/rc.d/S36wan)\n"
            "  --trial-window-ms N  how long a trial holds for the operator's confirm\n"
            "                       (default 60000)\n"
            "  --uplink-wait-ms N   how long an apply waits for the runner's word (default 20000)\n"
            "  --lease-file PATH    dnsmasq leases (default /data/v5/dnsmasq.leases)\n"
            "  --portmap PATH       forwards overlay (default /data/v5/etc/portmap.json)\n"
            "  --v5nft PATH         judge/apply the overlay (default /usr/sbin/v5nft)\n"
            "  --dhcp-model PATH    DHCP model (default /etc/v5/net/dhcp.json)\n"
            "  --dhcp-user PATH     operator's DHCP document (default /data/v5/etc/dhcp.json)\n"
            "  --qos-model PATH     shaping document (default /etc/v5/net/qos.json)\n"
            "  --qos-user PATH      operator's shaping document (default /data/v5/etc/qos.json)\n"
            "  --qos-state PATH     the daemon's per-device answer (default /run/v5/qos.json)\n"
            "  --wifi-user PATH     operator's WiFi document (default /data/v5/etc/wifi.json)\n"
            "  --wifi-env PATH      rendered wifi.env (default /data/v5/etc/wifi.env)\n"
            "  --wifi-psk PATH      main passphrase file (default /data/v5/secrets/wifi_psk)\n"
            "  --wifi-guest-psk PATH  guest passphrase file (default /data/v5/secrets/wifi_guest_psk)\n"
            "  --control-audit PATH control ledger (default /data/v5/logs/control.tsv)\n"
            "  --v5dhcp PATH        DHCP renderer (default /usr/sbin/v5dhcp)\n"
            "  --v5qos PATH         shaping owner (default /usr/sbin/v5qos)\n"
            "  --v5wifid PATH       nl80211 tool (default /usr/sbin/v5wifid)\n"
            "  --wifi-script PATH   AP re-render + restart (default /usr/sbin/v5wifi-apply.sh)\n"
            "  --wan-policy PATH    egress-mode document (default /data/v5/etc/wan.policy)\n"
            "  --wan-script PATH    egress applier (default /usr/sbin/v5wan-apply.sh)\n"
            "  --usb-conf PATH      Type-C USB LAN switch (default /data/v5/etc/usb.conf)\n"
            "  --usb-script PATH    Type-C USB applier (default /usr/sbin/v5usb-apply.sh)\n"
            "  --ssh-keys PATH      operator authorized_keys (default /data/v5/etc/authorized_keys)\n"
            "  --ssh-stager PATH    stage the keys into dropbear (default /usr/sbin/v5ssh-keys)\n"
            "  --v5netd PATH        egress document checker (default /usr/sbin/v5netd)\n"
            "  --modem-user PATH    cellular document (default /data/v5/etc/modem.json)\n"
            "  --v5modemd PATH      cellular document owner (default /usr/sbin/v5modemd)\n"
            "  --modem-user PATH    cellular document (default /data/v5/etc/modem.json)\n"
            "  --v5modemd PATH      cellular document owner (default /usr/sbin/v5modemd)\n"
            "  --dhcp-out PATH      rendered dnsmasq config (default /data/v5/dnsmasq.conf)\n"
            "  --dhcp-pid PATH      dnsmasq pid file (default /data/v5/run/dnsmasq.pid)\n"
            "  --stale-ms N         staleness threshold (default 3000)\n"
            "  --provision          write the image default (refuses an existing record) and exit\n"
            "  --reset-password     rewrite the record with the image default and exit\n"
            "  --verbose --version\n",
            argv0);
}

int main(int argc, char **argv)
{
    struct v5webd d;
    int lfd = -1, hfd = -1, ufd = -1;
    int init_tok = 0;
    int regen_cert = 0;
    /* ADR-0039: the transport is a mode, not a port number. `--listen` keeps its
     * meaning (where the serving listener binds); its default follows the mode. */
    int tls_want = 0;
    int listen_set = 0;
    int http_port_set = 0;
    struct client clients[V5WEB_MAX_CONN];
    unsigned long long next_publish = 0;
    char err[160];

    memset(&d, 0, sizeof(d));
    memset(clients, 0, sizeof(clients));
    for (int i = 0; i < V5WEB_MAX_CONN; i++) {
        clients[i].fd = -1;
    }
    d.up.state_dir = "/run/v5";
    d.up.state_socket = "/run/v5/state.sock";
    d.up.super_socket = "/run/v5/super.sock";
    d.up.netd_socket = "/run/v5netd.sock";
    d.up.stats_socket = "/run/v5/stats.sock";
    d.up.log_dir = "/data/v5/logs";
    d.up.config_file = "/data/v5/cfg/v5.json";
    d.up.config_default = "/etc/v5/cfg/v5.default.json";
    d.up.config_schema = "/etc/v5/cfg/v5.schema.json";
    d.up.uplink_env = "/data/v5/etc/uplink.env";
    d.up.uplink_dir = "/data/v5/plugins";
    d.up.uplink_state = "/run/v5/uplink.d/wan.state";
    d.up.uplink_plan = "/run/v5/uplink.d/wan.plan.json";
    d.up.lease_file = "/data/v5/dnsmasq.leases";
    d.up.portmap = "/data/v5/etc/portmap.json";
    snprintf(d.v5nft, sizeof(d.v5nft), "%s", "/usr/sbin/v5nft");
    d.up.incident_file = "/data/v5/logs/incidents.tsv";
    d.up.dhcp_model = "/etc/v5/net/dhcp.json";
    d.up.lag_file = "/data/v5/logs/lag_audit.tsv";
    d.up.dhcp_user = "/data/v5/etc/dhcp.json";
    d.up.wifi_user = "/data/v5/etc/wifi.json";
    d.up.qos_model = "/etc/v5/net/qos.json";
    d.up.qos_user = "/data/v5/etc/qos.json";
    d.up.qos_state = "/run/v5/qos.json";
    d.up.wifi_env = "/data/v5/etc/wifi.env";
    d.up.wan_policy = "/data/v5/etc/wan.policy";
    d.up.modem_user = "/data/v5/etc/modem.json";
    d.up.usb_conf = "/data/v5/etc/usb.conf";
    snprintf(d.ssh_keys, sizeof(d.ssh_keys), "%s", "/data/v5/etc/authorized_keys");
    snprintf(d.ssh_stager, sizeof(d.ssh_stager), "%s", "/usr/sbin/v5ssh-keys");
    d.up.control_audit = "/data/v5/logs/control.tsv";
    snprintf(d.v5dhcp, sizeof(d.v5dhcp), "%s", "/usr/sbin/v5dhcp");
    snprintf(d.v5qos, sizeof(d.v5qos), "%s", "/usr/sbin/v5qos");
    snprintf(d.v5wifid, sizeof(d.v5wifid), "%s", "/usr/sbin/v5wifid");
    snprintf(d.wifi_script, sizeof(d.wifi_script), "%s", "/usr/sbin/v5wifi-apply.sh");
    snprintf(d.v5netd, sizeof(d.v5netd), "%s", "/usr/sbin/v5netd");
    snprintf(d.wan_script, sizeof(d.wan_script), "%s", "/usr/sbin/v5wan-apply.sh");
    snprintf(d.usb_script, sizeof(d.usb_script), "%s", "/usr/sbin/v5usb-apply.sh");
    snprintf(d.v5modemd, sizeof(d.v5modemd), "%s", "/usr/sbin/v5modemd");
    snprintf(d.v5modemd, sizeof(d.v5modemd), "%s", "/usr/sbin/v5modemd");
    d.up.uplink_doc = "/data/v5/etc/uplink.json";
    d.up.uplink_secrets = "/data/v5/secrets";
    snprintf(d.uplink_run_dir, sizeof(d.uplink_run_dir), "%s", "/run/v5/uplink.d");
    snprintf(d.uplink_state_path, sizeof(d.uplink_state_path), "%s/wan.state", d.uplink_run_dir);
    snprintf(d.uplink_plan_path, sizeof(d.uplink_plan_path), "%s/wan.plan.json", d.uplink_run_dir);
    d.up.uplink_state = d.uplink_state_path;
    d.up.uplink_plan = d.uplink_plan_path;
    snprintf(d.uplink_tool, sizeof(d.uplink_tool), "%s", "/usr/sbin/v5uplink");
    snprintf(d.s36wan, sizeof(d.s36wan), "%s", "/etc/rc.d/S36wan");
    d.trial_window_ms = CTL_TRIAL_WINDOW_MS;
    d.uplink_wait_ms = UPLINK_WAIT_MAX_MS;
    snprintf(d.dhcp_out, sizeof(d.dhcp_out), "%s", "/data/v5/dnsmasq.conf");
    snprintf(d.dhcp_pid, sizeof(d.dhcp_pid), "%s", "/data/v5/run/dnsmasq.pid");
    snprintf(d.wifi_psk, sizeof(d.wifi_psk), "%s", "/data/v5/secrets/wifi_psk");
    snprintf(d.wifi_guest_psk, sizeof(d.wifi_guest_psk), "%s", "/data/v5/secrets/wifi_guest_psk");
    snprintf(d.cred_path, sizeof(d.cred_path), "%s", "/data/v5/secrets/gui.passwd");
    snprintf(d.cert_path, sizeof(d.cert_path), "%s", "/data/v5/secrets/gui.crt");
    snprintf(d.key_path, sizeof(d.key_path), "%s", "/data/v5/secrets/gui.key");
    snprintf(d.listen_spec, sizeof(d.listen_spec), "%s", "0.0.0.0:443");
    snprintf(d.http_spec, sizeof(d.http_spec), "%s", "0.0.0.0:80");
    snprintf(d.www, sizeof(d.www), "%s", "/usr/share/v5web");
    snprintf(d.release_path, sizeof(d.release_path), "%s", "/etc/v5-release");
    snprintf(d.socket_path, sizeof(d.socket_path), "%s", "/run/v5/webd.sock");
    snprintf(d.serve_touch, sizeof(d.serve_touch), "%s", "/run/v5/web.serve");
    snprintf(d.log_socket, sizeof(d.log_socket), "%s", "/run/v5/log.sock");
    snprintf(d.manifest_dir, sizeof(d.manifest_dir), "%s", "/etc/v5/services");
    snprintf(d.hostname, sizeof(d.hostname), "%s", "v5-gateway");
    d.stale_ms = V5WEB_STALE_MS;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--listen") == 0 && i + 1 < argc) {
            snprintf(d.listen_spec, sizeof(d.listen_spec), "%s", argv[++i]);
            listen_set = 1;
        } else if (strcmp(a, "--tls") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "on") == 0 || strcmp(v, "1") == 0) {
                tls_want = 1;
            } else if (strcmp(v, "off") == 0 || strcmp(v, "0") == 0) {
                tls_want = 0;
            } else {
                fprintf(stderr, "v5webd: --tls needs on or off\n");
                return 2;
            }
        } else if (strcmp(a, "--http-port") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "off") == 0 || strcmp(v, "0") == 0) {
                d.http_spec[0] = '\0';
            } else {
                char *endp = NULL;
                long port = strtol(v, &endp, 10);
                if (endp == v || *endp != '\0' || port < 1 || port > 65535) {
                    fprintf(stderr, "v5webd: --http-port needs 1..65535 or off\n");
                    return 2;
                }
                snprintf(d.http_spec, sizeof(d.http_spec), "0.0.0.0:%ld", port);
                http_port_set = 1;
            }
        } else if (strcmp(a, "--www") == 0 && i + 1 < argc) {
            snprintf(d.www, sizeof(d.www), "%s", argv[++i]);
        } else if (strcmp(a, "--release") == 0 && i + 1 < argc) {
            snprintf(d.release_path, sizeof(d.release_path), "%s", argv[++i]);
        } else if (strcmp(a, "--passwd") == 0 && i + 1 < argc) {
            snprintf(d.cred_path, sizeof(d.cred_path), "%s", argv[++i]);
        } else if (strcmp(a, "--cert") == 0 && i + 1 < argc) {
            snprintf(d.cert_path, sizeof(d.cert_path), "%s", argv[++i]);
        } else if (strcmp(a, "--key") == 0 && i + 1 < argc) {
            snprintf(d.key_path, sizeof(d.key_path), "%s", argv[++i]);
        } else if (strcmp(a, "--san") == 0 && i + 1 < argc) {
            if (d.nsans >= V5TLS_NAMES) {
                fprintf(stderr, "v5webd: at most %d --san names\n", V5TLS_NAMES);
                return 2;
            }
            d.sans[d.nsans++] = argv[++i];
        } else if (strcmp(a, "--regen-cert") == 0) {
            regen_cert = 1;
        } else if (strcmp(a, "--state-dir") == 0 && i + 1 < argc) {
            d.up.state_dir = argv[++i];
        } else if (strcmp(a, "--state-socket") == 0 && i + 1 < argc) {
            d.up.state_socket = argv[++i];
        } else if (strcmp(a, "--log-socket") == 0 && i + 1 < argc) {
            snprintf(d.log_socket, sizeof(d.log_socket), "%s", argv[++i]);
        } else if (strcmp(a, "--super-socket") == 0 && i + 1 < argc) {
            d.up.super_socket = argv[++i];
        } else if (strcmp(a, "--netd-socket") == 0 && i + 1 < argc) {
            d.up.netd_socket = argv[++i];
        } else if (strcmp(a, "--stats-socket") == 0 && i + 1 < argc) {
            d.up.stats_socket = argv[++i];
        } else if (strcmp(a, "--socket") == 0 && i + 1 < argc) {
            snprintf(d.socket_path, sizeof(d.socket_path), "%s", argv[++i]);
        } else if (strcmp(a, "--serve-touch") == 0 && i + 1 < argc) {
            snprintf(d.serve_touch, sizeof(d.serve_touch), "%s", argv[++i]);
        } else if (strcmp(a, "--log-dir") == 0 && i + 1 < argc) {
            d.up.log_dir = argv[++i];
            d.up.incident_file = NULL;
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            d.up.config_file = argv[++i];
        } else if (strcmp(a, "--defaults") == 0 && i + 1 < argc) {
            d.up.config_default = argv[++i];
        } else if (strcmp(a, "--schema") == 0 && i + 1 < argc) {
            d.up.config_schema = argv[++i];
        } else if (strcmp(a, "--uplink-conf") == 0 && i + 1 < argc) {
            (void)argv[++i];       /* retired: accepted, never read */
        } else if (strcmp(a, "--uplink-env") == 0 && i + 1 < argc) {
            d.up.uplink_env = argv[++i];
        } else if (strcmp(a, "--plugins-dir") == 0 && i + 1 < argc) {
            d.up.uplink_dir = argv[++i];
        } else if (strcmp(a, "--uplink-doc") == 0 && i + 1 < argc) {
            d.up.uplink_doc = argv[++i];
        } else if (strcmp(a, "--uplink-secrets") == 0 && i + 1 < argc) {
            d.up.uplink_secrets = argv[++i];
        } else if (strcmp(a, "--uplink-run-dir") == 0 && i + 1 < argc) {
            snprintf(d.uplink_run_dir, sizeof(d.uplink_run_dir), "%s", argv[++i]);
            snprintf(d.uplink_state_path, sizeof(d.uplink_state_path), "%s/wan.state",
                     d.uplink_run_dir);
            snprintf(d.uplink_plan_path, sizeof(d.uplink_plan_path), "%s/wan.plan.json",
                     d.uplink_run_dir);
        } else if (strcmp(a, "--uplink-tool") == 0 && i + 1 < argc) {
            snprintf(d.uplink_tool, sizeof(d.uplink_tool), "%s", argv[++i]);
        } else if (strcmp(a, "--s36wan") == 0 && i + 1 < argc) {
            snprintf(d.s36wan, sizeof(d.s36wan), "%s", argv[++i]);
        } else if (strcmp(a, "--trial-window-ms") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);

            d.trial_window_ms = (v >= 100 && v <= 3600000) ? (int)v : CTL_TRIAL_WINDOW_MS;
        } else if (strcmp(a, "--uplink-wait-ms") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);

            d.uplink_wait_ms = (v >= 100 && v <= UPLINK_WAIT_MAX_MS) ? (int)v : UPLINK_WAIT_MAX_MS;
        } else if (strcmp(a, "--lease-file") == 0 && i + 1 < argc) {
            d.up.lease_file = argv[++i];
        } else if (strcmp(a, "--portmap") == 0 && i + 1 < argc) {
            d.up.portmap = argv[++i];
        } else if (strcmp(a, "--v5nft") == 0 && i + 1 < argc) {
            snprintf(d.v5nft, sizeof(d.v5nft), "%s", argv[++i]);
        } else if (strcmp(a, "--dhcp-model") == 0 && i + 1 < argc) {
            d.up.dhcp_model = argv[++i];
        } else if (strcmp(a, "--dhcp-user") == 0 && i + 1 < argc) {
            d.up.dhcp_user = argv[++i];
        } else if (strcmp(a, "--qos-model") == 0 && i + 1 < argc) {
            d.up.qos_model = argv[++i];
        } else if (strcmp(a, "--qos-user") == 0 && i + 1 < argc) {
            d.up.qos_user = argv[++i];
        } else if (strcmp(a, "--qos-state") == 0 && i + 1 < argc) {
            d.up.qos_state = argv[++i];
        } else if (strcmp(a, "--wifi-user") == 0 && i + 1 < argc) {
            d.up.wifi_user = argv[++i];
        } else if (strcmp(a, "--wifi-env") == 0 && i + 1 < argc) {
            d.up.wifi_env = argv[++i];
        } else if (strcmp(a, "--wifi-psk") == 0 && i + 1 < argc) {
            snprintf(d.wifi_psk, sizeof(d.wifi_psk), "%s", argv[++i]);
        } else if (strcmp(a, "--modem-user") == 0 && i + 1 < argc) {
            d.up.modem_user = argv[++i];
        } else if (strcmp(a, "--v5modemd") == 0 && i + 1 < argc) {
            snprintf(d.v5modemd, sizeof(d.v5modemd), "%s", argv[++i]);
        } else if (strcmp(a, "--wan-policy") == 0 && i + 1 < argc) {
            d.up.wan_policy = argv[++i];
        } else if (strcmp(a, "--wan-script") == 0 && i + 1 < argc) {
            snprintf(d.wan_script, sizeof(d.wan_script), "%s", argv[++i]);
        } else if (strcmp(a, "--usb-conf") == 0 && i + 1 < argc) {
            d.up.usb_conf = argv[++i];
        } else if (strcmp(a, "--usb-script") == 0 && i + 1 < argc) {
            snprintf(d.usb_script, sizeof(d.usb_script), "%s", argv[++i]);
        } else if (strcmp(a, "--ssh-keys") == 0 && i + 1 < argc) {
            snprintf(d.ssh_keys, sizeof(d.ssh_keys), "%s", argv[++i]);
        } else if (strcmp(a, "--ssh-stager") == 0 && i + 1 < argc) {
            snprintf(d.ssh_stager, sizeof(d.ssh_stager), "%s", argv[++i]);
        } else if (strcmp(a, "--v5netd") == 0 && i + 1 < argc) {
            snprintf(d.v5netd, sizeof(d.v5netd), "%s", argv[++i]);
        } else if (strcmp(a, "--wifi-guest-psk") == 0 && i + 1 < argc) {
            snprintf(d.wifi_guest_psk, sizeof(d.wifi_guest_psk), "%s", argv[++i]);
        } else if (strcmp(a, "--control-audit") == 0 && i + 1 < argc) {
            d.up.control_audit = argv[++i];
        } else if (strcmp(a, "--v5dhcp") == 0 && i + 1 < argc) {
            snprintf(d.v5dhcp, sizeof(d.v5dhcp), "%s", argv[++i]);
        } else if (strcmp(a, "--v5qos") == 0 && i + 1 < argc) {
            snprintf(d.v5qos, sizeof(d.v5qos), "%s", argv[++i]);
        } else if (strcmp(a, "--v5wifid") == 0 && i + 1 < argc) {
            snprintf(d.v5wifid, sizeof(d.v5wifid), "%s", argv[++i]);
        } else if (strcmp(a, "--wifi-script") == 0 && i + 1 < argc) {
            snprintf(d.wifi_script, sizeof(d.wifi_script), "%s", argv[++i]);
        } else if (strcmp(a, "--dhcp-out") == 0 && i + 1 < argc) {
            snprintf(d.dhcp_out, sizeof(d.dhcp_out), "%s", argv[++i]);
        } else if (strcmp(a, "--dhcp-pid") == 0 && i + 1 < argc) {
            snprintf(d.dhcp_pid, sizeof(d.dhcp_pid), "%s", argv[++i]);
        } else if (strcmp(a, "--stale-ms") == 0 && i + 1 < argc) {
            d.stale_ms = atoll(argv[++i]);
            if (d.stale_ms < 100) {
                d.stale_ms = 100;
            }
        } else if (strcmp(a, "--provision") == 0) {
            init_tok = 1;
        } else if (strcmp(a, "--reset-password") == 0) {
            init_tok = 2;
        } else if (strcmp(a, "--verbose") == 0) {
            d.verbose = 1;
        } else if (strcmp(a, "--version") == 0) {
            printf("v5webd %s\n", V5WEB_VERSION);
            return 0;
        } else if (strcmp(a, "--manifest-dir") == 0 && i + 1 < argc) {
            snprintf(d.manifest_dir, sizeof(d.manifest_dir), "%s", argv[++i]);
        } else if (strcmp(a, "--hostname") == 0 && i + 1 < argc) {
            snprintf(d.hostname, sizeof(d.hostname), "%s", argv[++i]);
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    load_release(&d);

    if (!tls_want && http_port_set) {
        fprintf(stderr, "v5webd: --http-port has no meaning without --tls on "
                        "(a cleartext plane has nothing to redirect to)\n");
        return 2;
    }
    if (!tls_want) {
        /* ADR-0039: cleartext is the plane, and 80 is the port a browser picks
         * when the operator types the box's bare address. There is no second
         * listener: the one that serves the app is the one that owns 80. */
        d.http_spec[0] = '\0';
        if (!listen_set) {
            snprintf(d.listen_spec, sizeof(d.listen_spec), "%s", "0.0.0.0:80");
        }
    } else if (!listen_set) {
        snprintf(d.listen_spec, sizeof(d.listen_spec), "%s", "0.0.0.0:443");
    }

    if (d.nsans == 0) {
        /* The names the runbook reaches it by: the LAN address, the loopback,
         * the box's own name. --san replaces the whole list, so an operator
         * whose LAN moved says so once and mints a new certificate. */
        static const char *k_default_sans[] = {"192.168.9.1", "127.0.0.1", "localhost"};
        for (size_t k = 0; k < sizeof(k_default_sans) / sizeof(k_default_sans[0]); k++) {
            d.sans[d.nsans++] = k_default_sans[k];
        }
        d.sans[d.nsans++] = d.hostname;
    }
    if (regen_cert) {
        /* Mint and exit, like --provision: the operator gets the new fingerprint
         * on stdout and restarts the daemon (or sends SIGHUP) when it suits. */
        char fp[V5TLS_FP_MAX];
        char cerr[200] = "";
        (void)unlink(d.cert_path);
        (void)unlink(d.key_path);
        if (v5tls_make_cert(d.cert_path, d.key_path, d.sans, d.nsans, fp, sizeof(fp), cerr,
                            sizeof(cerr)) != 0) {
            fprintf(stderr, "v5webd: %s\n", cerr);
            return 1;
        }
        printf("v5webd: minted %.100s\nv5webd: certificate %.104s\n", d.cert_path, fp);
        return 0;
    }

    if (init_tok != 0) {
        int prov = init_tok == 2 ? 1 : 0; /* --reset-password overwrites */
        if (write_default_credential(&d, prov, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5webd: %s\n", err);
            return 1;
        }
        printf("v5webd: %s now holds the image default (0600); the next sign-in must replace it\n",
               d.cred_path);
        return 0;
    }
    /* The ledger and the incident tail follow --log-dir: a venue must be able to
     * put all of its state under one directory. */
    snprintf(d.lag_path, sizeof(d.lag_path), "%s/lag_audit.tsv", d.up.log_dir);
    snprintf(d.incident_path, sizeof(d.incident_path), "%s/incidents.tsv", d.up.log_dir);
    d.up.lag_file = d.lag_path;
    d.up.incident_file = d.incident_path;
    v5web_auth_init(&d.auth);
    if (access(d.cred_path, F_OK) != 0) {
        /* A fresh image has no record: write the image default (must_change=1)
         * and say so loudly in the log. The default dies at the first sign-in. */
        if (write_default_credential(&d, 0, err, sizeof(err)) == 0) {
            logmsg(&d, "warn",
                   "no credential: wrote the image default; the first sign-in must replace it");
        } else {
            logmsg(&d, "error", err);
        }
    }
    if (v5web_cred_load(d.cred_path, &d.auth, err, sizeof(err)) == 0) {
        remember_cred_stat(&d);
        g_provisioned = 1;
        snprintf(g_state_word, sizeof(g_state_word), "listening");
    } else {
        snprintf(g_state_word, sizeof(g_state_word), "unprovisioned");
        logmsg(&d, "warn", err);
    }

    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_term;
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
        sa.sa_handler = on_hup;
        (void)sigaction(SIGHUP, &sa, NULL);
        (void)signal(SIGPIPE, SIG_IGN);
    }

    ufd = lg_unix_listen(d.socket_path, 8, err, sizeof(err));
    if (ufd < 0) {
        logmsg(&d, "error", err);
        return 1;
    }
    if (g_provisioned) {
        int plane_ok = 1;
        if (!tls_want) {
            /* ADR-0039: cleartext is the default plane. No certificate is
             * minted, loaded or watched, so there is nothing to keep current
             * and nothing that can keep the port shut. */
            d.serve_cleartext = 1;
            d.tls_on = 0;
        } else if (v5tls_open(&d.tls, d.cert_path, d.key_path, d.sans, d.nsans, err,
                              sizeof(err)) != 0) {
            /* Deny-by-default reaches the certificate too: a box told to speak
             * TLS that cannot mint or load one opens no port (ADR-0028 d2). */
            d.tls_on = 0;
            plane_ok = 0;
            snprintf(g_state_word, sizeof(g_state_word), "error");
            logmsg(&d, "error", err);
        } else {
            char line[360];
            d.tls_on = 1;
            snprintf(line, sizeof(line), "tls ready %.104s cert %.100s (%lld days left)",
                     d.tls.fp, d.cert_path, d.tls.left_s / 86400);
            logmsg(&d, "info", line);
        }
        if (plane_ok) {
            lfd = listen_tcp(d.listen_spec, d.bound, sizeof(d.bound), err, sizeof(err));
            if (lfd < 0) {
                logmsg(&d, "error", err);
                snprintf(g_state_word, sizeof(g_state_word), "error");
                g_listening = 0;
            } else {
                char herr[160];
                g_listening = 1;
                if (d.serve_cleartext) {
                    /* The one line that says the operator's accepted risk out
                     * loud, in the log where the boot is read afterwards. */
                    d.tls_port = 0;
                    printf("v5webd: serving http://%s (cleartext on the LAN, ADR-0039; "
                           "www %s)\n", d.bound, d.www);
                } else {
                    d.tls_port = port_of(d.bound);
                    printf("v5webd: listening on %s (https, www %s)\n", d.bound, d.www);
                    /* The redirect is a convenience, never a dependency: if 80 is
                     * taken (a dev transfer, another httpd) the plane still serves
                     * https and says so once (ADR-0029). */
                    if (d.http_spec[0] != '\0') {
                        hfd = listen_tcp(d.http_spec, d.http_bound, sizeof(d.http_bound), herr,
                                         sizeof(herr));
                        if (hfd < 0) {
                            d.http_port = 0;
                            logmsg(&d, "warn", herr);
                        } else {
                            d.http_port = port_of(d.http_bound);
                            printf("v5webd: redirecting http://%s to https (status 308)\n",
                                   d.http_bound);
                        }
                    }
                }
                fflush(stdout);
            }
        }
    } else {
        logmsg(&d, "warn", "no credential: not listening on TCP (provision with --provision)");
    }
    publish(&d);
    serve_touch(&d, 1);
    next_publish = mono_ms() + PUBLISH_INTERVAL_MS;
    /* the job machinery needs the loop's own fds and conn table (ADR-0034) */
    g_job_clients = clients;
    g_job_lfd = lfd;
    g_job_hfd = hfd;
    g_job_ufd = ufd;

    while (!g_stop) {
        struct pollfd pfds[3 + V5WEB_MAX_CONN + V5WEB_CTL_JOBS];
        /* Which slots the set was built from. A job or a connection that
         * appears or goes while the set is being served - a job forked by a
         * request handled above in this very turn, a connection that closed -
         * is not at the index its slot suggests: the set is read by these
         * lists and never by counting what is used now. Measured 2026-12-05:
         * a job forked in the clients' pass was read at an index poll had
         * never touched, its stale bits said "readable", and the loop sat in
         * a blocking read on the new job's empty pipe for the whole apply. */
        int inset[V5WEB_MAX_CONN];
        int jobidx[V5WEB_CTL_JOBS];
        int njobs = 0;
        int np = 0;
        int base = 0;
        int jobbase = 0;
        int idx_tcp = -1, idx_http = -1, idx_ctl = -1;
        int timeout = 250;

        /* Children the kernel held past their SIGKILL: one ask each, no wait. */
        sweep_stuck();
        if (g_reload) {
            /* SIGHUP forces the read even when the file looks unchanged: it is
             * the operator's "reload the credential now" (v5ctl/runbook). */
            g_reload = 0;
            d.cred_sec = -1;
            d.cred_nsec = -1;
            d.cred_size = -1;
            cred_refresh(&d);
            if (d.tls_on) {
                /* A replaced certificate is picked up without a restart. Live
                 * sessions keep the old context until they close; new ones use
                 * this one. */
                char cerr[160];
                v5tls_close(&d.tls);
                if (v5tls_open(&d.tls, d.cert_path, d.key_path, d.sans, d.nsans, cerr,
                               sizeof(cerr)) != 0) {
                    d.tls_on = 0;
                    logmsg(&d, "error", cerr);
                }
            }
        }
        if (mono_ms() >= next_publish) {
            publish(&d);
            next_publish = mono_ms() + PUBLISH_INTERVAL_MS;
        }
        if (lfd >= 0) {
            pfds[np].fd = lfd;
            pfds[np].events = POLLIN;
            pfds[np].revents = 0;
            idx_tcp = np++;
        }
        if (hfd >= 0) {
            pfds[np].fd = hfd;
            pfds[np].events = POLLIN;
            pfds[np].revents = 0;
            idx_http = np++;
        }
        pfds[np].fd = ufd;
        pfds[np].events = POLLIN;
        pfds[np].revents = 0;
        idx_ctl = np++;
        base = np;
        for (int i = 0; i < V5WEB_MAX_CONN; i++) {
            inset[i] = clients[i].fd >= 0;
            if (clients[i].fd >= 0) {
                pfds[np].fd = clients[i].fd;
                /* A parked connection asks for no input: the engine owns the
                 * answer, and unread bytes wait in the buffer (ADR-0034).
                 * POLLHUP still reports, so a client that leaves is noticed. */
                pfds[np].events = clients[i].parked ? 0 : POLLIN;
                pfds[np].revents = 0;
                np++;
            }
        }
        jobbase = np;
        for (int i = 0; i < V5WEB_CTL_JOBS; i++) {
            if (g_ctl_jobs[i].used) {
                pfds[np].fd = g_ctl_jobs[i].pipe_fd;
                pfds[np].events = POLLIN;
                pfds[np].revents = 0;
                jobidx[njobs++] = i;
                np++;
            }
        }
        if (poll(pfds, (nfds_t)np, timeout) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pfds[idx_ctl].revents & POLLIN) {
            accept_control(&d, ufd);
        }
        /* Existing clients first: pfds[] was built from exactly these slots, so
         * the index mapping is only valid while no accept has run. Accepting a
         * connection mid-iteration used to shift the mapping and close a
         * freshly accepted socket - measured 2026-11-19, a browser's preconnect
         * made the next request fail four times in ten. */
        for (int i = 0, p = base; i < V5WEB_MAX_CONN; i++) {
            if (!inset[i]) {
                continue;
            }
            if (clients[i].fd < 0) {
                p++;               /* closed earlier in this pass: its entry is spent */
                continue;
            }
            if (clients[i].parked) {
                if (pfds[p].revents & (POLLHUP | POLLERR)) {
                    close_client(&clients[i]); /* orphans the job: it finishes */
                }
                p++;
                continue;
            }
            if (pfds[p].revents & (POLLIN | POLLHUP | POLLERR)) {
                on_readable(&d, &clients[i]);
            }
            p++;
        }
        /* The engines' pipes: a readable job is a landed answer. Only the jobs
         * the set was built from, and only one whose pipe is still the entry's:
         * a job forked in the clients' pass above has no entry this turn. */
        for (int k = 0; k < njobs; k++) {
            struct ctl_job *job = &g_ctl_jobs[jobidx[k]];

            if (job->used && job->pipe_fd == pfds[jobbase + k].fd &&
                (pfds[jobbase + k].revents & (POLLIN | POLLHUP | POLLERR))) {
                ctl_job_readable(job);
            }
        }
        /* A trial's window, its records, its jobs (ADR-0055): from inside the
         * loop, and only from here - never before the first turn. */
        trial_scan(&d);
        if (idx_tcp >= 0 && (pfds[idx_tcp].revents & POLLIN)) {
            int n;
            for (n = 0; n < V5WEB_MAX_CONN; n++) {
                if (accept_client(&d, lfd, clients, 0) != 0) {
                    break;
                }
            }
        }
        if (idx_http >= 0 && (pfds[idx_http].revents & POLLIN)) {
            int n;
            for (n = 0; n < V5WEB_MAX_CONN; n++) {
                if (accept_client(&d, hfd, clients, 1) != 0) {
                    break;
                }
            }
        }
        for (int i = 0; i < V5WEB_MAX_CONN; i++) {
            /* A parked connection is governed by its job's deadline, not the
             * idle sweep: parking outlives REQUEST_DEADLINE_MS by design. */
            if (clients[i].fd >= 0 && !clients[i].parked &&
                mono_ms() - clients[i].last_ms > REQUEST_DEADLINE_MS) {
                close_client(&clients[i]);
            }
        }
        for (int i = 0; i < V5WEB_CTL_JOBS; i++) {
            if (g_ctl_jobs[i].used && mono_ms() >= g_ctl_jobs[i].deadline_ms) {
                ctl_job_kill(&g_ctl_jobs[i], 504,
                             "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"timeout\","
                             "\"message\":\"the engine ran past its deadline\"}}");
            }
        }
        if (mono_ms() >= next_publish) {
            publish(&d);
            next_publish = mono_ms() + PUBLISH_INTERVAL_MS;
        }
        serve_touch(&d, 0);
        /* A reboot the page asked for: the 202 has already left, and this loop
         * is the only place the box goes down, after one last publish so the
         * next boot's ledger starts from a clean stop. */
        if (d.reboot_at_ms != 0 && mono_ms() >= d.reboot_at_ms) {
            d.reboot_at_ms = 0;
            publish(&d);
            (void)sync();
            (void)reboot(RB_AUTOBOOT);
        }
    }
    g_listening = 0;
    snprintf(g_state_word, sizeof(g_state_word), g_provisioned ? "idle" : "unprovisioned");
    publish(&d);
    ctl_jobs_shutdown();
    for (int i = 0; i < V5WEB_MAX_CONN; i++) {
        close_client(&clients[i]);
    }
    if (hfd >= 0) {
        (void)close(hfd);
    }
    if (lfd >= 0) {
        (void)close(lfd);
    }
    (void)close(ufd);
    (void)unlink(d.socket_path);
    return 0;
}
