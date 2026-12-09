/* tls.h - the TLS listener the GUI serves over, and the certificate the box
 * mints for itself (ADR-0028).
 *
 * OpenSSL is the image's first crypto stack. Every call into it lives behind
 * this header so the decision core (web_core.c) stays pure and the host suites
 * can link without it. The plane has one mode - TLS on, no cleartext fallback -
 * and a box that cannot produce a certificate does not listen at all, which is
 * the same deny-by-default as a box with no credential (ADR-0026).
 */
#ifndef V5WEB_TLS_H
#define V5WEB_TLS_H

#include <stddef.h>

#define V5TLS_FP_MAX 112                 /* "SHA256:" + 32 * 3 + NUL, with slack */
#define V5TLS_PATH_MAX 192
#define V5TLS_NAME_MAX 64
#define V5TLS_NAMES 8
/* Fixed validity, so a box whose clock is still 1970 mints a certificate a
 * browser with a sane clock accepts. See ADR-0028 decision 3. */
#define V5TLS_NOT_BEFORE "20200101000000Z"
#define V5TLS_NOT_AFTER "20400101000000Z"

struct v5tls {
    void *ctx;                           /* SSL_CTX *, opaque outside tls.c */
    char cert[V5TLS_PATH_MAX];
    char key[V5TLS_PATH_MAX];
    char fp[V5TLS_FP_MAX];
    long long left_s;                    /* certificate validity left, seconds */
};

/* Load the certificate, minting one when it is absent, unreadable or expired.
 * `names` are DNS names or IPv4 addresses (a bare address becomes IP:).
 * Returns 0 and fills fp/left_s, or -1 with `err`. */
int v5tls_open(struct v5tls *t, const char *cert, const char *key,
               const char *const *names, int nnames, char *err, size_t errsz);
void v5tls_close(struct v5tls *t);

/* One accepted socket. The handshake is not started here: the poll loop drives
 * it, so a peer that opens a connection and says nothing costs a slot and its
 * deadline, never a stalled daemon. */
void *v5tls_session(struct v5tls *t, int fd);
int v5tls_handshake(void *session);       /* 1 done, 0 need bytes, -1 gone */
long v5tls_read(void *session, void *buf, size_t n);   /* -2 = would block */
long v5tls_write(void *session, const void *buf, size_t n, int wait_ms);
void v5tls_free(void *session);

/* The certificate half, split out so the tests can judge it without a client. */
int v5tls_make_cert(const char *cert, const char *key, const char *const *names,
                    int nnames, char *fp, size_t fpsz, char *err, size_t errsz);
int v5tls_read_cert(const char *cert, char *fp, size_t fpsz, long long *left_s,
                    char *err, size_t errsz);
#endif
