/* tls.c - OpenSSL behind one small door (ADR-0028).
 *
 * Three things live here and nowhere else: the one SSL_CTX the daemon owns,
 * the per-connection session the poll loop drives, and the self-signed
 * certificate the box mints for itself. Nothing in this file knows about HTTP,
 * sessions or facts; web_core.c stays free of OpenSSL so the host suites keep
 * judging the decisions without a crypto stack.
 *
 * Two choices are deliberate and are argued in the ADR:
 *
 *  - The validity window is fixed (2020-2040) instead of "now + 10 years". A
 *    box that boots without an uplink never sees SNTP, and a certificate minted
 *    at 1970 is rejected by every browser that has the right time. The client
 *    judges the window, so the box does not need a clock to be believed.
 *  - Tickets are off and renegotiation is off: one handshake per connection,
 *    nothing resumable to steal. The SPA keeps its connection alive, so the
 *    cost is one handshake per page load: median 30.7 ms on the lab box over
 *    WiFi (min 10.0, max 31.9; 10 trials, 2026-11-19).
 */
#define _GNU_SOURCE
#include "tls.h"

#include "lg_util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CERT_MODE 0644
#define KEY_MODE 0600
#define WRITE_STEP_MS 200
#define PEM_CAP 16384
#define SAN_SPEC_MAX 512

static void tls_err(char *err, size_t errsz, const char *what)
{
    unsigned long e = ERR_peek_last_error();
    char detail[160] = "";

    if (e != 0) {
        ERR_error_string_n(e, detail, sizeof(detail));
        ERR_clear_error();
    }
    if (detail[0] != '\0') {
        snprintf(err, errsz, "%s: %.150s", what, detail);
    } else {
        snprintf(err, errsz, "%s", what);
    }
}

/* "SHA256:AB:CD:..." - the shape a browser prints, so the runbook can compare
 * the two strings by eye. */
static void fp_of(X509 *x, char *out, size_t outsz)
{
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    size_t o;

    if (out == NULL || outsz < 8) {
        return;
    }
    if (X509_digest(x, EVP_sha256(), md, &n) != 1) {
        snprintf(out, outsz, "-");
        return;
    }
    o = (size_t)snprintf(out, outsz, "SHA256:");
    for (unsigned int i = 0; i < n && o + 4 < outsz; i++) {
        o += (size_t)snprintf(out + o, outsz - o, "%s%02X", i > 0 ? ":" : "", md[i]);
    }
}

static int add_ext(X509 *x, int nid, const char *value, char *err, size_t errsz)
{
    X509V3_CTX ctx;
    X509_EXTENSION *ex;
    int rc;

    X509V3_set_ctx(&ctx, x, x, NULL, NULL, 0);
    ex = X509V3_EXT_conf_nid(NULL, &ctx, nid, value);
    if (ex == NULL) {
        tls_err(err, errsz, "extension refused");
        return -1;
    }
    rc = X509_add_ext(x, ex, -1);
    X509_EXTENSION_free(ex);
    if (rc != 1) {
        tls_err(err, errsz, "extension rejected");
        return -1;
    }
    return 0;
}

/* One comma-separated SAN list. A bare value is classified here, not by the
 * caller: an address becomes IP:, anything else DNS: after a character check,
 * because a comma smuggled into a name would append a subjectAltName. */
static int san_spec(const char *const *names, int nnames, char *out, size_t outsz,
                    char *err, size_t errsz)
{
    struct in_addr a4;
    size_t o = 0;

    out[0] = '\0';
    for (int i = 0; i < nnames; i++) {
        const char *n = names[i];
        const char *kind;
        char item[V5TLS_NAME_MAX + 8];

        if (n == NULL || n[0] == '\0') {
            continue;
        }
        if (strlen(n) >= V5TLS_NAME_MAX) {
            snprintf(err, errsz, "certificate name too long: %.40s", n);
            return -1;
        }
        kind = inet_pton(AF_INET, n, &a4) == 1 ? "IP" : "DNS";
        if (kind[0] == 'D') {
            for (const char *p = n; *p != '\0'; p++) {
                int ok = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                         (*p >= '0' && *p <= '9') || *p == '.' || *p == '-';
                if (!ok) {
                    snprintf(err, errsz, "certificate name has a bad character: %.40s", n);
                    return -1;
                }
            }
        }
        snprintf(item, sizeof(item), "%s:%s", kind, n);
        if (o + strlen(item) + 2 >= outsz) {
            snprintf(err, errsz, "too many certificate names");
            return -1;
        }
        if (o > 0) {
            out[o++] = ',';
        }
        memcpy(out + o, item, strlen(item) + 1);
        o += strlen(item);
    }
    if (o == 0) {
        snprintf(err, errsz, "no names for the certificate");
        return -1;
    }
    return 0;
}

int v5tls_make_cert(const char *cert, const char *key, const char *const *names,
                    int nnames, char *fp, size_t fpsz, char *err, size_t errsz)
{
    EVP_PKEY *pkey = NULL;
    X509 *x = NULL;
    X509_NAME *subj;
    BIGNUM *bn = NULL;
    ASN1_INTEGER *serial = NULL;
    BIO *bo = NULL;
    unsigned char raw[16];
    char spec[SAN_SPEC_MAX];
    char *pem;
    long pem_len;
    int rc = -1;

    ERR_clear_error();
    if (san_spec(names, nnames, spec, sizeof(spec), err, errsz) != 0) {
        return -1;
    }
    pkey = EVP_EC_gen("prime256v1");
    if (pkey == NULL) {
        tls_err(err, errsz, "cannot make a P-256 key");
        return -1;
    }
    x = X509_new();
    if (x == NULL) {
        tls_err(err, errsz, "cannot make an X509 object");
        goto out;
    }
    if (X509_set_version(x, 2) != 1) {
        tls_err(err, errsz, "cannot set the certificate version");
        goto out;
    }
    if (RAND_bytes(raw, (int)sizeof(raw)) != 1) {
        tls_err(err, errsz, "no random serial");
        goto out;
    }
    raw[0] = (unsigned char)((raw[0] & 0x7f) | 0x01);   /* positive, non-zero */
    bn = BN_bin2bn(raw, (int)sizeof(raw), NULL);
    serial = bn != NULL ? BN_to_ASN1_INTEGER(bn, NULL) : NULL;
    if (serial == NULL) {
        tls_err(err, errsz, "cannot make a serial number");
        goto out;
    }
    if (X509_set_serialNumber(x, serial) != 1) {
        tls_err(err, errsz, "cannot set the serial number");
        goto out;
    }
    if (ASN1_TIME_set_string(X509_getm_notBefore(x), V5TLS_NOT_BEFORE) != 1 ||
        ASN1_TIME_set_string(X509_getm_notAfter(x), V5TLS_NOT_AFTER) != 1) {
        snprintf(err, errsz, "cannot set the validity window");
        goto out;
    }
    subj = X509_get_subject_name(x);
    if (subj == NULL ||
        X509_NAME_add_entry_by_txt(subj, "O", MBSTRING_ASC,
                                   (const unsigned char *)"V5 gateway", -1, -1, 0) != 1 ||
        X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC,
                                   (const unsigned char *)"v5-gateway", -1, -1, 0) != 1) {
        tls_err(err, errsz, "cannot set the subject");
        goto out;
    }
    if (X509_set_issuer_name(x, subj) != 1 || X509_set_pubkey(x, pkey) != 1) {
        tls_err(err, errsz, "cannot bind subject and key");
        goto out;
    }
    if (add_ext(x, NID_basic_constraints, "critical,CA:FALSE", err, errsz) != 0 ||
        add_ext(x, NID_key_usage, "critical,digitalSignature", err, errsz) != 0 ||
        add_ext(x, NID_ext_key_usage, "serverAuth", err, errsz) != 0 ||
        add_ext(x, NID_subject_key_identifier, "hash", err, errsz) != 0 ||
        add_ext(x, NID_subject_alt_name, spec, err, errsz) != 0) {
        goto out;
    }
    if (X509_sign(x, pkey, EVP_sha256()) <= 0) {
        tls_err(err, errsz, "cannot sign the certificate");
        goto out;
    }

    bo = BIO_new(BIO_s_mem());
    if (bo == NULL || PEM_write_bio_X509(bo, x) != 1) {
        tls_err(err, errsz, "cannot encode the certificate");
        goto out;
    }
    pem_len = BIO_get_mem_data(bo, &pem);
    if (pem_len <= 0 || lg_atomic_write_path_mode(cert, pem, (size_t)pem_len, CERT_MODE) != 0) {
        snprintf(err, errsz, "cannot write %.120s", cert);
        goto out;
    }
    BIO_free(bo);
    bo = BIO_new(BIO_s_mem());
    if (bo == NULL || PEM_write_bio_PrivateKey(bo, pkey, NULL, NULL, 0, NULL, NULL) != 1) {
        tls_err(err, errsz, "cannot encode the key");
        goto out;
    }
    pem_len = BIO_get_mem_data(bo, &pem);
    if (pem_len <= 0 || lg_atomic_write_path_mode(key, pem, (size_t)pem_len, KEY_MODE) != 0) {
        snprintf(err, errsz, "cannot write %.120s", key);
        goto out;
    }
    fp_of(x, fp, fpsz);
    rc = 0;

out:
    BIO_free(bo);
    ASN1_INTEGER_free(serial);
    BN_free(bn);
    X509_free(x);
    EVP_PKEY_free(pkey);
    return rc;
}

int v5tls_read_cert(const char *cert, char *fp, size_t fpsz, long long *left_s,
                    char *err, size_t errsz)
{
    static char buf[PEM_CAP];
    size_t len = 0;
    BIO *b = NULL;
    X509 *x = NULL;
    int rc = -1;

    if (lg_read_file(cert, buf, sizeof(buf) - 1, &len) != 0 || len == 0) {
        snprintf(err, errsz, "cannot read %.120s", cert);
        return -1;
    }
    buf[len] = '\0';
    ERR_clear_error();
    b = BIO_new_mem_buf(buf, (int)len);
    if (b == NULL) {
        snprintf(err, errsz, "cannot parse %.120s", cert);
        return -1;
    }
    x = PEM_read_bio_X509(b, NULL, NULL, NULL);
    if (x == NULL) {
        tls_err(err, errsz, "not a PEM certificate");
        goto out;
    }
    fp_of(x, fp, fpsz);
    if (left_s != NULL) {
        int days = 0;
        int secs = 0;
        if (ASN1_TIME_diff(&days, &secs, NULL, X509_get0_notAfter(x)) != 1) {
            *left_s = -1;
        } else {
            *left_s = (long long)days * 86400 + (long long)secs;
        }
    }
    rc = 0;

out:
    X509_free(x);
    BIO_free(b);
    return rc;
}

void v5tls_close(struct v5tls *t)
{
    if (t == NULL) {
        return;
    }
    if (t->ctx != NULL) {
        SSL_CTX_free((SSL_CTX *)t->ctx);
        t->ctx = NULL;
    }
}

int v5tls_open(struct v5tls *t, const char *cert, const char *key,
               const char *const *names, int nnames, char *err, size_t errsz)
{
    SSL_CTX *ctx;

    memset(t, 0, sizeof(*t));
    snprintf(t->cert, sizeof(t->cert), "%s", cert);
    snprintf(t->key, sizeof(t->key), "%s", key);
    if (v5tls_read_cert(cert, t->fp, sizeof(t->fp), &t->left_s, err, errsz) != 0 ||
        t->left_s <= 0) {
        /* Absent, unreadable or expired: the box mints its own, and says so in
         * the log. An expired one is replaced rather than trusted. */
        if (v5tls_make_cert(cert, key, names, nnames, t->fp, sizeof(t->fp), err, errsz) != 0) {
            return -1;
        }
        (void)v5tls_read_cert(cert, t->fp, sizeof(t->fp), &t->left_s, err, errsz);
    }

    ERR_clear_error();
    ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == NULL) {
        tls_err(err, errsz, "cannot make a TLS context");
        return -1;
    }
    (void)SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    (void)SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION |
                                       SSL_OP_CIPHER_SERVER_PREFERENCE | SSL_OP_NO_TICKET);
    (void)SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE |
                                    SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    (void)SSL_CTX_set_num_tickets(ctx, 0);
    if (SSL_CTX_set_cipher_list(ctx, "ECDHE+AESGCM:ECDHE+CHACHA20") != 1 ||
        SSL_CTX_use_certificate_file(ctx, cert, SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1) {
        tls_err(err, errsz, "the certificate and the key do not work together");
        SSL_CTX_free(ctx);
        return -1;
    }
    t->ctx = ctx;
    return 0;
}

void *v5tls_session(struct v5tls *t, int fd)
{
    SSL *s;

    if (t == NULL || t->ctx == NULL) {
        return NULL;
    }
    s = SSL_new((SSL_CTX *)t->ctx);
    if (s == NULL) {
        return NULL;
    }
    if (SSL_set_fd(s, fd) != 1) {
        SSL_free(s);
        return NULL;
    }
    SSL_set_accept_state(s);
    return s;
}

int v5tls_handshake(void *session)
{
    SSL *s = session;
    int r;
    int e;

    if (s == NULL) {
        return -1;
    }
    ERR_clear_error();
    r = SSL_accept(s);
    if (r == 1) {
        return 1;
    }
    e = SSL_get_error(s, r);
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
        return 0;
    }
    return -1;
}

long v5tls_read(void *session, void *buf, size_t n)
{
    SSL *s = session;
    int r;
    int e;

    if (s == NULL) {
        return -1;
    }
    ERR_clear_error();
    r = SSL_read(s, buf, n > (size_t)INT_MAX ? INT_MAX : (int)n);
    if (r > 0) {
        return r;
    }
    e = SSL_get_error(s, r);
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
        return -2;
    }
    if (e == SSL_ERROR_ZERO_RETURN) {
        return 0;
    }
    return -1;
}

long v5tls_write(void *session, const void *buf, size_t n, int wait_ms)
{
    SSL *s = session;
    const char *p = buf;
    size_t left = n;
    int waited = 0;

    if (s == NULL) {
        return -1;
    }
    while (left > 0) {
        int chunk = left > 16384 ? 16384 : (int)left;
        int r;

        ERR_clear_error();
        r = SSL_write(s, p, chunk);
        if (r > 0) {
            p += r;
            left -= (size_t)r;
            continue;
        }
        {
            int e = SSL_get_error(s, r);
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                struct pollfd pfd;
                int w;

                if (waited >= wait_ms) {
                    return -1;
                }
                pfd.fd = SSL_get_fd(s);
                pfd.events = e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
                pfd.revents = 0;
                w = poll(&pfd, 1, WRITE_STEP_MS);
                waited += WRITE_STEP_MS;
                if (w < 0 && errno != EINTR) {
                    return -1;
                }
                continue;
            }
        }
        return -1;
    }
    return (long)n;
}

void v5tls_free(void *session)
{
    SSL *s = session;

    if (s == NULL) {
        return;
    }
    (void)SSL_shutdown(s);
    SSL_free(s);
}
