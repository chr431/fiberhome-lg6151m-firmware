/* v5web - the gateway GUI's HTTP decision core.
 *
 * Original code, MIT. This translation unit is pure: it parses a request,
 * decides the answer and builds the bytes, but never opens a file, a socket or
 * a clock. The adapters in upstream.c do the I/O and v5webd.c owns the poll
 * loop, so the host test can judge every branch without a venue.
 *
 * The subset is deliberately narrow (docs/reference/gui-plane.md owns the
 * numbers): HTTP/1.0 and 1.1, GET/HEAD/POST/DELETE, no chunked bodies, no
 * upgrade, no TLS. Anything outside it is refused with a named status, never
 * guessed at.
 */
#ifndef V5WEB_CORE_H
#define V5WEB_CORE_H

#include <stddef.h>

#include "cred.h"
#include "lg_json.h"

#define V5WEB_VERSION "0.3.0"

/* Limits: the same constants the reference doc lists. */
#define V5WEB_MAX_CONN 8
#define V5WEB_HEAD_MAX 8192
#define V5WEB_MAX_HEADERS 48
#define V5WEB_HDR_VALUE_MAX 512
#define V5WEB_BODY_MAX 65536
#define V5WEB_REQ_PER_CONN 128
#define V5WEB_STATIC_MAX (1024 * 1024)
#define V5WEB_JSON_MAX (128 * 1024)
#define V5WEB_PATH_MAX 256
#define V5WEB_SESSIONS 8
#define V5WEB_THROTTLE_SOURCES 8
#define V5WEB_LISTEN_MAX 96
#define V5WEB_SID_HEX 64
#define V5WEB_CSRF_HEX 32
#define V5WEB_STALE_MS 3000
#define V5WEB_REDIRECT_MAX 768
/* A control domain's name: one lowercase letter and up to fifteen more bytes. */
#define V5WEB_DOMAIN_MAX 16
#define V5WEB_IDLE_MS (30 * 60 * 1000)
#define V5WEB_ABS_MS (8 * 60 * 60 * 1000)
#define V5WEB_FAIL_WINDOW_MS 60000
#define V5WEB_FAIL_LIMIT 5
#define V5WEB_FAIL_LOCK_MS 300000
#define V5WEB_GLOBAL_FAIL_LIMIT 30

struct v5web_header {
    char name[32];
    char value[V5WEB_HDR_VALUE_MAX];
};

struct v5web_req {
    int status; /* 0 parsed, else the HTTP status to answer */
    char reason[96];
    char method[8];
    char path[V5WEB_PATH_MAX];
    char query[256];
    const char *body;
    size_t body_len;
    struct v5web_header headers[V5WEB_MAX_HEADERS];
    int nheaders;
    char host[128];
    char sid[V5WEB_SID_HEX + 1];
    char csrf[V5WEB_CSRF_HEX + 1];
};

struct v5web_session {
    int used;
    /* Set when the session was minted while the credential still carried the
     * image default: every API but the password change answers 403 until the
     * operator picks their own. */
    int must_change;
    char sid[V5WEB_SID_HEX + 1];
    char csrf[V5WEB_CSRF_HEX + 1];
    unsigned long long created_ms;
    unsigned long long last_ms;
};

struct v5web_throttle {
    int used;
    char src[64];
    int fails;
    unsigned long long window_ms;
    unsigned long long lock_until_ms;
};

struct v5web_auth {
    int provisioned;
    struct v5cred cred;
    struct v5web_session sessions[V5WEB_SESSIONS];
    struct v5web_throttle sources[V5WEB_THROTTLE_SOURCES];
    unsigned long long failures;
    unsigned long long global_window_ms;
    int global_fails;
};

/* Route outcome: a built response, or a static file main has to stream. */
struct v5web_result {
    int kind; /* 0 = response in out, 1 = static file */
    char static_path[512];
    char ctype[32];
    char etag[40];
    long long size;
};

struct v5web_app;

struct v5web_sources {
    int (*snapshot)(struct v5web_app *app, struct lg_buf *out);
    int (*facts)(struct v5web_app *app, struct lg_buf *out);
    int (*doc)(struct v5web_app *app, const char *src, const char *verb, struct lg_buf *out);
    int (*net)(struct v5web_app *app, struct lg_buf *out);
    int (*dhcp)(struct v5web_app *app, struct lg_buf *out);
    /* The statistics plane (ADR-0035 phase 2): one query answered by the
     * reader daemon. range ("week"|"month") and by ("egress"|"device") have
     * already been checked against the closed sets, so an adapter cannot be
     * talked into a different verb. */
    int (*traffic)(struct v5web_app *app, const char *range, const char *by,
                   struct lg_buf *out);
    int (*forwards)(struct v5web_app *app, struct lg_buf *out);
    /* Replace the overlay: the callback validates and applies it, and
     * answers with its own body and status (200 saved, 400 refused).
     * It may also answer *status = 0 with an empty body: deferred - the
     * adapter forked the engine and parked the connection, and v5webd.c
     * owns the answer when the job lands (ADR-0034). */
    int (*forwards_write)(struct v5web_app *app, const char *body, size_t len,
                          struct lg_buf *out, int *status);
    /* The operator authorized_keys: GET lists it, POST replaces it (validated,
     * 0600 atomic, staged into the dropbear paths). */
    int (*ssh_keys)(struct v5web_app *app, struct lg_buf *out);
    int (*ssh_keys_write)(struct v5web_app *app, const char *body, size_t len,
                          struct lg_buf *out, int *status);
    int (*config)(struct v5web_app *app, struct lg_buf *out);
    int (*config_write)(struct v5web_app *app, const char *body, int reset,
                        struct lg_buf *out, int *status);
    /* The control plane (ADR-0030): the compiled-in domain table and each
     * domain's last result; one domain's view; the apply that stages, checks,
     * renames, applies, verifies and reverts; and the reset that removes the
     * user document. `domain` has already passed v5web_domain_ok.
     * control_post and control_reset may answer *status = 0 with an empty
     * body: deferred - the adapter forked the engine and parked the
     * connection, and v5webd.c owns the answer when the job lands
     * (ADR-0034). */
    int (*control_list)(struct v5web_app *app, struct lg_buf *out);
    int (*control_get)(struct v5web_app *app, const char *domain, struct lg_buf *out,
                       int *status);
    int (*control_post)(struct v5web_app *app, const char *domain, const char *body,
                        size_t len, struct lg_buf *out, int *status);
    int (*control_reset)(struct v5web_app *app, const char *domain, struct lg_buf *out,
                         int *status);
    /* POST /api/v1/control/<domain>/confirm {"keep":true|false} (ADR-0055): keep
     * a trial, or undo it. The route has split the name before "/confirm" and
     * it has passed v5web_domain_ok. The engine's own status and body are
     * passed through (200 kept, 409 no trial, 400 a body that is not the
     * contract's); it answers in the serve loop, so it never defers. */
    int (*control_confirm)(struct v5web_app *app, const char *domain, const char *body,
                           size_t len, struct lg_buf *out, int *status);
    /* POST /api/v1/system/reboot: answered 202 here, acted on by the poll loop. */
    int (*system_reboot)(struct v5web_app *app, struct lg_buf *out, int *status);
    int (*services)(struct v5web_app *app, struct lg_buf *out);
    int (*service_action)(struct v5web_app *app, const char *unit, const char *action,
                          struct lg_buf *out, int *status);
    int (*logs)(struct v5web_app *app, const char *file, int n, struct lg_buf *out, int *status);
    int (*incidents)(struct v5web_app *app, int n, struct lg_buf *out);
    int (*render)(struct v5web_app *app, const char *body, const char *src,
                  struct lg_buf *out, int *status);
    /* Persist a serialized credential record (0600, atomic). 0 ok. */
    int (*cred_store)(struct v5web_app *app, const char *text, size_t len, int *status);
    /* SMS over v5modemd: list inbox, send one message, delete slots.
     * Any of the three may answer *status = 0 with an empty body: deferred
     * (ADR-0034), parked on the connection until the forked job answers. */
    int (*sms_list)(struct v5web_app *app, struct lg_buf *out, int *status);
    int (*sms_send)(struct v5web_app *app, const char *body, size_t len,
                    struct lg_buf *out, int *status);
    int (*sms_delete)(struct v5web_app *app, const char *body, size_t len,
                      struct lg_buf *out, int *status);
};

struct v5web_app {
    const char *www;
    const char *hostname; /* the box's own name; IP literals are always allowed */
    const char *peer;     /* caller's address, for the throttle and the audit */
    struct v5web_auth *auth;
    struct v5web_sources src;
    void *ctx;
    unsigned long long now_ms;
    int keep_alive;
    /* 1 when the connection arrived over TLS: the answer then carries HSTS and
     * the session cookie is Secure. Both modes are real - cleartext is the
     * default plane and TLS is the opt-in one (ADR-0039) - so this flag is what
     * tells the two answers apart, and HSTS and `Secure` follow it rather than
     * a build-time assumption. */
    int tls;
    /* The port the TLS listener bound, so a redirect names the right one; 443
     * (and 0, "unknown") is left out of the Location. */
    int tls_port;
    char csrf[V5WEB_CSRF_HEX + 1];
};

/* --- parsing ---------------------------------------------------------- */
/* head is the request head including the terminating CRLF CRLF. */
int v5web_parse_request(const char *head, size_t head_len, const char *body,
                        size_t body_len, struct v5web_req *r);
const char *v5web_header_get(const struct v5web_req *r, const char *name);
int v5web_method_is_mutating(const char *method);

/* --- auth ------------------------------------------------------------- */
void v5web_auth_init(struct v5web_auth *a);
/* mode rule: regular file, no group/other bits, and uid 0 when we are root.
 * The record is parsed by cred.c; this only owns the file's mode and size. */
int v5web_cred_load(const char *path, struct v5web_auth *a, char *err, size_t errsz);
/* 0 minted (a must_change session still mints one), 401 wrong, 429 locked,
 * 503 no credential. */
int v5web_login(struct v5web_auth *a, const char *pw, size_t pwlen, const char *src,
                unsigned long long now_ms, char *sid, size_t sidsz, char *csrf,
                size_t csrfsz, char *err, size_t errsz);
/* Validate the current password and build the replacement record; the caller
 * persists it and only then adopts it. 0 ok, 400 policy, 403 wrong current,
 * 429 locked. */
int v5web_change_password(struct v5web_auth *a, const char *sid, const char *cur,
                          size_t curlen, const char *next, size_t nextlen, const char *src,
                          unsigned long long now_ms,
                          const unsigned char salt[V5CRED_SALT_BYTES], struct v5cred *out,
                          char *err, size_t errsz);
/* Keep one session (the caller's) and clear its pending flag; drop the rest. */
void v5web_sessions_keep(struct v5web_auth *a, const char *sid);
/* 1 while the stored credential still asks for a change. */
int v5web_must_change(const struct v5web_auth *a);
void v5web_logout(struct v5web_auth *a, const char *sid);
struct v5web_session *v5web_session_find(struct v5web_auth *a, const char *sid,
                                         unsigned long long now_ms);
/* 0 ok, else the HTTP status to answer (401 unauthenticated, 403 csrf, 429 throttled). */
int v5web_authorize(struct v5web_auth *a, const struct v5web_req *r,
                    unsigned long long now_ms, char *detail, size_t detailsz);
void v5web_sessions_drop_all(struct v5web_auth *a);
int v5web_session_count(const struct v5web_auth *a);
void v5web_random_hex(char *out, size_t outsz, size_t bytes);
/* 0 filled, -1 no entropy. */
int v5web_random_bytes(void *out, size_t n);

/* --- responses -------------------------------------------------------- */
const char *v5web_status_text(int status);
void v5web_head(struct lg_buf *b, int status, const char *ctype, size_t len,
                int no_store, const char *etag, int keep_alive, int tls);
/* The same head with up to two extra header lines (Location, Allow). A value
 * carrying a control byte is dropped, never written: a header is a line. */
void v5web_head_extra(struct lg_buf *b, int status, const char *ctype, size_t len,
                      int no_store, const char *etag, int keep_alive, int tls,
                      const char *h1, const char *v1, const char *h2, const char *v2);
void v5web_error(struct lg_buf *body, const char *code, const char *msg, int retry_s);
/* Resolve a request path under www. 0 ok (out + ctype), -1 refused (reason). */
int v5web_static_path(const char *www, const char *req_path, char *out, size_t outsz,
                      const char **ctype, char *reason, size_t reasonsz);
int v5web_etag_for(const char *path, long long size, long long mtime_s, char *out,
                   size_t outsz);

/* --- the decision ----------------------------------------------------- */
int v5web_handle(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out,
                 struct v5web_result *res);

/* --- the cleartext redirect (ADR-0029) --------------------------------- */
/* Port 80 answers exactly one thing: a 308 to the TLS listener, and never a
 * body. Builds the whole answer into out (<= outsz) and returns its length
 * (0 when it did not fit); *status is the status decided - 308, or 400/405/421/
 * 414 for a request that gets no redirect. Pure: no clock, no socket. */
size_t v5web_redirect_answer(struct v5web_app *app, const struct v5web_req *r,
                             char *out, size_t outsz, int *status);

/* Query parameter helper: value of name in r->query, URL-decoded. 0 when present. */
int v5web_query_get(const struct v5web_req *r, const char *name, char *out, size_t outsz);

/* 1 when name is a domain name this plane can carry: a lowercase letter, then
 * up to V5WEB_DOMAIN_MAX-1 of [a-z0-9_-]. Anything else is a 404, not a guess:
 * the table is compiled in and a name is never resolved against the disk. */
int v5web_domain_ok(const char *name);

#endif /* V5WEB_CORE_H */
