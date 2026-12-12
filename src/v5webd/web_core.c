/* v5web - the gateway GUI's HTTP decision core (pure: no I/O, no clock). */
#define _POSIX_C_SOURCE 200809L
#include "web_core.h"

#include "lg_util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CSP_HEADER \
    "Content-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self'; " \
    "img-src 'self' data:; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'\r\n"

static const char *const k_ctype_json = "application/json";

const char *v5web_status_text(int status)
{
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 304: return "Not Modified";
    case 308: return "Permanent Redirect";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 421: return "Misdirected Request";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 414: return "URI Too Long";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    case 505: return "HTTP Version Not Supported";
    default: return "Error";
    }
}

static int append(struct lg_buf *b, const char *data, size_t len)
{
    if (len == 0) {
        return 0;
    }
    if (lg_buf_reserve(b, len) != 0) {
        return -1;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = '\0';
    return 0;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int v5web_random_bytes(void *out, size_t n)
{
    if (n == 0) {
        return 0;
    }
    if (out == NULL || n > (size_t)INT_MAX) {
        return -1;
    }
    return RAND_bytes((unsigned char *)out, (int)n) == 1 ? 0 : -1;
}

void v5web_random_hex(char *out, size_t outsz, size_t bytes)
{
    unsigned char raw[64];

    if (outsz == 0) {
        return;
    }
    out[0] = '\0';
    if (bytes > sizeof(raw)) {
        bytes = sizeof(raw);
    }
    /* Fail closed: an unpredictable id is the whole of a session. */
    if (v5web_random_bytes(raw, bytes) != 0) {
        return;
    }
    for (size_t i = 0; i < bytes && (i * 2 + 2) < outsz; i++) {
        static const char hex[] = "0123456789abcdef";
        out[i * 2] = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 0x0f];
        out[i * 2 + 2] = '\0';
    }
}

/* ---- parsing --------------------------------------------------------- */

static int pct_decode(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    for (size_t i = 0; in[i] != '\0'; i++) {
        int c = (unsigned char)in[i];
        if (c == '%') {
            int hi = hexval((unsigned char)in[i + 1]);
            int lo = hi < 0 ? -1 : hexval((unsigned char)in[i + 2]);
            if (hi < 0 || lo < 0) {
                return -1;
            }
            c = (hi << 4) | lo;
            i += 2;
            if (c == 0) {
                return -1;
            }
        }
        if (o + 1 >= outsz) {
            return -1;
        }
        out[o++] = (char)c;
    }
    out[o] = '\0';
    return 0;
}

static int path_is_safe(const char *path)
{
    if (path[0] != '/' || path[1] == '/') {
        return 0;
    }
    for (const char *p = path; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7f || c == '\\') {
            return 0;
        }
    }
    /* No dot-dot segment, in any encoding the decoder can produce. */
    const char *p = path;
    while ((p = strstr(p, "..")) != NULL) {
        int left_ok = (p == path) || (p[-1] == '/');
        int right_ok = (p[2] == '\0') || (p[2] == '/');
        if (left_ok && right_ok) {
            return 0;
        }
        p += 2;
    }
    return 1;
}

static void lower_copy(char *dst, size_t dstsz, const char *src)
{
    size_t i = 0;
    for (; src[i] != '\0' && i + 1 < dstsz; i++) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[i] = '\0';
}

const char *v5web_header_get(const struct v5web_req *r, const char *name)
{
    char want[32];
    lower_copy(want, sizeof(want), name);
    for (int i = 0; i < r->nheaders; i++) {
        if (strcmp(r->headers[i].name, want) == 0) {
            return r->headers[i].value;
        }
    }
    return NULL;
}

int v5web_method_is_mutating(const char *method)
{
    return strcmp(method, "POST") == 0 || strcmp(method, "DELETE") == 0 ||
           strcmp(method, "PUT") == 0;
}

static int parse_cookie_sid(const char *cookie, char *sid, size_t sidsz, char *csrf,
                            size_t csrfsz)
{
    const char *p = cookie;
    sid[0] = '\0';
    csrf[0] = '\0';
    while (p != NULL && *p != '\0') {
        const char *semi = strchr(p, ';');
        size_t len = semi != NULL ? (size_t)(semi - p) : strlen(p);
        while (len > 0 && *p == ' ') {
            p++;
            len--;
        }
        if (len > 5 && strncmp(p, "v5s=", 4) == 0) {
            size_t n = len - 4;
            if (n >= sidsz) {
                n = sidsz - 1;
            }
            memcpy(sid, p + 4, n);
            sid[n] = '\0';
        }
        if (semi == NULL) {
            break;
        }
        p = semi + 1;
    }
    (void)csrf;
    (void)csrfsz;
    return 0;
}

int v5web_parse_request(const char *head, size_t head_len, const char *body,
                        size_t body_len, struct v5web_req *r)
{
    size_t off = 0;
    const char *line_end;
    size_t line_len;
    char line[V5WEB_HEAD_MAX];
    int http_minor = 1;
    long long content_length = 0;
    int have_cl = 0, have_te = 0, have_host = 0;

    memset(r, 0, sizeof(*r));
    r->body = body;
    r->body_len = body_len;
    if (head_len == 0 || head_len >= sizeof(line)) {
        r->status = 431;
        snprintf(r->reason, sizeof(r->reason), "head too large");
        return -1;
    }

    /* request line */
    line_end = memchr(head, '\n', head_len);
    if (line_end == NULL) {
        r->status = 400;
        snprintf(r->reason, sizeof(r->reason), "no request line");
        return -1;
    }
    line_len = (size_t)(line_end - head);
    if (line_len == 0 || line_len >= sizeof(line)) {
        r->status = 400;
        snprintf(r->reason, sizeof(r->reason), "bad request line");
        return -1;
    }
    memcpy(line, head, line_len);
    line[line_len] = '\0';
    if (line_len > 0 && line[line_len - 1] == '\r') {
        line[line_len - 1] = '\0';
    }
    {
        char *sp1 = strchr(line, ' ');
        char *sp2 = sp1 != NULL ? strchr(sp1 + 1, ' ') : NULL;
        if (sp1 == NULL || sp2 == NULL) {
            r->status = 400;
            snprintf(r->reason, sizeof(r->reason), "malformed request line");
            return -1;
        }
        *sp1 = '\0';
        *sp2 = '\0';
        if (strlen(line) >= sizeof(r->method)) {
            r->status = 405;
            snprintf(r->reason, sizeof(r->reason), "method too long");
            return -1;
        }
        snprintf(r->method, sizeof(r->method), "%.*s", (int)(sizeof(r->method) - 1), line);
        {
            char *target = sp1 + 1;
            char *q = strchr(target, '?');
            char raw_path[V5WEB_PATH_MAX * 3];
            if (q != NULL) {
                *q = '\0';
                snprintf(r->query, sizeof(r->query), "%s", q + 1);
            }
            if (strlen(target) >= sizeof(raw_path)) {
                r->status = 414;
                snprintf(r->reason, sizeof(r->reason), "target too long");
                return -1;
            }
            snprintf(raw_path, sizeof(raw_path), "%s", target);
            if (pct_decode(raw_path, r->path, sizeof(r->path)) != 0 ||
                !path_is_safe(r->path)) {
                r->status = 400;
                snprintf(r->reason, sizeof(r->reason), "bad path");
                return -1;
            }
        }
        {
            const char *ver = sp2 + 1;
            if (strncmp(ver, "HTTP/1.", 7) != 0) {
                r->status = 505;
                snprintf(r->reason, sizeof(r->reason), "unsupported version");
                return -1;
            }
            http_minor = ver[7] == '0' ? 0 : 1;
        }
    }
    if (strcmp(r->method, "GET") != 0 && strcmp(r->method, "HEAD") != 0 &&
        strcmp(r->method, "POST") != 0 && strcmp(r->method, "DELETE") != 0) {
        r->status = 405;
        snprintf(r->reason, sizeof(r->reason), "method");
        return -1;
    }

    /* headers */
    off = (size_t)(line_end - head) + 1;
    while (off < head_len) {
        char *colon;
        const char *eol = memchr(head + off, '\n', head_len - off);
        size_t llen;
        char hline[V5WEB_HDR_VALUE_MAX + 64];
        if (eol == NULL) {
            r->status = 400;
            snprintf(r->reason, sizeof(r->reason), "truncated headers");
            return -1;
        }
        {
            const char *hstart = head + off;
            llen = (size_t)(eol - hstart);
            off = (size_t)(eol - head) + 1;
            if (llen > 0 && hstart[llen - 1] == '\r') {
                llen--; /* the CR is part of the terminator, not the line */
            }
            if (llen == 0) {
                break; /* end of head */
            }
            if (llen >= sizeof(hline)) {
                r->status = 431;
                snprintf(r->reason, sizeof(r->reason), "header line too long");
                return -1;
            }
            memcpy(hline, hstart, llen);
            hline[llen] = '\0';
        }
        if (llen > 0 && (hline[0] == ' ' || hline[0] == '\t')) {
            r->status = 400;
            snprintf(r->reason, sizeof(r->reason), "obsolete line folding");
            return -1;
        }
        colon = strchr(hline, ':');
        if (colon == NULL || colon == hline) {
            r->status = 400;
            snprintf(r->reason, sizeof(r->reason), "malformed header");
            return -1;
        }
        *colon = '\0';
        {
            const char *value = colon + 1;
            while (*value == ' ' || *value == '\t') {
                value++;
            }
            if (strlen(value) >= sizeof(r->headers[0].value)) {
                r->status = 431;
                snprintf(r->reason, sizeof(r->reason), "header value too long");
                return -1;
            }
            if (r->nheaders >= V5WEB_MAX_HEADERS) {
                r->status = 431;
                snprintf(r->reason, sizeof(r->reason), "too many headers");
                return -1;
            }
            lower_copy(r->headers[r->nheaders].name, sizeof(r->headers[0].name), hline);
            snprintf(r->headers[r->nheaders].value, sizeof(r->headers[0].value), "%s", value);
            r->nheaders++;
            if (strcmp(r->headers[r->nheaders - 1].name, "content-length") == 0) {
                if (have_cl && content_length >= 0) {
                    char *end = NULL;
                    long long v = strtoll(value, &end, 10);
                    if (end == value || *end != '\0' || v < 0) {
                        r->status = 400;
                        snprintf(r->reason, sizeof(r->reason), "bad content-length");
                        return -1;
                    }
                    if (v != content_length) {
                        r->status = 400;
                        snprintf(r->reason, sizeof(r->reason), "conflicting content-length");
                        return -1;
                    }
                }
                content_length = strtoll(value, NULL, 10);
                have_cl = 1;
            } else if (strcmp(r->headers[r->nheaders - 1].name, "transfer-encoding") == 0) {
                have_te = 1;
            } else if (strcmp(r->headers[r->nheaders - 1].name, "host") == 0) {
                have_host = 1;
            }
        }
    }

    if (have_te) {
        /* No chunked decoding, ever: refuse rather than guess a body length. */
        r->status = 411;
        snprintf(r->reason, sizeof(r->reason), "transfer-encoding not supported");
        return -1;
    }
    if (have_cl && content_length > V5WEB_BODY_MAX) {
        r->status = 413;
        snprintf(r->reason, sizeof(r->reason), "body too large");
        return -1;
    }
    if (have_cl && (size_t)content_length != body_len) {
        r->status = 400;
        snprintf(r->reason, sizeof(r->reason), "body length mismatch");
        return -1;
    }
    if (http_minor == 1 && !have_host) {
        r->status = 400;
        snprintf(r->reason, sizeof(r->reason), "missing host");
        return -1;
    }
    {
        const char *host = v5web_header_get(r, "host");
        if (host == NULL) {
            host = "";
        }
        snprintf(r->host, sizeof(r->host), "%s", host);
    }
    {
        const char *cookie = v5web_header_get(r, "cookie");
        if (cookie != NULL) {
            (void)parse_cookie_sid(cookie, r->sid, sizeof(r->sid), r->csrf, sizeof(r->csrf));
        }
        {
            const char *x = v5web_header_get(r, "x-v5-csrf");
            if (x != NULL) {
                snprintf(r->csrf, sizeof(r->csrf), "%s", x);
            }
        }
    }
    return 0;
}

int v5web_query_get(const struct v5web_req *r, const char *name, char *out, size_t outsz)
{
    const char *p = r->query;
    size_t want = strlen(name);
    out[0] = '\0';
    while (p != NULL && *p != '\0') {
        const char *amp = strchr(p, '&');
        size_t len = amp != NULL ? (size_t)(amp - p) : strlen(p);
        if (len > want && strncmp(p, name, want) == 0 && p[want] == '=') {
            char raw[512];
            size_t n = len - want - 1;
            if (n >= sizeof(raw)) {
                return -1;
            }
            memcpy(raw, p + want + 1, n);
            raw[n] = '\0';
            return pct_decode(raw, out, outsz) == 0 ? 0 : -1;
        }
        p = amp != NULL ? amp + 1 : NULL;
    }
    return -1;
}

/* ---- auth ------------------------------------------------------------ */

void v5web_auth_init(struct v5web_auth *a)
{
    memset(a, 0, sizeof(*a));
}

int v5web_cred_load(const char *path, struct v5web_auth *a, char *err, size_t errsz)
{
    char buf[V5CRED_FILE_MAX];
    size_t len = 0;
    struct stat st;
    char perr[96];

    a->provisioned = 0;
    memset(&a->cred, 0, sizeof(a->cred));
    if (stat(path, &st) != 0) {
        snprintf(err, errsz, "no credential at %s", path);
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        snprintf(err, errsz, "the credential is not a regular file");
        return -1;
    }
    if ((st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        snprintf(err, errsz, "credential mode %04o is wider than 0600",
                 (unsigned)st.st_mode & 07777);
        return -1;
    }
    if (geteuid() == 0 && st.st_uid != 0) {
        snprintf(err, errsz, "the credential is not owned by root");
        return -1;
    }
    if (lg_read_file(path, buf, sizeof(buf), &len) != 0) {
        snprintf(err, errsz, "the credential is unreadable");
        return -1;
    }
    if (v5cred_parse(buf, len, &a->cred, perr, sizeof(perr)) != 0) {
        snprintf(err, errsz, "%s", perr);
        return -1;
    }
    a->provisioned = 1;
    return 0;
}

/* The table is bounded (8 sources), and an unseen source arriving when it
 * is full must not slip the per-source lock the way a NULL return did
 * (audit A24): a LAN-side attacker with more addresses than slots was
 * exempt from per-source lockout - fail-open. Evict the least relevant
 * unlocked slot (oldest fail window; a used-but-never-failed slot has
 * window_ms 0 and goes first). Only an all-locked table still returns
 * NULL, and there it means "assume locked", not "assume free". */
static struct v5web_throttle *throttle_slot(struct v5web_auth *a, const char *src,
                                            unsigned long long now_ms)
{
    struct v5web_throttle *free_slot = NULL;
    struct v5web_throttle *stale_slot = NULL;
    for (int i = 0; i < V5WEB_THROTTLE_SOURCES; i++) {
        struct v5web_throttle *s = &a->sources[i];
        if (s->used && strcmp(s->src, src) == 0) {
            return s;
        }
        if (!s->used) {
            if (free_slot == NULL) {
                free_slot = s;
            }
            continue;
        }
        if (s->lock_until_ms <= now_ms &&
            (stale_slot == NULL || s->window_ms < stale_slot->window_ms)) {
            stale_slot = s;
        }
    }
    struct v5web_throttle *pick = free_slot != NULL ? free_slot : stale_slot;
    if (pick != NULL) {
        memset(pick, 0, sizeof(*pick));
        pick->used = 1;
        snprintf(pick->src, sizeof(pick->src), "%s", src);
    }
    return pick;
}

static int throttle_locked(struct v5web_auth *a, const char *src, unsigned long long now_ms)
{
    struct v5web_throttle *t = throttle_slot(a, src, now_ms);
    if (t == NULL) {
        return 1; /* every slot locked: an unknown source fails closed */
    }
    return t->lock_until_ms > now_ms;
}

static void throttle_fail(struct v5web_auth *a, const char *src, unsigned long long now_ms)
{
    struct v5web_throttle *t = throttle_slot(a, src, now_ms);
    a->failures++;
    if (now_ms - a->global_window_ms > V5WEB_FAIL_WINDOW_MS) {
        a->global_window_ms = now_ms;
        a->global_fails = 0;
    }
    a->global_fails++;
    if (t == NULL) {
        return;
    }
    if (now_ms - t->window_ms > V5WEB_FAIL_WINDOW_MS) {
        t->window_ms = now_ms;
        t->fails = 0;
    }
    t->fails++;
    if (t->fails >= V5WEB_FAIL_LIMIT || a->global_fails >= V5WEB_GLOBAL_FAIL_LIMIT) {
        t->lock_until_ms = now_ms + V5WEB_FAIL_LOCK_MS;
        t->fails = 0;
        t->window_ms = now_ms;
    }
}

static void throttle_clear(struct v5web_auth *a, const char *src)
{
    /* 0 keeps every locked slot locked: clearing is never an eviction. */
    struct v5web_throttle *t = throttle_slot(a, src, 0);
    if (t != NULL) {
        t->fails = 0;
        t->lock_until_ms = 0;
    }
}

int v5web_login(struct v5web_auth *a, const char *pw, size_t pwlen, const char *src,
                unsigned long long now_ms, char *sid, size_t sidsz, char *csrf,
                size_t csrfsz, char *err, size_t errsz)
{
    struct v5web_session *slot = NULL;

    if (!a->provisioned) {
        snprintf(err, errsz, "unprovisioned");
        return 503;
    }
    if (throttle_locked(a, src, now_ms)) {
        snprintf(err, errsz, "locked out");
        return 429;
    }
    /* The length gate is cheap and runs before the KDF; it leaks only that a
     * 200-byte guess was 200 bytes. */
    if (pw == NULL || pwlen == 0 || pwlen > V5CRED_PW_MAX ||
        !v5cred_verify(&a->cred, pw, pwlen)) {
        throttle_fail(a, src, now_ms);
        snprintf(err, errsz, "wrong password");
        return 401;
    }
    throttle_clear(a, src);
    for (int i = 0; i < V5WEB_SESSIONS; i++) {
        if (!a->sessions[i].used) {
            slot = &a->sessions[i];
            break;
        }
        if (slot == NULL || a->sessions[i].last_ms < slot->last_ms) {
            slot = &a->sessions[i];
        }
    }
    if (slot == NULL) {
        snprintf(err, errsz, "no session slot");
        return 500;
    }
    memset(slot, 0, sizeof(*slot));
    v5web_random_hex(slot->sid, sizeof(slot->sid), 32);
    v5web_random_hex(slot->csrf, sizeof(slot->csrf), 16);
    if (slot->sid[0] == '\0' || slot->csrf[0] == '\0') {
        snprintf(err, errsz, "no entropy");
        return 500;
    }
    slot->used = 1;
    slot->must_change = a->cred.must_change;
    slot->created_ms = now_ms;
    slot->last_ms = now_ms;
    snprintf(sid, sidsz, "%s", slot->sid);
    snprintf(csrf, csrfsz, "%s", slot->csrf);
    return 0;
}

int v5web_change_password(struct v5web_auth *a, const char *sid, const char *cur, size_t curlen,
                          const char *next, size_t nextlen, const char *src,
                          unsigned long long now_ms,
                          const unsigned char salt[V5CRED_SALT_BYTES], struct v5cred *out,
                          char *err, size_t errsz)
{
    if (v5web_session_find(a, sid, now_ms) == NULL) {
        snprintf(err, errsz, "unauthenticated");
        return 401;
    }
    if (throttle_locked(a, src, now_ms)) {
        snprintf(err, errsz, "locked out");
        return 429;
    }
    if (cur == NULL || curlen == 0 || curlen > V5CRED_PW_MAX ||
        !v5cred_verify(&a->cred, cur, curlen)) {
        throttle_fail(a, src, now_ms);
        snprintf(err, errsz, "the current password is wrong");
        return 403;
    }
    throttle_clear(a, src);
    if (v5cred_policy(next, nextlen, err, errsz) != 0) {
        return 400;
    }
    if (v5cred_verify(&a->cred, next, nextlen)) {
        snprintf(err, errsz, "the new password is the current one");
        return 400;
    }
    if (v5cred_make(out, next, nextlen, 0, salt, now_ms) != 0) {
        snprintf(err, errsz, "could not build the record");
        return 500;
    }
    return 0;
}

void v5web_sessions_keep(struct v5web_auth *a, const char *sid)
{
    for (int i = 0; i < V5WEB_SESSIONS; i++) {
        struct v5web_session *s = &a->sessions[i];
        if (!s->used) {
            continue;
        }
        if (strcmp(s->sid, sid) == 0) {
            s->must_change = 0;
        } else {
            memset(s, 0, sizeof(*s));
        }
    }
}

int v5web_must_change(const struct v5web_auth *a)
{
    return a->provisioned && a->cred.must_change;
}

void v5web_logout(struct v5web_auth *a, const char *sid)
{
    for (int i = 0; i < V5WEB_SESSIONS; i++) {
        if (a->sessions[i].used && strcmp(a->sessions[i].sid, sid) == 0) {
            memset(&a->sessions[i], 0, sizeof(a->sessions[i]));
        }
    }
}

void v5web_sessions_drop_all(struct v5web_auth *a)
{
    memset(a->sessions, 0, sizeof(a->sessions));
}

int v5web_session_count(const struct v5web_auth *a)
{
    int n = 0;
    for (int i = 0; i < V5WEB_SESSIONS; i++) {
        if (a->sessions[i].used) {
            n++;
        }
    }
    return n;
}

struct v5web_session *v5web_session_find(struct v5web_auth *a, const char *sid,
                                         unsigned long long now_ms)
{
    if (sid == NULL || sid[0] == '\0') {
        return NULL;
    }
    for (int i = 0; i < V5WEB_SESSIONS; i++) {
        struct v5web_session *s = &a->sessions[i];
        if (!s->used || strcmp(s->sid, sid) != 0) {
            continue;
        }
        /* The elapsed windows are computed as signed comparisons, because this
         * box steps its clock backwards when SNTP corrects it: an unsigned
         * subtraction across the step reads as "eight million hours idle" and
         * would kill every session on the next request - measured 2026-11-19 in
         * the host suite, where a re-login stamped later than the "now" passed
         * to the next call. A backwards step freezes a session's age instead of
         * shortening its life; the idle window restarts from the new "now". */
        if (now_ms < s->last_ms) {
            s->last_ms = now_ms;
        }
        if ((now_ms >= s->last_ms && now_ms - s->last_ms > V5WEB_IDLE_MS) ||
            (now_ms >= s->created_ms && now_ms - s->created_ms > V5WEB_ABS_MS)) {
            memset(s, 0, sizeof(*s));
            return NULL;
        }
        s->last_ms = now_ms;
        return s;
    }
    return NULL;
}

int v5web_authorize(struct v5web_auth *a, const struct v5web_req *r,
                    unsigned long long now_ms, char *detail, size_t detailsz)
{
    struct v5web_session *s = v5web_session_find(a, r->sid, now_ms);
    if (s == NULL) {
        snprintf(detail, detailsz, "unauthenticated");
        return 401;
    }
    if (v5web_method_is_mutating(r->method)) {
        if (r->csrf[0] == '\0' || strlen(r->csrf) != V5WEB_CSRF_HEX ||
            CRYPTO_memcmp(r->csrf, s->csrf, V5WEB_CSRF_HEX) != 0) {
            snprintf(detail, detailsz, "csrf token missing or wrong");
            return 403;
        }
    }
    snprintf(detail, detailsz, "%s", s->sid);
    return 0;
}

/* ---- responses ------------------------------------------------------- */

/* A header value is one line: anything with a control byte is dropped, never
 * written. The callers only pass values they built (a 308 Location, an Allow
 * list), so this is the belt under the braces. */
static int header_value_ok(const char *v)
{
    if (v == NULL) {
        return 0;
    }
    for (const char *p = v; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7f) {
            return 0;
        }
    }
    return 1;
}

void v5web_head_extra(struct lg_buf *b, int status, const char *ctype, size_t len,
                      int no_store, const char *etag, int keep_alive, int tls,
                      const char *h1, const char *v1, const char *h2, const char *v2)
{
    lg_buf_putf(b, "HTTP/1.1 %d %s\r\n", status, v5web_status_text(status));
    lg_buf_putf(b, "Server: v5webd/%s\r\n", V5WEB_VERSION);
    lg_buf_putf(b, "Content-Type: %s\r\n", ctype != NULL ? ctype : "text/plain");
    lg_buf_putf(b, "Content-Length: %zu\r\n", len);
    if (h1 != NULL && header_value_ok(v1)) {
        lg_buf_putf(b, "%s: %s\r\n", h1, v1);
    }
    if (h2 != NULL && header_value_ok(v2)) {
        lg_buf_putf(b, "%s: %s\r\n", h2, v2);
    }
    lg_buf_puts(b, no_store ? "Cache-Control: no-store\r\n"
                            : "Cache-Control: max-age=0, must-revalidate\r\n");
    lg_buf_puts(b, "X-Content-Type-Options: nosniff\r\n");
    lg_buf_puts(b, "Referrer-Policy: no-referrer\r\n");
    lg_buf_puts(b, CSP_HEADER);
    if (tls) {
        lg_buf_puts(b, "Strict-Transport-Security: max-age=31536000\r\n");
    }
    if (etag != NULL && etag[0] != '\0') {
        lg_buf_putf(b, "ETag: %s\r\n", etag);
    }
    lg_buf_puts(b, keep_alive ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n");
}

void v5web_head(struct lg_buf *b, int status, const char *ctype, size_t len,
                int no_store, const char *etag, int keep_alive, int tls)
{
    v5web_head_extra(b, status, ctype, len, no_store, etag, keep_alive, tls,
                     NULL, NULL, NULL, NULL);
}

void v5web_error(struct lg_buf *body, const char *code, const char *msg, int retry_s)
{
    lg_buf_putf(body, "{\"schema\":\"v5.web.error.v1\",\"error\":{\"code\":\"%s\",\"message\":", code);
    lg_buf_put_json_string(body, msg != NULL ? msg : "");
    if (retry_s > 0) {
        lg_buf_putf(body, ",\"retry_after_s\":%d", retry_s);
    }
    lg_buf_puts(body, "}}");
}

int v5web_etag_for(const char *path, long long size, long long mtime_s, char *out,
                   size_t outsz)
{
    unsigned long h = 5381;
    for (const char *p = path; *p != '\0'; p++) {
        h = ((h << 5) + h) ^ (unsigned long)(unsigned char)*p;
    }
    return snprintf(out, outsz, "\"%08lx-%llx-%llx\"", h & 0xffffffffUL,
                    (unsigned long long)size, (unsigned long long)mtime_s);
}

/* ---- static files ---------------------------------------------------- */

static const char *ctype_for(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL) {
        return NULL;
    }
    if (strcmp(dot, ".html") == 0) return "text/html; charset=utf-8";
    if (strcmp(dot, ".js") == 0) return "text/javascript; charset=utf-8";
    if (strcmp(dot, ".css") == 0) return "text/css; charset=utf-8";
    if (strcmp(dot, ".svg") == 0) return "image/svg+xml";
    if (strcmp(dot, ".json") == 0) return "application/json";
    if (strcmp(dot, ".txt") == 0) return "text/plain; charset=utf-8";
    return NULL;
}

int v5web_static_path(const char *www, const char *req_path, char *out, size_t outsz,
                      const char **ctype, char *reason, size_t reasonsz)
{
    const char *rel;
    char decoded[V5WEB_PATH_MAX];

    if (www == NULL || www[0] == '\0') {
        snprintf(reason, reasonsz, "no document root");
        return -1;
    }
    if (req_path[0] != '/') {
        snprintf(reason, reasonsz, "path is not absolute");
        return -1;
    }
    rel = strcmp(req_path, "/") == 0 ? "index.html" : req_path + 1;
    if (rel[0] == '\0' || strlen(rel) > 200) {
        snprintf(reason, reasonsz, "path length");
        return -1;
    }
    if (strchr(rel, '\\') != NULL || strstr(rel, "..") != NULL) {
        snprintf(reason, reasonsz, "path traversal");
        return -1;
    }
    for (const char *p = rel; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7f) {
            snprintf(reason, reasonsz, "path control byte");
            return -1;
        }
    }
    *ctype = ctype_for(rel);
    if (*ctype == NULL) {
        snprintf(reason, reasonsz, "extension not served");
        return -1;
    }
    snprintf(decoded, sizeof(decoded), "%s", rel);
    if (snprintf(out, outsz, "%s/%s", www, decoded) >= (int)outsz) {
        snprintf(reason, reasonsz, "path too long");
        return -1;
    }
    return 0;
}

/* ---- routing --------------------------------------------------------- */

/* An address literal is what a browser sends when the operator typed an
 * address; a name that is not the box's own is the rebinding case, refused.
 * Parsed, not pattern-matched: the character count this replaced accepted
 * 999.1.1.1 and refused every IPv6 literal whose first character was a-f -
 * including fd00:9::1, the box's own ULA (measured on the box 2026-11-19:
 * Host [fd00:9::1] answered 421, Host [::1] answered 401). */
static int host_is_ip_literal(const char *host)
{
    unsigned char buf[16];

    if (host == NULL || host[0] == '\0') {
        return 0;
    }
    return inet_pton(AF_INET, host, buf) == 1 || inet_pton(AF_INET6, host, buf) == 1;
}

static int host_ok(const struct v5web_app *app, const struct v5web_req *r)
{
    char host[128];
    size_t n = 0;
    const char *p = r->host;

    if (r->host[0] == '\0') {
        return 0;
    }
    if (p[0] == '[') {
        const char *close = strchr(p, ']');
        if (close == NULL) {
            return 0;
        }
        n = (size_t)(close - p - 1);
        if (n >= sizeof(host)) {
            return 0;
        }
        memcpy(host, p + 1, n);
        host[n] = '\0';
    } else {
        const char *colon = strchr(p, ':');
        n = colon != NULL ? (size_t)(colon - p) : strlen(p);
        if (n >= sizeof(host)) {
            return 0;
        }
        memcpy(host, p, n);
        host[n] = '\0';
    }
    if (strcmp(host, "localhost") == 0) {
        return 1;
    }
    if (app->hostname != NULL && app->hostname[0] != '\0' &&
        strcasecmp(host, app->hostname) == 0) {
        return 1;
    }
    if (strcasecmp(host, "v5-gateway") == 0) {
        return 1;
    }
    return host_is_ip_literal(host);
}

/* ---- the cleartext redirect (ADR-0029) -------------------------------- */

/* 308 with the target URL, or the status that explains why this request gets
 * none. The port on the Host is dropped: a browser that sent :80 would come
 * straight back here. */
static int redirect_target(const struct v5web_app *app, const struct v5web_req *r,
                           char *loc, size_t locsz)
{
    char host[128];
    char portbuf[16] = "";
    size_t n;

    if (strcmp(r->method, "GET") != 0 && strcmp(r->method, "HEAD") != 0) {
        return 405;
    }
    if (r->path[0] != '/' || r->path[1] == '/') {
        /* an absolute-form target (GET http://host/x) is a proxy, not a browser */
        return 400;
    }
    if (!host_ok(app, r)) {
        return 421;
    }
    if (r->host[0] == '[') {
        const char *close = strchr(r->host, ']');
        if (close == NULL || close == r->host + 1) {
            return 421;
        }
        n = (size_t)(close - r->host) + 1;
    } else {
        const char *colon = strchr(r->host, ':');
        n = colon != NULL ? (size_t)(colon - r->host) : strlen(r->host);
    }
    if (n == 0 || n >= sizeof(host)) {
        return 421;
    }
    memcpy(host, r->host, n);
    host[n] = '\0';
    if (app->tls_port > 0 && app->tls_port != 443) {
        snprintf(portbuf, sizeof(portbuf), ":%d", app->tls_port);
    }
    if (snprintf(loc, locsz, "https://%s%s%s%s%s", host, portbuf, r->path,
                 r->query[0] != '\0' ? "?" : "", r->query) >= (int)locsz) {
        return 414;
    }
    return 308;
}

size_t v5web_redirect_answer(struct v5web_app *app, const struct v5web_req *r,
                             char *out, size_t outsz, int *status)
{
    struct lg_buf b;
    char loc[V5WEB_REDIRECT_MAX];
    int st = redirect_target(app, r, loc, sizeof(loc));
    size_t n;

    lg_buf_init(&b);
    if (st == 308) {
        v5web_head_extra(&b, 308, "text/plain", 0, 1, NULL, 0, 0,
                         "Location", loc, NULL, NULL);
    } else {
        v5web_head_extra(&b, st, "text/plain", 0, 1, NULL, 0, 0,
                         st == 405 ? "Allow" : NULL, st == 405 ? "GET, HEAD" : NULL,
                         NULL, NULL);
    }
    n = b.len <= outsz ? b.len : 0;
    if (n > 0) {
        memcpy(out, b.data, n);
    }
    lg_buf_free(&b);
    *status = st;
    return n;
}

static void respond(struct v5web_app *app, struct lg_buf *out, int status, const char *ctype,
                    struct lg_buf *body, int no_store, const char *etag, const char *extra)
{
    size_t len = body != NULL ? body->len : 0;
    if (extra != NULL && extra[0] != '\0') {
        /* Header block with the cookie, then the standard tail. */
        lg_buf_putf(out, "HTTP/1.1 %d %s\r\n", status, v5web_status_text(status));
        lg_buf_putf(out, "Server: v5webd/%s\r\n", V5WEB_VERSION);
        lg_buf_putf(out, "Content-Type: %s\r\n", ctype != NULL ? ctype : "text/plain");
        lg_buf_putf(out, "Content-Length: %zu\r\n", len);
        lg_buf_puts(out, no_store ? "Cache-Control: no-store\r\n"
                                  : "Cache-Control: max-age=0, must-revalidate\r\n");
        lg_buf_puts(out, "X-Content-Type-Options: nosniff\r\n");
        lg_buf_puts(out, "Referrer-Policy: no-referrer\r\n");
        lg_buf_puts(out, CSP_HEADER);
        if (app->tls) {
            lg_buf_puts(out, "Strict-Transport-Security: max-age=31536000\r\n");
        }
        lg_buf_puts(out, extra);
        if (etag != NULL && etag[0] != '\0') {
            lg_buf_putf(out, "ETag: %s\r\n", etag);
        }
        lg_buf_puts(out, app->keep_alive ? "Connection: keep-alive\r\n\r\n"
                                         : "Connection: close\r\n\r\n");
    } else {
        v5web_head(out, status, ctype, len, no_store, etag, app->keep_alive, app->tls);
    }
    if (len > 0) {
        (void)append(out, body->data, len);
    }
}

static void api_error(struct v5web_app *app, struct lg_buf *out, int status, const char *code,
                      const char *msg, int retry_s)
{
    struct lg_buf body;
    lg_buf_init(&body);
    v5web_error(&body, code, msg, retry_s);
    respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
}

static int api_login(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out)
{
    struct lg_json *root = NULL;
    char err[96];
    const char *pw = NULL;
    char pwb[V5CRED_PW_MAX + 1];
    char sid[V5WEB_SID_HEX + 1], csrf[V5WEB_CSRF_HEX + 1];
    char detail[128];
    int rc;
    struct lg_buf body;
    char cookie[192];

    if (strcmp(r->method, "POST") != 0) {
        api_error(app, out, 405, "method", "use POST", 0);
        return 0;
    }
    root = lg_json_parse(r->body, err, sizeof(err));
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        api_error(app, out, 400, "bad_request", "body must be a JSON object", 0);
        return 0;
    }
    pw = lg_json_get_str(root, "password", NULL);
    if (pw == NULL || strlen(pw) >= sizeof(pwb)) {
        lg_json_free(root);
        api_error(app, out, 400, "bad_request", "body needs a bounded password", 0);
        return 0;
    }
    snprintf(pwb, sizeof(pwb), "%s", pw); /* the document dies before the KDF */
    lg_json_free(root);
    rc = v5web_login(app->auth, pwb, strlen(pwb), app->peer != NULL ? app->peer : "-",
                     app->now_ms, sid, sizeof(sid), csrf, sizeof(csrf), detail,
                     sizeof(detail));
    memset(pwb, 0, sizeof(pwb));
    if (rc != 0) {
        const char *code = rc == 429 ? "rate_limited" : (rc == 503 ? "unprovisioned" : "auth_failed");
        api_error(app, out, rc, code, detail, rc == 429 ? 60 : 0);
        return 0;
    }
    lg_buf_init(&body);
    lg_buf_puts(&body, "{\"schema\":\"v5.web.session.v1\",\"user\":\"" V5CRED_USER
                       "\",\"csrf\":\"");
    lg_buf_puts(&body, csrf);
    lg_buf_puts(&body, app->auth->cred.must_change ? "\",\"must_change\":true"
                                                   : "\",\"must_change\":false");
    lg_buf_putf(&body, ",\"idle_s\":%d,\"absolute_s\":%d}", V5WEB_IDLE_MS / 1000,
                V5WEB_ABS_MS / 1000);
    snprintf(cookie, sizeof(cookie),
             "Set-Cookie: v5s=%s; Path=/; HttpOnly;%s SameSite=Strict; Max-Age=%d\r\n", sid,
             app->tls ? " Secure;" : "", V5WEB_ABS_MS / 1000);
    respond(app, out, 200, k_ctype_json, &body, 1, NULL, cookie);
    lg_buf_free(&body);
    return 0;
}

/* POST /api/v1/password {"current":"…","new":"…"}: the one write the pending
 * state allows. The record is built here, persisted by the adapter, and only
 * adopted once the file is on disk - a failed write must not change the login. */
static int api_password(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out)
{
    struct lg_json *root = NULL;
    char err[128];
    const char *cur = NULL;
    const char *next = NULL;
    char curc[V5CRED_PW_MAX + 1], nextc[V5CRED_PW_MAX + 1];
    unsigned char salt[V5CRED_SALT_BYTES];
    struct v5cred rec;
    struct lg_buf body;
    int rc, status = 200;

    if (strcmp(r->method, "POST") != 0) {
        api_error(app, out, 405, "method", "use POST", 0);
        return 0;
    }
    root = lg_json_parse(r->body, err, sizeof(err));
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        api_error(app, out, 400, "bad_request", "body must be a JSON object", 0);
        return 0;
    }
    cur = lg_json_get_str(root, "current", NULL);
    next = lg_json_get_str(root, "new", NULL);
    if (cur == NULL || next == NULL || strlen(cur) >= sizeof(curc) ||
        strlen(next) >= sizeof(nextc)) {
        lg_json_free(root);
        api_error(app, out, 400, "bad_request", "body needs bounded current and new", 0);
        return 0;
    }
    snprintf(curc, sizeof(curc), "%s", cur);
    snprintf(nextc, sizeof(nextc), "%s", next);
    lg_json_free(root);
    if (v5web_random_bytes(salt, sizeof(salt)) != 0) {
        memset(curc, 0, sizeof(curc));
        memset(nextc, 0, sizeof(nextc));
        api_error(app, out, 500, "no_entropy", "no salt entropy", 0);
        return 0;
    }
    rc = v5web_change_password(app->auth, r->sid, curc, strlen(curc), nextc, strlen(nextc),
                               app->peer != NULL ? app->peer : "-", app->now_ms, salt, &rec,
                               err, sizeof(err));
    memset(curc, 0, sizeof(curc));
    memset(nextc, 0, sizeof(nextc));
    if (rc != 0) {
        const char *code = rc == 429 ? "rate_limited"
                            : rc == 403 ? "wrong_password"
                                        : (rc == 400 ? "weak_password" : "change_failed");
        api_error(app, out, rc, code, err, rc == 429 ? 60 : 0);
        return 0;
    }
    lg_buf_init(&body);
    if (v5cred_format(&rec, &body) != 0) {
        lg_buf_free(&body);
        api_error(app, out, 500, "change_failed", "could not serialize the record", 0);
        return 0;
    }
    rc = app->src.cred_store != NULL
             ? app->src.cred_store(app, lg_buf_cstr(&body), body.len, &status)
             : -1;
    lg_buf_free(&body);
    if (rc != 0) {
        api_error(app, out, status != 200 ? status : 500, "store_failed",
                  "could not write the credential", 0);
        return 0;
    }
    app->auth->cred = rec;
    v5web_sessions_keep(app->auth, r->sid);
    respond(app, out, 204, k_ctype_json, NULL, 1, NULL, NULL);
    return 0;
}

/* GET /api/v1/session: the caller's own identity, and - while the image default
 * is still in place - the csrf value the change form needs. It carries no device
 * fact, which is why the pending gate lets it through. */
static int api_session(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out)
{
    char detail[128];
    struct v5web_session *s;
    struct lg_buf body;
    int auth;

    if (strcmp(r->method, "GET") != 0) {
        api_error(app, out, 405, "method", "use GET or POST", 0);
        return 0;
    }
    auth = v5web_authorize(app->auth, r, app->now_ms, detail, sizeof(detail));
    if (auth != 0) {
        api_error(app, out, auth, "auth_required", detail, 0);
        return 0;
    }
    s = v5web_session_find(app->auth, r->sid, app->now_ms);
    if (s == NULL) {
        api_error(app, out, 401, "auth_required", "unauthenticated", 0);
        return 0;
    }
    lg_buf_init(&body);
    lg_buf_puts(&body, "{\"schema\":\"v5.web.session.v1\",\"user\":\"" V5CRED_USER
                       "\",\"must_change\":");
    lg_buf_puts(&body, s->must_change ? "true" : "false");
    lg_buf_puts(&body, ",\"csrf\":");
    lg_buf_put_json_string(&body, s->csrf);
    lg_buf_putf(&body, ",\"idle_s\":%d,\"absolute_s\":%d}", V5WEB_IDLE_MS / 1000,
                V5WEB_ABS_MS / 1000);
    respond(app, out, 200, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
    return 0;
}

static int api_logout(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out)
{
    char detail[128];
    int auth;
    if (strcmp(r->method, "DELETE") != 0) {
        api_error(app, out, 405, "method", "use DELETE", 0);
        return 0;
    }
    auth = v5web_authorize(app->auth, r, app->now_ms, detail, sizeof(detail));
    if (auth != 0) {
        api_error(app, out, auth, "auth_required", detail, 0);
        return 0;
    }
    v5web_logout(app->auth, r->sid);
    respond(app, out, 204, k_ctype_json, NULL, 1, NULL,
            app->tls ? "Set-Cookie: v5s=; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=0\r\n"
                     : "Set-Cookie: v5s=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0\r\n");
    return 0;
}

/* The overlay is an operator document; the daemon does not read it, v5nft
 * does. This route is the one place the GUI writes state that a second daemon
 * owns, so it stays a pipe: body in, validator in the middle, verdict out. */
static int api_ssh_write(struct v5web_app *app, const struct v5web_req *r,
                              struct lg_buf *out)
{
    struct lg_buf body;
    int status = 200;

    if (app->src.ssh_keys_write == NULL) {
        api_error(app, out, 501, "not_implemented", "no SSH key writer configured", 0);
        return 0;
    }
    if (r->body_len == 0) {
        api_error(app, out, 400, "bad_request", "body must be {\"schema\":\"v5.ssh.v1\",\"keys\":[...]}", 0);
        return 0;
    }
    lg_buf_init(&body);
    if (app->src.ssh_keys_write(app, r->body, r->body_len, &body, &status) != 0) {
        api_error(app, out, 500, "upstream", "the SSH key writer failed", 0);
        lg_buf_free(&body);
        return 0;
    }
    if (status == 0 && body.len == 0) {
        /* The adapter could defer; this one answers in the request path. */
        lg_buf_free(&body);
        return 0;
    }
    respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
    return 0;
}

static int api_forwards_write(struct v5web_app *app, const struct v5web_req *r,
                              struct lg_buf *out)
{
    struct lg_buf body;
    int status = 200;

    if (app->src.forwards_write == NULL) {
        api_error(app, out, 501, "not_implemented", "no forwards writer configured", 0);
        return 0;
    }
    if (r->body_len == 0) {
        api_error(app, out, 400, "bad_request", "body must be the overlay document", 0);
        return 0;
    }
    lg_buf_init(&body);
    if (app->src.forwards_write(app, r->body, r->body_len, &body, &status) != 0) {
        api_error(app, out, 500, "upstream", "the forwards writer failed", 0);
        lg_buf_free(&body);
        return 0;
    }
    if (status == 0 && body.len == 0) {
        /* Deferred (ADR-0034): the adapter forked the engine and parked the
         * connection; v5webd.c owns the answer when the job lands. */
        lg_buf_free(&body);
        return 0;
    }
    respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
    return 0;
}

static int api_provider(struct v5web_app *app, struct lg_buf *out,
                        int (*fn)(struct v5web_app *, struct lg_buf *))
{
    struct lg_buf body;
    int rc;
    lg_buf_init(&body);
    rc = fn != NULL ? fn(app, &body) : -1;
    if (rc != 0) {
        lg_buf_free(&body);
        api_error(app, out, 502, "upstream", "collector failed", 0);
        return 0;
    }
    respond(app, out, 200, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
    return 0;
}

/* ---- the control plane (ADR-0030) -------------------------------------- */

int v5web_domain_ok(const char *name)
{
    size_t i;

    if (name == NULL || name[0] < 'a' || name[0] > 'z') {
        return 0;
    }
    for (i = 1; name[i] != '\0'; i++) {
        char c = name[i];
        if (i >= V5WEB_DOMAIN_MAX) {
            return 0;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

/* GET | POST | DELETE /api/v1/control/<domain>. The core decides the shape and
 * the auth; every domain decision (what the document is, who judges it, what
 * proves it took) is the engine's, behind these three callbacks. A name that
 * ends in "/confirm" is the confirm route below: the name before it is the
 * domain, and it is judged here, before the domain rule can refuse the slash. */
static int api_control_confirm(struct v5web_app *app, const char *domain,
                               const struct v5web_req *r, struct lg_buf *out);

static int api_control_domain(struct v5web_app *app, const struct v5web_req *r,
                              struct lg_buf *out)
{
    const char *name = r->path + strlen("/api/v1/control/");
    struct lg_buf body;
    int status = 200;
    int rc;
    size_t nlen = strlen(name), tail = strlen("/confirm");

    if (nlen > tail && strcmp(name + nlen - tail, "/confirm") == 0) {
        char domain[V5WEB_DOMAIN_MAX + 1];

        if (nlen - tail > V5WEB_DOMAIN_MAX) {
            api_error(app, out, 404, "not_found", "no such control domain", 0);
            return 0;
        }
        memcpy(domain, name, nlen - tail);
        domain[nlen - tail] = '\0';
        if (!v5web_domain_ok(domain)) {
            api_error(app, out, 404, "not_found", "no such control domain", 0);
            return 0;
        }
        return api_control_confirm(app, domain, r, out);
    }
    if (!v5web_domain_ok(name)) {
        api_error(app, out, 404, "not_found", "no such control domain", 0);
        return 0;
    }
    lg_buf_init(&body);
    if (strcmp(r->method, "GET") == 0) {
        rc = app->src.control_get != NULL ? app->src.control_get(app, name, &body, &status) : -1;
    } else if (strcmp(r->method, "POST") == 0) {
        if (r->body_len == 0) {
            lg_buf_free(&body);
            api_error(app, out, 400, "bad_request",
                      "the body must be {\"schema\":\"v5.control.v1\",\"version\":1,"
                      "\"data\":{...}}", 0);
            return 0;
        }
        rc = app->src.control_post != NULL
                 ? app->src.control_post(app, name, r->body, r->body_len, &body, &status)
                 : -1;
    } else if (strcmp(r->method, "DELETE") == 0) {
        rc = app->src.control_reset != NULL ? app->src.control_reset(app, name, &body, &status)
                                            : -1;
    } else {
        lg_buf_free(&body);
        api_error(app, out, 405, "method", "use GET, POST or DELETE", 0);
        return 0;
    }
    if (rc != 0) {
        if (status != 200 && body.len > 0) {
            /* The engine already said why in the contract's own shape. */
            respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
        } else {
            api_error(app, out, status != 200 ? status : 502, "control",
                      "the control engine failed", 0);
        }
        lg_buf_free(&body);
        return 0;
    }
    if (status == 0 && body.len == 0) {
        /* Deferred (ADR-0034): the adapter forked the engine and parked the
         * connection; v5webd.c owns the answer when the job lands. */
        lg_buf_free(&body);
        return 0;
    }
    respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
    return 0;
}

/* POST /api/v1/control/<domain>/confirm {"keep":true|false} (ADR-0055): keep a
 * trial, or undo it. The engine answers in its serve loop - never deferred -
 * with the contract's own status (200 kept, 202 undoing, 409 no trial) and
 * body; only POST is the route, and no body is a bad request. */
static int api_control_confirm(struct v5web_app *app, const char *domain,
                               const struct v5web_req *r, struct lg_buf *out)
{
    struct lg_buf body;
    int status = 200;
    int rc;

    if (strcmp(r->method, "POST") != 0) {
        api_error(app, out, 404, "not_found", "no such control domain", 0);
        return 0;
    }
    if (r->body_len == 0) {
        api_error(app, out, 400, "bad_request", "the body must be {\"keep\":true} or {\"keep\":false}",
                  0);
        return 0;
    }
    lg_buf_init(&body);
    rc = app->src.control_confirm != NULL
             ? app->src.control_confirm(app, domain, r->body, r->body_len, &body, &status)
             : -1;
    if (rc != 0) {
        if (status != 200 && body.len > 0) {
            /* The engine already said why in the contract's own shape. */
            respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
        } else {
            api_error(app, out, status != 200 ? status : 502, "control",
                      "the control engine failed", 0);
        }
        lg_buf_free(&body);
        return 0;
    }
    if (status == 0 && body.len == 0) {
        lg_buf_free(&body);
        return 0;
    }
    respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
    return 0;
}

static int api_reboot(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out)
{
    struct lg_buf body;
    int status = 202;

    if (strcmp(r->method, "POST") != 0) {
        api_error(app, out, 405, "method", "use POST", 0);
        return 0;
    }
    lg_buf_init(&body);
    if (app->src.system_reboot == NULL || app->src.system_reboot(app, &body, &status) != 0) {
        api_error(app, out, status != 202 ? status : 501, "reboot", "no reboot path", 0);
        lg_buf_free(&body);
        return 0;
    }
    respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
    return 0;
}

static int api_sms_reply(struct v5web_app *app, struct lg_buf *out, int rc, int status,
                         struct lg_buf *body, const char *fallback_msg)
{
    if (rc != 0) {
        if (status != 200 && body->len > 0) {
            respond(app, out, status, k_ctype_json, body, 1, NULL, NULL);
        } else {
            api_error(app, out, status != 200 ? status : 502, "sms", fallback_msg, 0);
        }
        lg_buf_free(body);
        return 0;
    }
    if (status == 0 && body->len == 0) {
        /* Deferred (ADR-0034): parked until the forked SMS job answers. */
        lg_buf_free(body);
        return 0;
    }
    respond(app, out, status, k_ctype_json, body, 1, NULL, NULL);
    lg_buf_free(body);
    return 0;
}

static int api_sms_list(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out)
{
    struct lg_buf body;
    int status = 200;
    int rc;

    if (strcmp(r->method, "GET") != 0) {
        api_error(app, out, 405, "method", "use GET", 0);
        return 0;
    }
    lg_buf_init(&body);
    rc = app->src.sms_list != NULL ? app->src.sms_list(app, &body, &status) : -1;
    return api_sms_reply(app, out, rc, status, &body, "SMS inbox unavailable");
}

static int api_sms_write(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out,
                         int is_delete)
{
    struct lg_buf body;
    int status = 200;
    int rc;

    if (strcmp(r->method, "POST") != 0) {
        api_error(app, out, 405, "method", "use POST", 0);
        return 0;
    }
    if (r->body_len == 0) {
        api_error(app, out, 400, "bad_request",
                  is_delete ? "body must be {\"indices\":[...]}"
                            : "body must be {\"to\":\"...\",\"text\":\"...\"}",
                  0);
        return 0;
    }
    lg_buf_init(&body);
    if (is_delete) {
        rc = app->src.sms_delete != NULL
                 ? app->src.sms_delete(app, r->body, r->body_len, &body, &status)
                 : -1;
        return api_sms_reply(app, out, rc, status, &body, "SMS delete failed");
    }
    rc = app->src.sms_send != NULL
             ? app->src.sms_send(app, r->body, r->body_len, &body, &status)
             : -1;
    return api_sms_reply(app, out, rc, status, &body, "SMS send failed");
}

/* A download is the same body with one header: the browser keeps the file
 * instead of rendering it. The name is a fixed literal or a whitelisted file
 * name, never anything a caller composed. */
static int api_provider_dl(struct v5web_app *app, struct lg_buf *out,
                           int (*fn)(struct v5web_app *, struct lg_buf *), const char *name)
{
    struct lg_buf body;
    char extra[192];
    int rc;

    lg_buf_init(&body);
    rc = fn != NULL ? fn(app, &body) : -1;
    if (rc != 0) {
        lg_buf_free(&body);
        api_error(app, out, 502, "upstream", "collector failed", 0);
        return 0;
    }
    snprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename=\"%s\"\r\n",
             name);
    respond(app, out, 200, k_ctype_json, &body, 1, NULL, extra);
    lg_buf_free(&body);
    return 0;
}

static int api_services_action(struct v5web_app *app, const struct v5web_req *r,
                               struct lg_buf *out)
{
    const char *rest = r->path + strlen("/api/v1/services/");
    const char *slash = strrchr(rest, '/');
    char unit[64], action[16];
    struct lg_buf body;
    int status = 200;
    int rc;

    if (strcmp(r->method, "POST") != 0) {
        api_error(app, out, 405, "method", "use POST", 0);
        return 0;
    }
    if (slash == NULL || slash == rest || strlen(slash + 1) >= sizeof(action) ||
        (size_t)(slash - rest) >= sizeof(unit)) {
        api_error(app, out, 404, "not_found", "use /api/v1/services/<unit>/<action>", 0);
        return 0;
    }
    memcpy(unit, rest, (size_t)(slash - rest));
    unit[slash - rest] = '\0';
    snprintf(action, sizeof(action), "%s", slash + 1);
    if (strcmp(action, "start") != 0 && strcmp(action, "stop") != 0 &&
        strcmp(action, "restart") != 0) {
        api_error(app, out, 400, "bad_request", "action must be start, stop or restart", 0);
        return 0;
    }
    lg_buf_init(&body);
    rc = app->src.service_action != NULL
             ? app->src.service_action(app, unit, action, &body, &status)
             : -1;
    if (rc != 0) {
        if (status != 200 && body.len > 0) {
            respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
        } else {
            api_error(app, out, status != 200 ? status : 502, "upstream", "supervisor failed", 0);
        }
        lg_buf_free(&body);
        return 0;
    }
    respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
    lg_buf_free(&body);
    return 0;
}

int v5web_handle(struct v5web_app *app, const struct v5web_req *r, struct lg_buf *out,
                 struct v5web_result *res)
{
    int pending = 0;

    memset(res, 0, sizeof(*res));
    app->csrf[0] = '\0';

    if (r->status != 0) {
        api_error(app, out, r->status, "bad_request", r->reason, 0);
        return 0;
    }
    if (!host_ok(app, r)) {
        api_error(app, out, 421, "host", "Host header is not this device", 0);
        return 0;
    }

    /* Static bundle and liveness are the only unauthenticated reads. */
    if (strcmp(r->path, "/healthz") == 0) {
        struct lg_buf body;
        lg_buf_init(&body);
        lg_buf_puts(&body, "{\"schema\":\"v5.web.healthz.v1\",\"alive\":true}");
        respond(app, out, 200, k_ctype_json, &body, 1, NULL, NULL);
        lg_buf_free(&body);
        return 0;
    }
    if (strncmp(r->path, "/api/", 5) != 0) {
        char reason[96];
        const char *ctype = NULL;
        if (strcmp(r->method, "GET") != 0 && strcmp(r->method, "HEAD") != 0) {
            api_error(app, out, 405, "method", "static assets are read-only", 0);
            return 0;
        }
        if (v5web_static_path(app->www, r->path, res->static_path, sizeof(res->static_path),
                              &ctype, reason, sizeof(reason)) != 0) {
            api_error(app, out, 404, "not_found", reason, 0);
            return 0;
        }
        snprintf(res->ctype, sizeof(res->ctype), "%s", ctype);
        res->kind = 1;
        return 0;
    }

    if (strcmp(r->path, "/api/v1/session") == 0) {
        if (strcmp(r->method, "POST") == 0) {
            return api_login(app, r, out);
        }
        if (strcmp(r->method, "GET") == 0) {
            return api_session(app, r, out);
        }
        return api_logout(app, r, out);
    }

    /* Everything below needs a session. */
    {
        char detail[128];
        int auth = v5web_authorize(app->auth, r, app->now_ms, detail, sizeof(detail));
        if (auth != 0) {
            const char *code = auth == 403 ? "csrf" : "auth_required";
            api_error(app, out, auth, code, detail, 0);
            return 0;
        }
        {
            struct v5web_session *s = v5web_session_find(app->auth, r->sid, app->now_ms);
            if (s != NULL) {
                snprintf(app->csrf, sizeof(app->csrf), "%s", s->csrf);
                pending = s->must_change;
            }
        }
    }
    /* The image default is a handover credential, not a working one: until the
     * operator replaces it this session may change the password and do nothing
     * else. Logout and the static bundle are decided above, so they still work. */
    if (pending && !(strcmp(r->path, "/api/v1/password") == 0 &&
                     strcmp(r->method, "POST") == 0)) {
        api_error(app, out, 403, "password_change_required",
                  "the image default must be replaced before any data is served", 0);
        return 0;
    }
    if (strcmp(r->path, "/api/v1/password") == 0) {
        return api_password(app, r, out);
    }

    if (strcmp(r->path, "/api/v1/snapshot") == 0) {
        if (strcmp(r->method, "GET") != 0) { api_error(app, out, 405, "method", "use GET", 0); return 0; }
        return api_provider(app, out, app->src.snapshot);
    }
    if (strcmp(r->path, "/api/v1/facts") == 0) {
        char dl[4];
        if (strcmp(r->method, "GET") != 0) { api_error(app, out, 405, "method", "use GET", 0); return 0; }
        if (v5web_query_get(r, "download", dl, sizeof(dl)) == 0 && strcmp(dl, "1") == 0) {
            return api_provider_dl(app, out, app->src.facts, "v5-facts.json");
        }
        return api_provider(app, out, app->src.facts);
    }
    if (strcmp(r->path, "/api/v1/doc") == 0) {
        char src[16], verb[16];
        struct lg_buf body;
        int rc;
        if (strcmp(r->method, "GET") != 0) { api_error(app, out, 405, "method", "use GET", 0); return 0; }
        if (v5web_query_get(r, "src", src, sizeof(src)) != 0) {
            api_error(app, out, 400, "bad_request", "src is required", 0);
            return 0;
        }
        if (v5web_query_get(r, "verb", verb, sizeof(verb)) != 0) {
            snprintf(verb, sizeof(verb), "%s", "STATUS");
        }
        lg_buf_init(&body);
        rc = app->src.doc != NULL ? app->src.doc(app, src, verb, &body) : -1;
        if (rc != 0) {
            lg_buf_free(&body);
            api_error(app, out, 502, "upstream", "document collector failed", 0);
            return 0;
        }
        respond(app, out, 200, k_ctype_json, &body, 1, NULL, NULL);
        lg_buf_free(&body);
        return 0;
    }
    if (strcmp(r->path, "/api/v1/net") == 0) {
        if (strcmp(r->method, "GET") != 0) { api_error(app, out, 405, "method", "use GET", 0); return 0; }
        return api_provider(app, out, app->src.net);
    }
    if (strcmp(r->path, "/api/v1/dhcp") == 0) {
        if (strcmp(r->method, "GET") != 0) { api_error(app, out, 405, "method", "use GET", 0); return 0; }
        return api_provider(app, out, app->src.dhcp);
    }
    if (strcmp(r->path, "/api/v1/traffic") == 0) {
        char range[8], by[8];
        struct lg_buf body;
        if (strcmp(r->method, "GET") != 0) { api_error(app, out, 405, "method", "use GET", 0); return 0; }
        if (v5web_query_get(r, "range", range, sizeof(range)) != 0) {
            snprintf(range, sizeof(range), "%s", "week");
        }
        if (v5web_query_get(r, "by", by, sizeof(by)) != 0) {
            snprintf(by, sizeof(by), "%s", "egress");
        }
        /* The closed sets are checked here, not in the adapter: a typo must be
         * a 400 the operator can read, not a QUERY the reader has to guess at. */
        if (strcmp(range, "week") != 0 && strcmp(range, "month") != 0) {
            api_error(app, out, 400, "bad_request", "range must be week or month", 0);
            return 0;
        }
        if (strcmp(by, "egress") != 0 && strcmp(by, "device") != 0) {
            api_error(app, out, 400, "bad_request", "by must be egress or device", 0);
            return 0;
        }
        lg_buf_init(&body);
        if (app->src.traffic == NULL || app->src.traffic(app, range, by, &body) != 0) {
            lg_buf_free(&body);
            api_error(app, out, 502, "upstream", "the statistics reader did not answer", 0);
            return 0;
        }
        respond(app, out, 200, k_ctype_json, &body, 1, NULL, NULL);
        lg_buf_free(&body);
        return 0;
    }
    if (strcmp(r->path, "/api/v1/forwards") == 0) {
        if (strcmp(r->method, "GET") == 0) {
            return api_provider(app, out, app->src.forwards);
        }
        if (strcmp(r->method, "POST") == 0) {
            return api_forwards_write(app, r, out);
        }
        api_error(app, out, 405, "method", "use GET or POST", 0);
        return 0;
    }
    if (strcmp(r->path, "/api/v1/ssh") == 0) {
        if (strcmp(r->method, "GET") == 0) {
            return api_provider(app, out, app->src.ssh_keys);
        }
        if (strcmp(r->method, "POST") == 0) {
            return api_ssh_write(app, r, out);
        }
        api_error(app, out, 405, "method", "use GET or POST", 0);
        return 0;
    }
    if (strcmp(r->path, "/api/v1/control") == 0) {
        if (strcmp(r->method, "GET") != 0) {
            api_error(app, out, 405, "method", "use GET", 0);
            return 0;
        }
        return api_provider(app, out, app->src.control_list);
    }
    /* 16, not 17: "/api/v1/control/" is eight plus eight, and the off-by-one
     * sent every domain request to the static handler as a 404 - caught by
     * tests/unit/c/test_web_core.c's control case, not by a boot. */
    if (strncmp(r->path, "/api/v1/control/", 16) == 0) {
        return api_control_domain(app, r, out);
    }
    if (strcmp(r->path, "/api/v1/system/reboot") == 0) {
        return api_reboot(app, r, out);
    }
    if (strcmp(r->path, "/api/v1/sms") == 0) {
        return api_sms_list(app, r, out);
    }
    if (strcmp(r->path, "/api/v1/sms/send") == 0) {
        return api_sms_write(app, r, out, 0);
    }
    if (strcmp(r->path, "/api/v1/sms/delete") == 0) {
        return api_sms_write(app, r, out, 1);
    }
    if (strcmp(r->path, "/api/v1/config") == 0) {
        if (strcmp(r->method, "GET") == 0) {
            return api_provider(app, out, app->src.config);
        }
        if (strcmp(r->method, "POST") == 0) {
            struct lg_buf body;
            int status = 200;
            int rc;
            lg_buf_init(&body);
            rc = app->src.config_write != NULL
                     ? app->src.config_write(app, r->body, 0, &body, &status)
                     : -1;
            if (rc != 0) {
                if (status != 200 && body.len > 0) {
                    respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
                } else {
                    api_error(app, out, status != 200 ? status : 502, "config", "write refused", 0);
                }
                lg_buf_free(&body);
                return 0;
            }
            respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
            lg_buf_free(&body);
            return 0;
        }
        api_error(app, out, 405, "method", "use GET or POST", 0);
        return 0;
    }
    if (strcmp(r->path, "/api/v1/config/reset") == 0) {
        struct lg_buf body;
        int status = 200;
        int rc;
        if (strcmp(r->method, "POST") != 0) { api_error(app, out, 405, "method", "use POST", 0); return 0; }
        lg_buf_init(&body);
        rc = app->src.config_write != NULL ? app->src.config_write(app, r->body, 1, &body, &status) : -1;
        if (rc != 0) {
            if (status != 200 && body.len > 0) {
                respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
            } else {
                api_error(app, out, status != 200 ? status : 502, "config", "reset refused", 0);
            }
            lg_buf_free(&body);
            return 0;
        }
        respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
        lg_buf_free(&body);
        return 0;
    }
    if (strcmp(r->path, "/api/v1/logs") == 0) {
        char file[64];
        char ns[8];
        char dl[4];
        int n = 40;
        int download = 0;
        struct lg_buf body;
        int status = 200;
        int rc;
        if (strcmp(r->method, "GET") != 0) { api_error(app, out, 405, "method", "use GET", 0); return 0; }
        if (v5web_query_get(r, "file", file, sizeof(file)) != 0) {
            file[0] = '\0'; /* an empty name asks for the list */
        }
        download = (v5web_query_get(r, "download", dl, sizeof(dl)) == 0 &&
                    strcmp(dl, "1") == 0);
        if (download && file[0] == '\0') {
            api_error(app, out, 400, "bad_request", "a download needs a file name", 0);
            return 0;
        }
        if (v5web_query_get(r, "n", ns, sizeof(ns)) == 0) {
            int v = atoi(ns);
            if (v > 0 && v <= 500) {
                n = v;
            }
        }
        lg_buf_init(&body);
        rc = app->src.logs != NULL ? app->src.logs(app, file, n, &body, &status) : -1;
        if (rc == 0 && download) {
            char extra[192];
            snprintf(extra, sizeof(extra),
                     "Content-Disposition: attachment; filename=\"%s\"\r\n",
                     file[0] != '\0' ? file : "v5-log.txt");
            respond(app, out, status, k_ctype_json, &body, 1, NULL, extra);
            lg_buf_free(&body);
            return 0;
        }
        if (rc != 0) {
            if (status != 200 && body.len > 0) {
                respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
            } else {
                api_error(app, out, status != 200 ? status : 502, "log", "log read failed", 0);
            }
            lg_buf_free(&body);
            return 0;
        }
        respond(app, out, status, k_ctype_json, &body, 1, NULL, NULL);
        lg_buf_free(&body);
        return 0;
    }
    if (strcmp(r->path, "/api/v1/incidents") == 0) {
        char ns[8];
        int n = 40;
        struct lg_buf body;
        int rc;
        if (strcmp(r->method, "GET") != 0) { api_error(app, out, 405, "method", "use GET", 0); return 0; }
        if (v5web_query_get(r, "n", ns, sizeof(ns)) == 0) {
            int v = atoi(ns);
            if (v > 0 && v <= 500) {
                n = v;
            }
        }
        lg_buf_init(&body);
        rc = app->src.incidents != NULL ? app->src.incidents(app, n, &body) : -1;
        if (rc != 0) {
            lg_buf_free(&body);
            api_error(app, out, 502, "incidents", "ledger read failed", 0);
            return 0;
        }
        respond(app, out, 200, k_ctype_json, &body, 1, NULL, NULL);
        lg_buf_free(&body);
        return 0;
    }
    if (strncmp(r->path, "/api/v1/services/", 17) == 0) {
        return api_services_action(app, r, out);
    }
    if (strcmp(r->path, "/api/v1/render") == 0) {
        struct lg_buf body;
        int status = 204;
        int rc;
        if (strcmp(r->method, "POST") != 0) { api_error(app, out, 405, "method", "use POST", 0); return 0; }
        lg_buf_init(&body);
        rc = app->src.render != NULL ? app->src.render(app, r->body, app->peer, &body, &status) : -1;
        lg_buf_free(&body);
        if (rc != 0) {
            api_error(app, out, status != 204 ? status : 400, "render", "beacon refused", 0);
            return 0;
        }
        respond(app, out, 204, k_ctype_json, NULL, 1, NULL, NULL);
        return 0;
    }
    api_error(app, out, 404, "not_found", "no such endpoint", 0);
    return 0;
}
