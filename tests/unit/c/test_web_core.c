/* Host unit test for the v5web decision core: parse, auth, routing, static.
 *
 * The core owns no I/O, so every branch below runs without a socket, a clock or
 * a venue. The files that do need one are exercised by tests/unit/test_v5webd.py.
 */
#define _GNU_SOURCE
#include "web_core.h"

#include "lg_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
static int checks;

#define CHECK(cond, name)                                                          \
    do {                                                                           \
        checks++;                                                                  \
        if (cond) {                                                                \
            printf("ok   %s\n", name);                                             \
        } else {                                                                   \
            printf("FAIL %s (line %d)\n", name, __LINE__);                         \
            failures++;                                                            \
        }                                                                          \
    } while (0)

static const char *REQ_GET = "GET /api/v1/snapshot HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
static const char *REQ_GET_LOCAL = "GET / HTTP/1.1\r\nHost: gateway\r\n\r\n";

static int parse(const char *raw, struct v5web_req *r)
{
    return v5web_parse_request(raw, strlen(raw), "", 0, r);
}

static int stub_snapshot(struct v5web_app *app, struct lg_buf *out)
{
    (void)app;
    return lg_buf_puts(out, "{\"schema\":\"v5.web.snapshot.v1\",\"stub\":true}") == 0 ? 0 : -1;
}

static int stub_ssh_keys(struct v5web_app *app, struct lg_buf *out)
{
    (void)app;
    return lg_buf_puts(out, "{\"schema\":\"v5.web.ssh.v1\",\"keys\":[\"ssh-ed25519 AAAA\"]}") == 0 ? 0 : -1;
}

static int stub_ssh_write(struct v5web_app *app, const char *body, size_t len,
                          struct lg_buf *out, int *status)
{
    (void)app; (void)body; (void)len;
    *status = 200;
    return lg_buf_puts(out, "{\"schema\":\"v5.web.ssh.v1\",\"applied\":true}") == 0 ? 0 : -1;
}

static int stub_action(struct v5web_app *app, const char *unit, const char *action,
                       struct lg_buf *out, int *status)
{
    (void)app;
    if (strcmp(unit, "v5state") == 0 && strcmp(action, "stop") == 0) {
        *status = 403;
        (void)lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"core_unit\"}}");
        return -1;
    }
    if (strcmp(unit, "nope") == 0) {
        *status = 404;
        (void)lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"not_found\"}}");
        return -1;
    }
    *status = 200;
    (void)lg_buf_puts(out, "{\"schema\":\"v5.web.action.v1\",\"accepted\":true}");
    return 0;
}

static void test_parse(void)
{
    struct v5web_req r;
    CHECK(parse(REQ_GET, &r) == 0 && r.status == 0, "parse: a well formed GET");
    CHECK(strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/v1/snapshot") == 0, "parse: method and path");
    CHECK(strcmp(r.host, "127.0.0.1") == 0, "parse: host captured");

    CHECK(parse("GET / HTTP/1.1\r\n\r\n", &r) != 0 && r.status == 400, "parse: HTTP/1.1 without Host is 400");
    CHECK(parse("GET / HTTP/1.0\r\n\r\n", &r) == 0, "parse: HTTP/1.0 without Host is allowed");
    CHECK(parse("PUT / HTTP/1.1\r\nHost: x\r\n\r\n", &r) != 0 && r.status == 405, "parse: unknown method is 405");
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n", &r) != 0 &&
              r.status == 411, "parse: chunked is refused, never guessed");
    CHECK(parse("GET /a/../b HTTP/1.1\r\nHost: x\r\n\r\n", &r) != 0 && r.status == 400,
          "parse: dot-dot segment is refused");
    CHECK(parse("GET /%2e%2e/etc/passwd HTTP/1.1\r\nHost: x\r\n\r\n", &r) != 0 && r.status == 400,
          "parse: encoded dot-dot is refused");
    CHECK(parse("GET /a%00b HTTP/1.1\r\nHost: x\r\n\r\n", &r) != 0, "parse: encoded NUL is refused");
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\n", &r) != 0 && r.status == 400,
          "parse: a body shorter than Content-Length is 400");
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 999999\r\n\r\n", &r) != 0 &&
              r.status == 413, "parse: an oversized body is 413");
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nX: 1\r\n   folded\r\n\r\n", &r) != 0 && r.status == 400,
          "parse: obsolete line folding is refused");
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\n\r\n", &r) == 0 && r.nheaders == 1, "parse: one header counted");
    CHECK(parse("GET / HTTP/2.0\r\nHost: x\r\n\r\n", &r) != 0 && r.status == 505, "parse: HTTP/2 is refused");
    {
        struct v5web_req q;
        CHECK(parse("GET /a/b?x=1&name=hello%20world HTTP/1.1\r\nHost: x\r\n\r\n", &q) == 0,
              "parse: query string");
        char value[64];
        CHECK(v5web_query_get(&q, "name", value, sizeof(value)) == 0 &&
                  strcmp(value, "hello world") == 0, "query: percent decoding");
        CHECK(v5web_query_get(&q, "missing", value, sizeof(value)) != 0, "query: absent parameter");
    }
}

static void test_static(void)
{
    char path[512];
    char reason[96];
    const char *ctype = NULL;
    CHECK(v5web_static_path("/srv", "/", path, sizeof(path), &ctype, reason, sizeof(reason)) == 0 &&
              strcmp(path, "/srv/index.html") == 0, "static: / maps to index.html");
    CHECK(strcmp(ctype, "text/html; charset=utf-8") == 0, "static: html content type");
    CHECK(v5web_static_path("/srv", "/pages/wan.js", path, sizeof(path), &ctype, reason,
                            sizeof(reason)) == 0, "static: nested js");
    CHECK(v5web_static_path("/srv", "/../etc/passwd", path, sizeof(path), &ctype, reason,
                            sizeof(reason)) != 0, "static: traversal refused");
    CHECK(v5web_static_path("/srv", "/x.exe", path, sizeof(path), &ctype, reason,
                            sizeof(reason)) != 0, "static: unknown extension refused");
    CHECK(v5web_static_path("/srv", "/a\\b", path, sizeof(path), &ctype, reason,
                            sizeof(reason)) != 0, "static: backslash refused");
}

static int write_cred_file(const char *path, const char *pw, int must_change)
{
    unsigned char salt[V5CRED_SALT_BYTES];
    struct v5cred rec;
    struct lg_buf b;
    FILE *fp;
    int rc = -1;

    for (size_t i = 0; i < sizeof(salt); i++) {
        salt[i] = (unsigned char)(0x41 + i);
    }
    if (v5cred_make(&rec, pw, strlen(pw), must_change, salt, 1700000000000ULL) != 0) {
        return -1;
    }
    lg_buf_init(&b);
    if (v5cred_format(&rec, &b) == 0) {
        fp = fopen(path, "w");
        if (fp != NULL) {
            if (fwrite(lg_buf_cstr(&b), 1, b.len, fp) == b.len) {
                rc = 0;
            }
            fclose(fp);
            (void)chmod(path, 0600);
        }
    }
    lg_buf_free(&b);
    return rc;
}

static int parse_with(const char *head, const char *body, struct v5web_req *r)
{
    return v5web_parse_request(head, strlen(head), body, strlen(body), r);
}

static void test_auth(void)
{
    struct v5web_auth auth;
    char err[96];
    char sid[V5WEB_SID_HEX + 1];
    char csrf[V5WEB_CSRF_HEX + 1];
    unsigned long long now = 1000;
    int i;
    const char *pw = "a-long-enough-secret";

    char dir[] = "/tmp/v5web-test-XXXXXX";
    char path[256];
    if (mkdtemp(dir) == NULL) {
        printf("FAIL auth: mkdtemp\n");
        failures++;
        return;
    }
    snprintf(path, sizeof(path), "%s/cred", dir);
    CHECK(write_cred_file(path, pw, 0) == 0, "auth: the test writes a 0600 record");

    v5web_auth_init(&auth);
    CHECK(v5web_cred_load(path, &auth, err, sizeof(err)) == 0 && auth.provisioned,
          "auth: a PBKDF2 record loads");
    CHECK(v5web_must_change(&auth) == 0, "auth: a user-chosen password is not pending");
    CHECK(v5web_login(&auth, pw, strlen(pw), "10.0.0.1", now, sid, sizeof(sid), csrf,
                      sizeof(csrf), err, sizeof(err)) == 0,
          "auth: the right password mints a session");
    CHECK(strlen(sid) == V5WEB_SID_HEX && strlen(csrf) == V5WEB_CSRF_HEX,
          "auth: session id and csrf are full length");
    CHECK(v5web_session_count(&auth) == 1, "auth: one session");
    {
        struct v5web_req r;
        char detail[96];
        parse(REQ_GET, &r);
        snprintf(r.sid, sizeof(r.sid), "%s", sid);
        CHECK(v5web_authorize(&auth, &r, now + 1000, detail, sizeof(detail)) == 0,
              "auth: a GET needs no csrf");
        memcpy(r.method, "POST", 5);
        CHECK(v5web_authorize(&auth, &r, now + 1000, detail, sizeof(detail)) == 403,
              "auth: a mutation without csrf is 403");
        snprintf(r.csrf, sizeof(r.csrf), "%s", csrf);
        CHECK(v5web_authorize(&auth, &r, now + 1000, detail, sizeof(detail)) == 0,
              "auth: a mutation with csrf passes");
        CHECK(v5web_authorize(&auth, &r, now + 2 * V5WEB_IDLE_MS, detail, sizeof(detail)) == 401,
              "auth: an idle session expires");
    }
    {
        struct v5web_auth bad;
        v5web_auth_init(&bad);
        CHECK(v5web_login(&bad, pw, strlen(pw), "10.0.0.1", now, sid, sizeof(sid), csrf,
                          sizeof(csrf), err, sizeof(err)) == 503,
              "auth: an unprovisioned daemon refuses to log in");
    }
    {
        struct v5web_auth lock;
        v5web_auth_init(&lock);
        (void)v5web_cred_load(path, &lock, err, sizeof(err));
        for (i = 0; i < V5WEB_FAIL_LIMIT; i++) {
            int rc = v5web_login(&lock, "a-long-enough-secreT", 20, "10.0.0.9", now, sid,
                                 sizeof(sid), csrf, sizeof(csrf), err, sizeof(err));
            CHECK(rc == 401, "auth: a wrong password is 401");
        }
        CHECK(v5web_login(&lock, pw, strlen(pw), "10.0.0.9", now + 10, sid, sizeof(sid), csrf,
                          sizeof(csrf), err, sizeof(err)) == 429,
              "auth: five failures lock the source out");
        CHECK(lock.failures == V5WEB_FAIL_LIMIT, "auth: failures are counted for the fact");
        CHECK(v5web_login(&lock, pw, strlen(pw), "10.0.0.2", now + 10, sid, sizeof(sid), csrf,
                          sizeof(csrf), err, sizeof(err)) == 0,
              "auth: the lockout is per source, not global");
        CHECK(v5web_login(&lock, "x", 1, "10.0.0.3", now + 10, sid, sizeof(sid), csrf,
                          sizeof(csrf), err, sizeof(err)) == 401,
              "auth: a one-character guess is refused like any other");
    }
    {
        char hex[8];
        v5web_random_hex(hex, sizeof(hex), 3);
        CHECK(strlen(hex) == 6, "auth: random hex is bounded by the buffer");
        {
            unsigned char raw[8];
            int ok = v5web_random_bytes(raw, sizeof(raw)) == 0;
            ok = ok && !(raw[0] == raw[1] && raw[1] == raw[2] && raw[2] == raw[3]);
            CHECK(ok, "auth: raw entropy for a salt");
        }
    }
    {
        char wide[256];
        snprintf(wide, sizeof(wide), "%s/wide", dir);
        (void)write_cred_file(wide, pw, 0);
        (void)chmod(wide, 0644);
        {
            struct v5web_auth loose;
            v5web_auth_init(&loose);
            CHECK(v5web_cred_load(wide, &loose, err, sizeof(err)) != 0,
                  "auth: a record readable by group or other is refused");
        }
        {
            char junk[256];
            struct v5web_auth broken;
            snprintf(junk, sizeof(junk), "%s/junk", dir);
            FILE *f = fopen(junk, "w");
            if (f != NULL) {
                fputs("{\"schema\":\"v5.gui.credential.v1\"}\n", f);
                fclose(f);
            }
            (void)chmod(junk, 0600);
            v5web_auth_init(&broken);
            CHECK(v5web_cred_load(junk, &broken, err, sizeof(err)) != 0 && !broken.provisioned,
                  "auth: a truncated record fails closed");
            (void)unlink(junk);
        }
    }
    {
        /* The change path: current password, policy, and the record it returns.
         * The idle-expiry probe above deliberately expired the first session. */
        unsigned char salt[V5CRED_SALT_BYTES];
        struct v5cred rec;
        memset(salt, 0x5a, sizeof(salt));
        CHECK(v5web_login(&auth, pw, strlen(pw), "10.0.0.1", now + 2000, sid, sizeof(sid),
                          csrf, sizeof(csrf), err, sizeof(err)) == 0,
              "auth: a fresh session before the change");
        CHECK(v5web_change_password(&auth, sid, "not-the-password", 16, "Admiral-Buttercup-9",
                                    19, "10.0.0.1", now + 1000, salt, &rec, err,
                                    sizeof(err)) == 403,
              "auth: a wrong current password refuses the change");
        CHECK(v5web_change_password(&auth, sid, pw, strlen(pw), "short", 5, "10.0.0.1",
                                    now + 1000, salt, &rec, err, sizeof(err)) == 400,
              "auth: a weak new password is 400");
        CHECK(v5web_change_password(&auth, sid, pw, strlen(pw), pw, strlen(pw), "10.0.0.1",
                                    now + 1000, salt, &rec, err, sizeof(err)) == 400,
              "auth: the same password again is 400");
        CHECK(v5web_change_password(&auth, sid, pw, strlen(pw), "Admiral-Buttercup-9", 19,
                                    "10.0.0.1", now + 1000, salt, &rec, err, sizeof(err)) == 0,
              "auth: the change is accepted");
        CHECK(rec.must_change == 0 && v5cred_verify(&rec, "Admiral-Buttercup-9", 19) == 1,
              "auth: the returned record holds the new password");
        CHECK(v5cred_verify(&rec, pw, strlen(pw)) == 0, "auth: the old password is gone");
        CHECK(v5web_change_password(&auth, "deadbeef", pw, strlen(pw), "Admiral-Buttercup-9",
                                    19, "10.0.0.1", now + 1000, salt, &rec, err,
                                    sizeof(err)) == 401,
              "auth: a change needs a live session");
    }
    (void)unlink(path);
    (void)rmdir(dir);
}

/* Audit A24: a full throttle table must not fail open for an unseen source. */
static void test_throttle_full_table(void)
{
    struct v5web_auth a;
    char err[96];
    char sid[V5WEB_SID_HEX + 1];
    char csrf[V5WEB_CSRF_HEX + 1];
    unsigned long long now = 5000;
    char src[32];
    char dir[] = "/tmp/v5web-thr-XXXXXX";
    char path[256];
    const char *pw = "a-long-enough-secret";
    int i, k;

    if (mkdtemp(dir) == NULL) {
        printf("FAIL throttle: mkdtemp\n");
        failures++;
        return;
    }
    snprintf(path, sizeof(path), "%s/cred", dir);
    CHECK(write_cred_file(path, pw, 0) == 0, "throttle: cred record");
    v5web_auth_init(&a);
    CHECK(v5web_cred_load(path, &a, err, sizeof(err)) == 0, "throttle: loaded");

    /* Every slot locked: V5WEB_THROTTLE_SOURCES sources, FAIL_LIMIT failures
     * apiece. */
    for (i = 0; i < V5WEB_THROTTLE_SOURCES; i++) {
        snprintf(src, sizeof(src), "192.0.2.%d", i + 1);
        for (k = 0; k < V5WEB_FAIL_LIMIT; k++) {
            int rc = v5web_login(&a, "wrong-but-long-enough", 21, src, now, sid,
                                 sizeof(sid), csrf, sizeof(csrf), err,
                                 sizeof(err));
            CHECK(rc == 401 || rc == 429,
                  "throttle: a wrong password is refused (401, or 429 once"
                  " the per-source or global counter locks it)");
        }
    }
    /* The unseen ninth source used to be judged "not locked" (throttle_slot
     * returned NULL and the caller read that as free). It must fail closed. */
    CHECK(v5web_login(&a, pw, strlen(pw), "192.0.2.99", now + 10, sid,
                      sizeof(sid), csrf, sizeof(csrf), err, sizeof(err)) == 429,
          "throttle: a full, all-locked table locks the unseen source out");
    /* After the lock window the slots are stale, not sacred: the ninth
     * source evicts one and logs in. */
    now += V5WEB_FAIL_LOCK_MS + 100;
    CHECK(v5web_login(&a, pw, strlen(pw), "192.0.2.99", now, sid, sizeof(sid),
                      csrf, sizeof(csrf), err, sizeof(err)) == 0,
          "throttle: an expired table evicts for the new source");
    /* And a locked source is never the eviction victim while its lock
     * holds: relock one, flood the rest, the locked one stays locked. */
    for (k = 0; k < V5WEB_FAIL_LIMIT; k++) {
        CHECK(v5web_login(&a, "wrong-but-long-enough", 21, "192.0.2.99", now, sid,
                          sizeof(sid), csrf, sizeof(csrf), err,
                          sizeof(err)) == 401,
              "throttle: ninth source fails like any other");
    }
    for (i = 0; i < 32; i++) {
        snprintf(src, sizeof(src), "198.51.100.%d", i + 1);
        (void)v5web_login(&a, "wrong-but-long-enough", 21, src, now, sid,
                          sizeof(sid), csrf, sizeof(csrf), err, sizeof(err));
    }
    CHECK(v5web_login(&a, pw, strlen(pw), "192.0.2.99", now + 10, sid, sizeof(sid),
                      csrf, sizeof(csrf), err, sizeof(err)) == 429,
          "throttle: a locked slot survives a flood of new sources");
    unlink(path);
    rmdir(dir);
}

static void test_handle(void)
{
    struct v5web_auth auth;
    struct v5web_app app;
    struct v5web_req r;
    struct v5web_buf_scratch { int unused; } scratch;
    struct lg_buf out;
    struct v5web_result res;
    char sid[V5WEB_SID_HEX + 1];
    char csrf[V5WEB_CSRF_HEX + 1];
    char err[96];
    char dir[] = "/tmp/v5web-handle-XXXXXX";
    char credpath[256];
    const char *pw = "c-long-enough-secret";

    (void)scratch;
    if (mkdtemp(dir) == NULL) {
        printf("FAIL handle: mkdtemp\n");
        failures++;
        return;
    }
    snprintf(credpath, sizeof(credpath), "%s/cred", dir);
    (void)write_cred_file(credpath, pw, 0);

    v5web_auth_init(&auth);
    (void)v5web_cred_load(credpath, &auth, err, sizeof(err));
    memset(&app, 0, sizeof(app));
    app.www = "/srv";
    app.hostname = "gateway";
    app.auth = &auth;
    app.now_ms = 7000;
    app.keep_alive = 1;
    app.src.snapshot = stub_snapshot;
    app.src.service_action = stub_action;

    lg_buf_init(&out);
    parse(REQ_GET, &r);
    app.peer = "10.0.0.1";
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "401") != NULL,
          "handle: snapshot without a session is 401");
    lg_buf_free(&out);

    lg_buf_init(&out);
    parse("GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL,
          "handle: healthz is 200 without a session");
    CHECK(strstr(lg_buf_cstr(&out), "alive") != NULL, "handle: healthz carries no device fact");
    lg_buf_free(&out);

    lg_buf_init(&out);
    parse("GET / HTTP/1.1\r\nHost: evil.example\r\n\r\n", &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "421") != NULL,
          "handle: a foreign Host is 421");
    lg_buf_free(&out);

    lg_buf_init(&out);
    parse(REQ_GET_LOCAL, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && res.kind == 1 &&
              strcmp(res.ctype, "text/html; charset=utf-8") == 0,
          "handle: / resolves to the static document");
    lg_buf_free(&out);

    lg_buf_init(&out);
    parse("GET /nope.exe HTTP/1.1\r\nHost: gateway\r\n\r\n", &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "404") != NULL,
          "handle: an unserved extension is 404");
    lg_buf_free(&out);

    CHECK(v5web_login(&auth, pw, strlen(pw), "10.0.0.1", 6000, sid, sizeof(sid), csrf,
                      sizeof(csrf), err, sizeof(err)) == 0,
          "handle: login for the authorised cases");
    {
        char head[512];
        snprintf(head, sizeof(head),
                 "GET /api/v1/snapshot HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n\r\n", sid);
        lg_buf_init(&out);
        parse(head, &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL,
              "handle: snapshot with a session is 200");
        CHECK(strstr(lg_buf_cstr(&out), "v5.web.snapshot.v1") != NULL,
              "handle: the provider's envelope is passed through");
        lg_buf_free(&out);
    }
    {
        char head[512];
        snprintf(head, sizeof(head),
                 "POST /api/v1/services/v5state/stop HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n"
                 "Content-Length: 0\r\n\r\n", sid);
        lg_buf_init(&out);
        parse(head, &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "403") != NULL,
              "handle: a mutation without csrf is 403 before the provider runs");
        lg_buf_free(&out);
    }
    {
        char head[640];
        snprintf(head, sizeof(head),
                 "POST /api/v1/services/v5state/stop HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n"
                 "X-V5-CSRF: %s\r\nContent-Length: 0\r\n\r\n", sid, csrf);
        lg_buf_init(&out);
        parse(head, &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "403") != NULL,
              "handle: a core-unit stop keeps the provider's 403 and its body");
        CHECK(strstr(lg_buf_cstr(&out), "core_unit") != NULL, "handle: the refusal names its code");
        lg_buf_free(&out);
    }
    {
        char head[640];
        snprintf(head, sizeof(head),
                 "POST /api/v1/services/nope/restart HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n"
                 "X-V5-CSRF: %s\r\nContent-Length: 0\r\n\r\n", sid, csrf);
        lg_buf_init(&out);
        parse(head, &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "404") != NULL,
              "handle: an unknown unit is 404");
        lg_buf_free(&out);
    }
    {
        char head[640];
        snprintf(head, sizeof(head),
                 "POST /api/v1/services/dnsmasq/restart HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n"
                 "X-V5-CSRF: %s\r\nContent-Length: 0\r\n\r\n", sid, csrf);
        lg_buf_init(&out);
        parse(head, &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL,
              "handle: an action on a normal unit is 200");
        lg_buf_free(&out);
    }
    {
        lg_buf_init(&out);
        parse("DELETE /api/v1/session HTTP/1.1\r\nHost: gateway\r\n\r\n", &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "401") != NULL,
              "handle: a DELETE without a session is 401 like every fact endpoint");
        lg_buf_free(&out);
    }
    {
        struct lg_buf body;
        lg_buf_init(&body);
        v5web_error(&body, "not_found", "no such endpoint", 0);
        CHECK(strstr(lg_buf_cstr(&body), "v5.web.error.v1") != NULL, "envelope: error schema");
        lg_buf_free(&body);
    }
    (void)unlink(credpath);
    (void)rmdir(dir);
}

/* The image default is a handover credential: a session minted with it may
 * change the password and nothing else. This is the whole M1 first-run flow. */
static char g_stored[V5CRED_FILE_MAX * 2];
static int g_stored_calls;

static int stub_cred_store(struct v5web_app *app, const char *text, size_t len, int *status)
{
    (void)app;
    g_stored_calls++;
    if (len >= sizeof(g_stored)) {
        *status = 500;
        return -1;
    }
    memcpy(g_stored, text, len);
    g_stored[len] = '\0';
    *status = 200;
    return 0;
}

static void test_pending(void)
{
    struct v5web_auth auth;
    struct v5web_app app;
    struct v5web_req r;
    struct lg_buf out;
    struct v5web_result res;
    char err[96];
    char dir[] = "/tmp/v5web-pending-XXXXXX";
    char credpath[256];
    char dflt[64];
    char head[512];
    char body[256];
    char sid[V5WEB_SID_HEX + 1] = "";
    const char *next = "Admiral-Buttercup-9";

    if (mkdtemp(dir) == NULL) {
        printf("FAIL pending: mkdtemp\n");
        failures++;
        return;
    }
    snprintf(credpath, sizeof(credpath), "%s/cred", dir);
    v5cred_default_pass(dflt, sizeof(dflt));
    CHECK(write_cred_file(credpath, dflt, 1) == 0, "pending: a default record is written");
    v5web_auth_init(&auth);
    CHECK(v5web_cred_load(credpath, &auth, err, sizeof(err)) == 0 &&
              v5web_must_change(&auth) == 1,
          "pending: the default record loads as pending");

    memset(&app, 0, sizeof(app));
    app.www = "/srv";
    app.hostname = "gateway";
    app.auth = &auth;
    app.now_ms = 7000;
    app.keep_alive = 1;
    app.peer = "10.0.0.1";
    app.src.snapshot = stub_snapshot;
    app.src.cred_store = stub_cred_store;

    snprintf(body, sizeof(body), "{\"password\":\"%s\"}", dflt);
    snprintf(head, sizeof(head),
             "POST /api/v1/session HTTP/1.1\r\nHost: gateway\r\nContent-Length: %zu\r\n\r\n",
             strlen(body));
    lg_buf_init(&out);
    parse_with(head, body, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL,
          "pending: the image default still signs in");
    CHECK(strstr(lg_buf_cstr(&out), "\"must_change\":true") != NULL,
          "pending: the sign-in answer says the default must go");
    /* ADR-0039: this fixture is the cleartext plane (app.tls stays 0), so the
     * answer must promise nothing it cannot keep: no HSTS, no Secure cookie. */
    CHECK(strstr(lg_buf_cstr(&out), "Strict-Transport-Security") == NULL &&
              strstr(lg_buf_cstr(&out), "Secure;") == NULL,
          "pending: a cleartext answer carries no HSTS and no Secure cookie");
    {
        const char *c = strstr(lg_buf_cstr(&out), "v5s=");
        if (c != NULL) {
            snprintf(sid, sizeof(sid), "%.*s", V5WEB_SID_HEX, c + 4);
        }
    }
    lg_buf_free(&out);
    CHECK(strlen(sid) == V5WEB_SID_HEX, "pending: the sign-in set a session cookie");

    snprintf(head, sizeof(head),
             "GET /api/v1/snapshot HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n\r\n", sid);
    lg_buf_init(&out);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "403") != NULL,
          "pending: data is refused before the change");
    CHECK(strstr(lg_buf_cstr(&out), "password_change_required") != NULL,
          "pending: the refusal names the reason");
    CHECK(strstr(lg_buf_cstr(&out), "stub") == NULL, "pending: the provider never ran");
    lg_buf_free(&out);

    snprintf(body, sizeof(body), "{\"current\":\"%s\",\"new\":\"%s\"}", dflt, next);
    snprintf(head, sizeof(head),
             "POST /api/v1/password HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n"
             "Content-Length: %zu\r\n\r\n", sid, strlen(body));
    lg_buf_init(&out);
    parse_with(head, body, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "403") != NULL &&
              strstr(lg_buf_cstr(&out), "csrf") != NULL,
          "pending: the change itself needs the csrf header");
    lg_buf_free(&out);

    {
        char with_csrf[640];
        snprintf(with_csrf, sizeof(with_csrf),
                 "POST /api/v1/password HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n"
                 "X-V5-CSRF: 00000000000000000000000000000000\r\n"
                 "Content-Length: %zu\r\n\r\n", sid, strlen(body));
        {
            struct v5web_session *s = v5web_session_find(&auth, sid, 7000);
            CHECK(s != NULL, "pending: the session is in the table");
            if (s != NULL) {
                char *at = strstr(with_csrf, "00000000000000000000000000000000");
                memcpy(at, s->csrf, V5WEB_CSRF_HEX);
            }
        }
        lg_buf_init(&out);
        parse_with(with_csrf, body, &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "204") != NULL,
              "pending: a good change answers 204");
        CHECK(g_stored_calls == 1 && strstr(g_stored, "\"must_change\":0") != NULL,
              "pending: the new record is persisted with the flag cleared");
        lg_buf_free(&out);
    }
    CHECK(v5web_must_change(&auth) == 0, "pending: the daemon adopted the new record");
    CHECK(v5web_session_count(&auth) == 1, "pending: the caller keeps the one session");

    snprintf(head, sizeof(head),
             "GET /api/v1/snapshot HTTP/1.1\r\nHost: gateway\r\nCookie: v5s=%s\r\n\r\n", sid);
    lg_buf_init(&out);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strstr(lg_buf_cstr(&out), "stub") != NULL,
          "pending: the same session reads data once the password is set");
    lg_buf_free(&out);

    (void)unlink(credpath);
    (void)rmdir(dir);
}

/* The :80 redirect (ADR-0029): one 308, never a body. */
static int redirect_raw(const char *raw, int tls_port, char *out, size_t outsz, int *status)
{
    struct v5web_req r;
    struct v5web_app app;
    size_t n;

    memset(&app, 0, sizeof(app));
    app.hostname = "v5-gateway";
    app.tls_port = tls_port;
    if (v5web_parse_request(raw, strlen(raw), "", 0, &r) != 0) {
        *status = r.status;
        out[0] = '\0';
        return -1;
    }
    n = v5web_redirect_answer(&app, &r, out, outsz, status);
    if (n + 1 < outsz) {
        out[n] = '\0';
    }
    return (int)n;
}

static void test_redirect(void)
{
    char out[1600];
    int st = 0;

    CHECK(redirect_raw("GET / HTTP/1.1\r\nHost: 192.168.9.1\r\n\r\n", 443, out, sizeof(out), &st) > 0 &&
              st == 308 && strstr(out, "308 Permanent Redirect") != NULL,
          "redirect: a GET is a 308");
    CHECK(strstr(out, "Location: https://192.168.9.1/\r\n") != NULL,
          "redirect: the Location is the TLS URL of the same host");
    CHECK(strstr(out, "Content-Length: 0\r\n") != NULL && strstr(out, "<html") == NULL,
          "redirect: no body is served");
    CHECK(strstr(out, "Connection: close\r\n") != NULL &&
              strstr(out, "Strict-Transport-Security") == NULL,
          "redirect: closes, and a cleartext answer carries no HSTS");
    CHECK(strstr(out, "Cache-Control: no-store") != NULL, "redirect: never cached");

    CHECK(redirect_raw("GET /pages/x.js?q=1 HTTP/1.1\r\nHost: 192.168.9.1:80\r\n\r\n", 443,
                       out, sizeof(out), &st) > 0 &&
              st == 308 && strstr(out, "Location: https://192.168.9.1/pages/x.js?q=1\r\n") != NULL,
          "redirect: path and query survive, the :80 port does not");

    CHECK(redirect_raw("HEAD / HTTP/1.1\r\nHost: 192.168.9.1\r\n\r\n", 443, out, sizeof(out),
                       &st) > 0 && st == 308,
          "redirect: HEAD is redirected too");

    CHECK(redirect_raw("POST /api/v1/session HTTP/1.1\r\nHost: 192.168.9.1\r\n\r\n",
                       443, out, sizeof(out), &st) > 0 &&
              st == 405 && strstr(out, "Allow: GET, HEAD\r\n") != NULL,
          "redirect: a POST is 405 with Allow");

    CHECK(redirect_raw("GET / HTTP/1.1\r\nHost: evil.example\r\n\r\n", 443, out, sizeof(out),
                       &st) > 0 && st == 421 && strstr(out, "Location:") == NULL,
          "redirect: a foreign Host is 421 and names no target");

    CHECK(redirect_raw("GET / HTTP/1.0\r\n\r\n", 443, out, sizeof(out), &st) > 0 && st == 421,
          "redirect: no Host at all is 421 (nothing to build a target from)");

    CHECK(redirect_raw("GET / HTTP/1.1\r\nHost: [fd00:9::1]:80\r\n\r\n", 443, out, sizeof(out),
                       &st) > 0 && st == 308 &&
              strstr(out, "Location: https://[fd00:9::1]/\r\n") != NULL,
          "redirect: an IPv6 literal keeps its brackets and loses its port");

    CHECK(redirect_raw("GET / HTTP/1.1\r\nHost: 192.168.9.1\r\n\r\n", 8443, out, sizeof(out),
                       &st) > 0 &&
              strstr(out, "Location: https://192.168.9.1:8443/\r\n") != NULL,
          "redirect: a non-443 TLS port is named in the Location");

    CHECK(redirect_raw("GET / HTTP/1.1\r\nHost: 999.1.1.1\r\n\r\n", 443, out, sizeof(out),
                       &st) > 0 && st == 421,
          "redirect: a dotted quad that is not an address is 421, not a literal");

    {
        struct v5web_req r;
        struct v5web_app app;
        memset(&app, 0, sizeof(app));
        memset(&r, 0, sizeof(r));
        snprintf(r.method, sizeof(r.method), "GET");
        snprintf(r.path, sizeof(r.path), "http://evil.example/");
        snprintf(r.host, sizeof(r.host), "192.168.9.1");
        CHECK(v5web_redirect_answer(&app, &r, out, sizeof(out), &st) > 0 && st == 400,
              "redirect: an absolute-form target is 400, never a target");
    }

    /* The longest legal request still fits the target buffer. */
    {
        char raw[1200];
        char path[240];
        memset(path, 'a', sizeof(path) - 1);
        path[0] = '/';
        path[sizeof(path) - 1] = '\0';
        snprintf(raw, sizeof(raw), "GET %s HTTP/1.1\r\nHost: 192.168.9.1\r\n\r\n", path);
        CHECK(redirect_raw(raw, 443, out, sizeof(out), &st) > 0 && st == 308,
              "redirect: a 239-byte path still redirects");
    }
}


static int stub_facts(struct v5web_app *app, struct lg_buf *out)
{
    (void)app;
    return lg_buf_puts(out, "{\"schema\":\"v5.web.facts.v1\",\"facts\":{}}") == 0 ? 0 : -1;
}

static int stub_logs(struct v5web_app *app, const char *file, int n, struct lg_buf *out,
                     int *status)
{
    (void)app;
    (void)n;
    (void)status;
    lg_buf_puts(out, "{\"schema\":\"v5.web.logs.v1\",\"file\":");
    lg_buf_put_json_string(out, file);
    return lg_buf_puts(out, "}") == 0 ? 0 : -1;
}

static int stub_control_list(struct v5web_app *app, struct lg_buf *out)
{
    (void)app;
    return lg_buf_puts(out, "{\"schema\":\"v5.web.control.v1\",\"version\":1,"
                            "\"domains\":[{\"name\":\"wifi\"}]}") == 0
               ? 0
               : -1;
}

static int stub_control_get(struct v5web_app *app, const char *domain, struct lg_buf *out,
                            int *status)
{
    (void)app;
    if (strcmp(domain, "nope") == 0) {
        *status = 404;
        (void)lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":"
                               "\"not_found\"}}");
        return -1;
    }
    lg_buf_puts(out, "{\"schema\":\"v5.control.view.v1\",\"version\":1,\"name\":");
    lg_buf_put_json_string(out, domain);
    *status = 200;
    return lg_buf_puts(out, "}") == 0 ? 0 : -1;
}

static int stub_control_post(struct v5web_app *app, const char *domain, const char *body,
                             size_t len, struct lg_buf *out, int *status)
{
    (void)app;
    (void)domain;
    if (len > 0 && strstr(body, "\"refuse\"") != NULL) {
        *status = 400;
        (void)lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":"
                               "\"invalid\",\"message\":\"the checker's own words\"}}");
        return 0;
    }
    if (len > 0 && strstr(body, "\"defer\"") != NULL) {
        /* ADR-0034: the adapter forked the engine and parked the
         * connection; the core must say nothing. */
        *status = 0;
        return 0;
    }
    *status = 200;
    return lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":true,"
                            "\"applied\":true}") == 0
               ? 0
               : -1;
}

static int stub_control_reset(struct v5web_app *app, const char *domain, struct lg_buf *out,
                              int *status)
{
    (void)app;
    (void)domain;
    *status = 200;
    return lg_buf_puts(out, "{\"schema\":\"v5.control.result.v1\",\"ok\":true,"
                            "\"applied\":true}") == 0
               ? 0
               : -1;
}

static int stub_reboot(struct v5web_app *app, struct lg_buf *out, int *status)
{
    (void)app;
    *status = 202;
    return lg_buf_puts(out, "{\"schema\":\"v5.web.reboot.v1\",\"ok\":true}") == 0 ? 0 : -1;
}

/* What the confirm route handed the engine, for the test to judge. */
static char stub_confirm_domain[V5WEB_DOMAIN_MAX + 1];
static char stub_confirm_body[256];

static int stub_control_confirm(struct v5web_app *app, const char *domain, const char *body,
                                size_t len, struct lg_buf *out, int *status)
{
    (void)app;
    snprintf(stub_confirm_domain, sizeof(stub_confirm_domain), "%s", domain);
    snprintf(stub_confirm_body, sizeof(stub_confirm_body), "%.*s", (int)(len < 255 ? len : 255),
             body);
    if (strcmp(domain, "qos") == 0) {
        *status = 409;
        return lg_buf_puts(out, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":"
                               "\"no_trial\",\"message\":\"no trial is open\"}}") == 0
                   ? 0
                   : -1;
    }
    *status = 200;
    return lg_buf_puts(out, strstr(body, "true") != NULL
                                   ? "{\"schema\":\"v5.control.confirm.v1\",\"ok\":true,"
                                     "\"kept\":true}"
                                   : "{\"schema\":\"v5.control.confirm.v1\",\"ok\":true,"
                                     "\"kept\":false,\"undoing\":true}") == 0
               ? 0
               : -1;
}

/* The control plane's own routes: the auth every one of them needs, the name
 * rule a path cannot argue with, and the passthrough of a domain's refusal. */
static void test_control(void)
{
    struct v5web_auth auth;
    struct v5web_app app;
    struct v5web_req r;
    struct lg_buf out;
    struct v5web_result res;
    char sid[V5WEB_SID_HEX + 1];
    char csrf[V5WEB_CSRF_HEX + 1];
    char err[96];
    char dir[] = "/tmp/v5web-control-XXXXXX";
    char credpath[256];
    const char *pw = "c-long-enough-secret";
    char head[768];

    CHECK(v5web_domain_ok("wifi") && v5web_domain_ok("ports") && v5web_domain_ok("a-b_c9"),
          "control: a domain name is a lowercase letter and [a-z0-9_-]");
    CHECK(!v5web_domain_ok("Wifi") && !v5web_domain_ok("../etc") && !v5web_domain_ok("") &&
              !v5web_domain_ok(NULL) && !v5web_domain_ok("a/b") &&
              !v5web_domain_ok("abcdefghijklmnopq"),
          "control: anything else is refused before a lookup");

    if (mkdtemp(dir) == NULL) {
        printf("FAIL control: mkdtemp\n");
        failures++;
        return;
    }
    snprintf(credpath, sizeof(credpath), "%s/cred", dir);
    (void)write_cred_file(credpath, pw, 0);
    v5web_auth_init(&auth);
    (void)v5web_cred_load(credpath, &auth, err, sizeof(err));
    memset(&app, 0, sizeof(app));
    app.www = "/srv";
    app.hostname = "gateway";
    app.auth = &auth;
    app.now_ms = 7000;
    app.keep_alive = 1;
    app.src.control_list = stub_control_list;
    app.src.control_get = stub_control_get;
    app.src.control_post = stub_control_post;
    app.src.control_reset = stub_control_reset;
    app.src.system_reboot = stub_reboot;
    app.src.facts = stub_facts;
    app.src.logs = stub_logs;
    app.peer = "10.0.0.1";

    lg_buf_init(&out);
    parse("GET /api/v1/control HTTP/1.1\r\nHost: gateway\r\n\r\n", &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "401") != NULL,
          "control: the list needs a session");
    lg_buf_free(&out);

    CHECK(v5web_login(&auth, pw, strlen(pw), "10.0.0.1", 6000, sid, sizeof(sid), csrf,
                      sizeof(csrf), err, sizeof(err)) == 0,
          "control: login");

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/control HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strstr(lg_buf_cstr(&out), "v5.web.control.v1") != NULL,
          "control: the list is 200 with a session");
    lg_buf_free(&out);

    /* The operator SSH keys route (ADR-0058): GET lists, POST is the one
     * writer and needs the CSRF token the shell holds; PUT is not a verb. */
    app.src.ssh_keys = stub_ssh_keys;
    app.src.ssh_keys_write = stub_ssh_write;
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/ssh HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strstr(lg_buf_cstr(&out), "v5.web.ssh.v1") != NULL,
          "ssh: GET lists the keys with a session");
    lg_buf_free(&out);

    lg_buf_init(&out);
    {
        const char *body = "{\"schema\":\"v5.ssh.v1\",\"keys\":[\"ssh-ed25519 AAAA\"]}";
        snprintf(head, sizeof(head), "POST /api/v1/ssh HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nContent-Length: %zu\r\n\r\n",
                 sid, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "403") != NULL,
          "ssh: a POST without CSRF is 403");
    lg_buf_free(&out);

    lg_buf_init(&out);
    {
        const char *body = "{\"schema\":\"v5.ssh.v1\",\"keys\":[\"ssh-ed25519 AAAA\"]}";
        snprintf(head, sizeof(head), "POST /api/v1/ssh HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, csrf, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strstr(lg_buf_cstr(&out), "applied") != NULL,
          "ssh: a POST with CSRF reaches the writer");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "PUT /api/v1/ssh HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n\r\n", sid, csrf);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "405") != NULL,
          "ssh: PUT is 405");
    lg_buf_free(&out);

    /* A POST without the CSRF header is refused, and the engine never runs. */
    lg_buf_init(&out);
    {
        const char *body = "{\"schema\":\"v5.control.v1\",\"version\":1,\"data\":{}}";
        snprintf(head, sizeof(head), "POST /api/v1/control/wifi HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nContent-Length: %zu\r\n\r\n",
                 sid, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "403") != NULL,
          "control: a POST without CSRF is 403");
    lg_buf_free(&out);

    lg_buf_init(&out);
    {
        const char *body = "{\"schema\":\"v5.control.v1\",\"version\":1,\"data\":{}}";
        snprintf(head, sizeof(head), "POST /api/v1/control/wifi HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, csrf, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strstr(lg_buf_cstr(&out), "applied") != NULL,
          "control: a POST with CSRF reaches the engine");
    lg_buf_free(&out);

    /* A domain's refusal is passed through unchanged: the checker's words, its
     * status, not a second opinion from the core. */
    lg_buf_init(&out);
    {
        const char *body = "{\"schema\":\"v5.control.v1\",\"version\":1,\"data\":{\"refuse\":1}}";
        snprintf(head, sizeof(head), "POST /api/v1/control/wifi HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, csrf, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "400") != NULL &&
              strstr(lg_buf_cstr(&out), "the checker's own words") != NULL,
          "control: a refusal is the domain's own words at its own status");
    lg_buf_free(&out);

    /* The deferred sentinel (ADR-0034): status 0 with an empty body means
     * the adapter forked the engine and parked the connection - the core
     * emits nothing, and the daemon's loop writes the answer when the job
     * lands. A core that answered here would race the loop. */
    lg_buf_init(&out);
    {
        const char *body = "{\"schema\":\"v5.control.v1\",\"version\":1,\"data\":{\"defer\":1}}";
        snprintf(head, sizeof(head), "POST /api/v1/control/wifi HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, csrf, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && out.len == 0,
          "control: the deferred sentinel emits nothing - the loop owns the answer");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/control/Bad.Name HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "404") != NULL,
          "control: a name that is not a domain is 404");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "DELETE /api/v1/control/dhcp HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n\r\n", sid, csrf);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL,
          "control: DELETE resets a domain");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "PUT /api/v1/control/dhcp HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n\r\n", sid, csrf);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "405") != NULL,
          "control: PUT is 405");
    lg_buf_free(&out);

    /* The confirm route (ADR-0055): POST /api/v1/control/<domain>/confirm.
     * The name before "/confirm" is the domain; the body and the trial are
     * the engine's, and a refusal is passed through at its own status. */
    app.src.control_confirm = stub_control_confirm;
    stub_confirm_domain[0] = '\0';
    lg_buf_init(&out);
    {
        const char *body = "{\"keep\":true}";
        snprintf(head, sizeof(head), "POST /api/v1/control/uplink/confirm HTTP/1.1\r\n"
                                     "Host: gateway\r\nCookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, csrf, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strstr(lg_buf_cstr(&out), "\"kept\":true") != NULL &&
              strcmp(stub_confirm_domain, "uplink") == 0 &&
              strcmp(stub_confirm_body, "{\"keep\":true}") == 0,
          "control: a confirm reaches the engine with the domain before /confirm and the body");
    lg_buf_free(&out);

    stub_confirm_domain[0] = '\0';
    lg_buf_init(&out);
    {
        const char *body = "{\"keep\":false}";
        snprintf(head, sizeof(head), "POST /api/v1/control/uplink/confirm HTTP/1.1\r\n"
                                     "Host: gateway\r\nCookie: v5s=%s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "403") != NULL &&
              stub_confirm_domain[0] == '\0',
          "control: a confirm without CSRF is 403, and the engine is not asked");
    lg_buf_free(&out);

    lg_buf_init(&out);
    {
        const char *body = "{\"keep\":true}";
        snprintf(head, sizeof(head), "POST /api/v1/control/qos/confirm HTTP/1.1\r\n"
                                     "Host: gateway\r\nCookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, csrf, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "409") != NULL &&
              strstr(lg_buf_cstr(&out), "no trial is open") != NULL,
          "control: a confirm the engine refuses is its own words at its own status");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/control/uplink/confirm HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "404") != NULL,
          "control: only POST is the confirm route");
    lg_buf_free(&out);

    lg_buf_init(&out);
    {
        const char *body = "{\"keep\":true}";
        snprintf(head, sizeof(head), "POST /api/v1/control/Bad.Name/confirm HTTP/1.1\r\n"
                                     "Host: gateway\r\nCookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, csrf, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "404") != NULL,
          "control: a name before /confirm that is not a domain is 404");
    lg_buf_free(&out);

    lg_buf_init(&out);
    {
        const char *body = "{\"keep\":true}";
        snprintf(head, sizeof(head), "POST /api/v1/control//confirm HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                     "Content-Length: %zu\r\n\r\n", sid, csrf, strlen(body));
        parse_with(head, body, &r);
    }
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "404") != NULL,
          "control: a confirm with no domain before it is 404");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "POST /api/v1/system/reboot HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n\r\n", sid, csrf);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "202") != NULL,
          "control: a reboot is answered 202");
    lg_buf_free(&out);

    /* Downloads: the same body, one header that keeps it. */
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/facts?download=1 HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 &&
              strstr(lg_buf_cstr(&out), "Content-Disposition: attachment") != NULL &&
              strstr(lg_buf_cstr(&out), "v5-facts.json") != NULL,
          "control: facts?download=1 is an attachment");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/logs?file=boot.log&download=1 HTTP/1.1\r\n"
                                 "Host: gateway\r\nCookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 &&
              strstr(lg_buf_cstr(&out), "Content-Disposition: attachment") != NULL &&
              strstr(lg_buf_cstr(&out), "boot.log") != NULL,
          "control: a log download names the file");
    lg_buf_free(&out);
}

/* The statistics plane's one route: the closed sets are the core's business, so
 * a typo is a 400 with readable words and the adapter is never asked at all. */
static char traffic_range[8];
static char traffic_by[8];
static int traffic_fail;

static int stub_traffic(struct v5web_app *app, const char *range, const char *by,
                        struct lg_buf *out)
{
    (void)app;
    snprintf(traffic_range, sizeof(traffic_range), "%s", range);
    snprintf(traffic_by, sizeof(traffic_by), "%s", by);
    if (traffic_fail) {
        return -1;
    }
    return lg_buf_puts(out, "{\"schema\":\"v5.stats.query.v1\",\"stub\":true}") == 0 ? 0 : -1;
}

static void test_traffic_route(void)
{
    struct v5web_app app;
    struct v5web_req r;
    struct lg_buf out;
    struct v5web_result res;
    struct v5web_auth auth;
    char sid[V5WEB_SID_HEX + 1];
    char csrf[V5WEB_CSRF_HEX + 1];
    char err[96];
    char dir[] = "/tmp/v5web-traffic-XXXXXX";
    char credpath[256];
    char head[512];
    const char *pw = "c-long-enough-secret";

    if (mkdtemp(dir) == NULL) {
        printf("FAIL traffic: mkdtemp\n");
        failures++;
        return;
    }
    snprintf(credpath, sizeof(credpath), "%s/cred", dir);
    (void)write_cred_file(credpath, pw, 0);
    v5web_auth_init(&auth);
    (void)v5web_cred_load(credpath, &auth, err, sizeof(err));
    memset(&app, 0, sizeof(app));
    app.www = "/srv";
    app.hostname = "gateway";
    app.auth = &auth;
    app.now_ms = 7000;
    app.keep_alive = 1;
    app.src.traffic = stub_traffic;
    app.peer = "10.0.0.1";

    CHECK(v5web_login(&auth, pw, strlen(pw), "10.0.0.1", 6000, sid, sizeof(sid), csrf,
                      sizeof(csrf), err, sizeof(err)) == 0, "traffic: login");

    traffic_fail = 0;
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/traffic HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strstr(lg_buf_cstr(&out), "v5.stats.query.v1") != NULL,
          "traffic: the default query is week/egress");
    CHECK(strcmp(traffic_range, "week") == 0 && strcmp(traffic_by, "egress") == 0,
          "traffic: ...and the adapter was told so");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/traffic?range=month&by=device HTTP/1.1\r\n"
                                 "Host: gateway\r\nCookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strcmp(traffic_range, "month") == 0 && strcmp(traffic_by, "device") == 0,
          "traffic: month/device is passed through");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/traffic?range=year HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "400") != NULL &&
              strstr(lg_buf_cstr(&out), "week or month") != NULL,
          "traffic: an unknown range is a 400 with words");
    lg_buf_free(&out);

    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/traffic?by=ssid HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "400") != NULL &&
              strstr(lg_buf_cstr(&out), "egress or device") != NULL,
          "traffic: an unknown dimension is a 400");
    lg_buf_free(&out);

    lg_buf_init(&out);
    /* With the CSRF header the core lets the write through to the route, which
     * is where "this is a read" belongs: a missing CSRF would have been 403 and
     * said nothing about the endpoint's own method set. */
    snprintf(head, sizeof(head), "POST /api/v1/traffic HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\n"
                                 "Content-Length: 0\r\n\r\n", sid, csrf);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "405") != NULL,
          "traffic: it is a read, so POST is 405");
    lg_buf_free(&out);

    traffic_fail = 1;
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/traffic HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "502") != NULL,
          "traffic: a reader that does not answer is 502, never an empty chart");
    lg_buf_free(&out);
    traffic_fail = 0;
}

static int sms_fail;
static int sms_defer;
static char sms_last_body[256];

static int fake_sms_list(struct v5web_app *a, struct lg_buf *o, int *st)
{
    (void)a;
    if (sms_defer) { *st = 0; return 0; }
    if (sms_fail) { *st = 502; return -1; }
    *st = 200;
    lg_buf_puts(o, "{\"schema\":\"lg6151m.sms.list.v1\",\"ok\":true,\"messages\":[]}");
    return 0;
}

static int fake_sms_send(struct v5web_app *a, const char *b, size_t l, struct lg_buf *o, int *st)
{
    (void)a;
    snprintf(sms_last_body, sizeof(sms_last_body), "%.*s", (int)l, b ? b : "");
    if (sms_defer) { *st = 0; return 0; }
    if (sms_fail) { *st = 502; return -1; }
    *st = 200;
    lg_buf_puts(o, "{\"schema\":\"lg6151m.sms.send.v1\",\"ok\":true}");
    return 0;
}

static int fake_sms_delete(struct v5web_app *a, const char *b, size_t l, struct lg_buf *o, int *st)
{
    (void)a;
    snprintf(sms_last_body, sizeof(sms_last_body), "%.*s", (int)l, b ? b : "");
    if (sms_defer) { *st = 0; return 0; }
    *st = 200;
    lg_buf_puts(o, "{\"schema\":\"lg6151m.sms.delete.v1\",\"ok\":true,\"deleted\":[1]}");
    return 0;
}

static void test_sms_routes(void)
{
    struct v5web_auth a;
    struct v5web_app app;
    struct v5web_req r;
    struct v5web_result res;
    struct lg_buf out;
    char sid[V5WEB_SID_HEX + 1], csrf[V5WEB_CSRF_HEX + 1], err[128], head[512];
    char dir[] = "/tmp/v5web-sms-XXXXXX";
    char credpath[256];
    const char *pw = "c-long-enough-secret";

    if (mkdtemp(dir) == NULL) {
        failures++;
        return;
    }
    snprintf(credpath, sizeof(credpath), "%s/cred", dir);
    (void)write_cred_file(credpath, pw, 0);
    v5web_auth_init(&a);
    (void)v5web_cred_load(credpath, &a, err, sizeof(err));
    memset(&app, 0, sizeof(app));
    app.hostname = "gateway";
    app.peer = "192.168.9.10";
    app.auth = &a;
    app.now_ms = 100000;
    app.src.sms_list = fake_sms_list;
    app.src.sms_send = fake_sms_send;
    app.src.sms_delete = fake_sms_delete;
    CHECK(v5web_login(&a, pw, strlen(pw), app.peer, app.now_ms,
                      sid, sizeof(sid), csrf, sizeof(csrf), err, sizeof(err)) == 0,
          "sms: login ok");

    /* GET /api/v1/sms */
    sms_fail = 0; sms_defer = 0;
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/sms HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
              strstr(lg_buf_cstr(&out), "lg6151m.sms.list.v1") != NULL,
          "sms: GET /api/v1/sms answers 200");
    lg_buf_free(&out);

    /* Unauthenticated -> 401 */
    lg_buf_init(&out);
    parse("GET /api/v1/sms HTTP/1.1\r\nHost: gateway\r\n\r\n", &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "401") != NULL,
          "sms: unauthenticated GET is 401");
    lg_buf_free(&out);

    /* POST /api/v1/sms/send without CSRF -> 403 */
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "POST /api/v1/sms/send HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\nContent-Length: 2\r\n\r\n", sid);
    v5web_parse_request(head, strlen(head), "{}", 2, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "403") != NULL,
          "sms: send without CSRF is 403");
    lg_buf_free(&out);

    /* POST /api/v1/sms/send empty body -> 400 */
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "POST /api/v1/sms/send HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\nContent-Length: 0\r\n\r\n",
             sid, csrf);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "400") != NULL,
          "sms: send empty body is 400");
    lg_buf_free(&out);

    /* POST /api/v1/sms/send valid -> 200 */
    lg_buf_init(&out);
    {
        const char *jb = "{\"to\":\"10086\",\"text\":\"hi\"}";
        snprintf(head, sizeof(head), "POST /api/v1/sms/send HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\nContent-Length: %zu\r\n\r\n",
                 sid, csrf, strlen(jb));
        v5web_parse_request(head, strlen(head), jb, strlen(jb), &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
                  strcmp(sms_last_body, jb) == 0,
              "sms: send passes body and answers 200");
    }
    lg_buf_free(&out);

    /* POST /api/v1/sms/delete valid -> 200 */
    lg_buf_init(&out);
    {
        const char *jb = "{\"indices\":[1]}";
        snprintf(head, sizeof(head), "POST /api/v1/sms/delete HTTP/1.1\r\nHost: gateway\r\n"
                                     "Cookie: v5s=%s\r\nX-V5-CSRF: %s\r\nContent-Length: %zu\r\n\r\n",
                 sid, csrf, strlen(jb));
        v5web_parse_request(head, strlen(head), jb, strlen(jb), &r);
        CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "200") != NULL &&
                  strstr(lg_buf_cstr(&out), "lg6151m.sms.delete.v1") != NULL,
              "sms: delete answers 200");
    }
    lg_buf_free(&out);

    /* Deferred answer (ADR-0034) leaves out empty */
    sms_defer = 1;
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/sms HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && out.len == 0,
          "sms: deferred job leaves response empty for loop");
    lg_buf_free(&out);
    sms_defer = 0;

    /* Wrong method -> 405 */
    lg_buf_init(&out);
    snprintf(head, sizeof(head), "GET /api/v1/sms/send HTTP/1.1\r\nHost: gateway\r\n"
                                 "Cookie: v5s=%s\r\n\r\n", sid);
    parse(head, &r);
    CHECK(v5web_handle(&app, &r, &out, &res) == 0 && strstr(lg_buf_cstr(&out), "405") != NULL,
          "sms: GET on /sms/send is 405");
    lg_buf_free(&out);
}

int main(void)
{
    test_parse();
    test_static();
    test_auth();
    test_throttle_full_table();
    test_handle();
    test_pending();
    test_redirect();
    test_control();
    test_traffic_route();
    test_sms_routes();
    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
