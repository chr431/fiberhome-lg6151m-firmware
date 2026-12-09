/* plugin_fakeportal - a network of the suite's own, for the uplink runner's
 * broker (ADR-0054, section 9).
 *
 * The broker speaks only over the link's device, to the link's own resolvers,
 * and verifies TLS against the image's trust store. To prove that on a host
 * this program makes a link it owns: a network namespace with nothing in it
 * but the loopback, brought up, and on that loopback a resolver, an HTTP
 * server, an HTTPS server with certificates made at run time, and a state bus
 * that says whether the clock is set. The command it is given - the runner -
 * runs inside the namespace, and this program exits with its status.
 *
 * Usage: plugin_fakeportal DIR [--unsynced] [--untrusted | --wrong-name]
 *                            [--eap | --eap-noise] -- CMD [ARG...]
 *
 * DIR is the suite's venue. Written there, for the suite to judge:
 *   ca.pem        the trust store the runner is given: the authority made here
 *   leaf.sha256   the leaf certificate's SHA-256, as the broker reports it
 *   bus.sock      the state bus
 *   dns.log       one line a query: the name, and the type asked
 *   requests.log  one request a time: for TLS the server name asked for
 *                 (a line "tls sni=NAME"), the request line, the headers as
 *                 they came, a blank line, the body
 *   eap.log       with --eap, one line an EAPOL frame the authenticator saw
 *                 (rx) or sent (tx), as it was on the wire: the addresses of
 *                 its header, the ethertype, the body's length and its bytes
 * Nothing here is the product: every answer is a fixture.
 *
 * The HTTPS server shows portal.test's certificate, which the authority made
 * here signed - unless told otherwise: --untrusted shows one that claims the
 * same name and nobody signed, --wrong-name one the authority signed for
 * another name. --unsynced makes the bus say the clock is not set.
 *
 * --eap adds a wire (the design's 9.3): a pair of virtual devices, veth0 for
 * the link - the device the runner is given - and veth1 for an authenticator
 * that answers as one does: a Start with a request for the identity, an
 * identity with an MD5 challenge, any other response with a success.
 * --eap-noise has the authenticator send, before its first answer, three frames
 * a supplicant must not be given: an EAPOL frame to an address that is not
 * the link's; one with a body longer than a body may be; and one that leaves
 * the link from the box itself - another process's, which the runner's socket
 * never hears, because the kernel hands a device's outgoing frames only to
 * the taps opened for every protocol. The third pins that fact of the kernel,
 * which the runner's own rule is written against.
 *
 * The names the resolver knows (an A query, which is all the broker sends):
 *   portal.test, big.test, chunk.test, redir.test   127.0.0.1, the link's own
 *   mapped.test      an AAAA record: IPv4 in its IPv6-mapped form
 *   guest.test       192.168.10.7, inside the model's guest bridge
 *   bearer.test      10.0.0.5, inside the bearer's subnet
 *   lan.test         192.168.9.5, inside the LAN
 *   other.test       127.0.0.2, loopback and not the link's own address
 *   v6.test          an AAAA record: IPv6 only
 *   anything else    does not resolve
 *
 * What the servers answer, by the Host of the request:
 *   big.test       70000 bytes, more than one record holds
 *   chunk.test     a chunked body
 *   redir.test     302, to http://portal.test/next
 *   a HEAD         200, the length of the body and none of it
 *   a POST         200, the body it was sent, back
 *   anything else  200, "hello portal"
 * Original code, MIT (a test fixture).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_link.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#define EXIT_NO_NAMESPACE 77     /* the venue cannot make the network */
#define EXIT_SETUP 78

#define REQUEST_MAX 32768
#define HELLO "hello portal"
#define BIG_BYTES 70000

static char g_dir[96];           /* short enough for a socket's path under it */
static X509 *g_leaf, *g_bad, *g_other;
static EVP_PKEY *g_leaf_key, *g_bad_key;

static int usage(void)
{
    fprintf(stderr,
            "usage: plugin_fakeportal DIR [--unsynced] [--untrusted | --wrong-name] "
            "[--eap | --eap-noise] -- CMD [ARG...]\n");
    return 2;
}

/* ---- what the suite reads back -------------------------------------------- */

static void log_open(const char *name)
{
    char path[600];
    int fd;

    snprintf(path, sizeof(path), "%s/%s", g_dir, name);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        close(fd);
    }
}

static void log_text(const char *name, const char *text, size_t len)
{
    char path[600];
    int fd;

    snprintf(path, sizeof(path), "%s/%s", g_dir, name);
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd >= 0) {
        while (len > 0) {
            ssize_t n = write(fd, text, len);

            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            text += n;
            len -= (size_t)n;
        }
        close(fd);
    }
}

/* ---- the certificates, made at run time ------------------------------------ */

static EVP_PKEY *new_key(void)
{
    return EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-256");
}

/* One certificate: an authority's, or a leaf's for the name `cn`, signed by
 * `signer_key`. NULL when it could not be made. */
static X509 *new_cert(const char *cn, int is_ca, X509 *issuer, EVP_PKEY *signer_key,
                      EVP_PKEY *subject_key, long serial)
{
    X509 *x = X509_new();
    X509_NAME *name = X509_NAME_new();
    X509_EXTENSION *e;
    char text[128];

    if (x == NULL || name == NULL) {
        X509_NAME_free(name);
        X509_free(x);
        return NULL;
    }
    (void)X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0);
    (void)X509_set_version(x, 2);
    (void)ASN1_INTEGER_set(X509_get_serialNumber(x), serial);
    (void)X509_set_issuer_name(x, issuer != NULL ? X509_get_subject_name(issuer) : name);
    (void)X509_set_subject_name(x, name);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 7 * 86400);
    X509_NAME_free(name);
    if (X509_set_pubkey(x, subject_key) != 1) {
        X509_free(x);
        return NULL;
    }
    if (is_ca) {
        e = X509V3_EXT_conf_nid(NULL, NULL, NID_basic_constraints, "critical,CA:TRUE");
    } else {
        /* The broker checks the name it connected to against the certificate
         * (X509_VERIFY_PARAM_set1_host), which reads this extension. */
        snprintf(text, sizeof(text), "DNS:%s", cn);
        e = X509V3_EXT_conf_nid(NULL, NULL, NID_subject_alt_name, text);
    }
    if (e == NULL || !X509_add_ext(x, e, -1)) {
        X509_EXTENSION_free(e);
        X509_free(x);
        return NULL;
    }
    X509_EXTENSION_free(e);
    if (X509_sign(x, signer_key, EVP_sha256()) == 0) {
        X509_free(x);
        return NULL;
    }
    return x;
}

/* The authority; the leaf it signed; a certificate that claims the leaf's
 * name and is nobody's; and one the authority signed for another name. 0
 * when they were made, and the trust store and the leaf's digest were
 * written into the venue. */
static int make_certificates(void)
{
    EVP_PKEY *ca_key = new_key(), *stranger_key = new_key();
    X509 *ca = NULL;
    BIO *out;
    char path[600], hex[67];
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdlen = 0;
    int i, rc = -1;

    g_leaf_key = new_key();
    if (ca_key == NULL || stranger_key == NULL || g_leaf_key == NULL) {
        goto done;
    }
    g_bad_key = stranger_key;      /* kept: the server signs nothing, but owns it */
    ca = new_cert("V5 fixture CA", 1, NULL, ca_key, ca_key, 1);
    g_leaf = new_cert("portal.test", 0, ca, ca_key, g_leaf_key, 2);
    g_bad = new_cert("portal.test", 0, NULL, stranger_key, stranger_key, 3);
    g_other = new_cert("elsewhere.test", 0, ca, ca_key, g_leaf_key, 4);
    if (ca == NULL || g_leaf == NULL || g_bad == NULL || g_other == NULL) {
        goto done;
    }
    snprintf(path, sizeof(path), "%s/ca.pem", g_dir);
    out = BIO_new_file(path, "w");
    if (out == NULL || PEM_write_bio_X509(out, ca) != 1) {
        BIO_free(out);
        goto done;
    }
    BIO_free(out);
    X509_free(ca);
    ca = NULL;
    if (X509_digest(g_leaf, EVP_sha256(), md, &mdlen) != 1 || mdlen != 32) {
        goto done;
    }
    for (i = 0; i < 32; i++) {
        snprintf(hex + 2 * i, 3, "%02x", md[i]);
    }
    snprintf(hex + 64, 2, "\n");
    log_open("leaf.sha256");
    log_text("leaf.sha256", hex, 65);
    rc = 0;
done:
    X509_free(ca);
    EVP_PKEY_free(ca_key);
    return rc;
}

static SSL_CTX *tls_context(X509 *cert, EVP_PKEY *key)
{
    SSL_CTX *c = SSL_CTX_new(TLS_server_method());

    if (c == NULL) {
        return NULL;
    }
    SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
    SSL_CTX_set_options(c, SSL_OP_NO_COMPRESSION);
    if (SSL_CTX_use_certificate(c, cert) != 1 || SSL_CTX_use_PrivateKey(c, key) != 1) {
        SSL_CTX_free(c);
        return NULL;
    }
    return c;
}

/* ---- the network ----------------------------------------------------------- */

static int lo_up(void)
{
    struct ifreq ifr;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        return -1;
    }
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) != 0) {
        close(fd);
        return -1;
    }
    ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(fd, SIOCSIFFLAGS, &ifr) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int listener(int type, int port)
{
    struct sockaddr_in sa;
    int fd = socket(AF_INET, type | SOCK_CLOEXEC, 0);
    int one = 1;

    if (fd < 0) {
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        (type == SOCK_STREAM && listen(fd, 16) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int bus_listener(void)
{
    struct sockaddr_un un;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        return -1;
    }
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s/bus.sock", g_dir);
    (void)unlink(un.sun_path);
    if (bind(fd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ---- the resolver ---------------------------------------------------------- */

/* The name in the question, from `*off` (labels only: a question carries no
 * pointer), lower-case as it came. -1 when it is not a name. */
static int qname(const unsigned char *q, int n, int *off, char *name, size_t cap)
{
    int at = *off, len = 0;

    for (;;) {
        int l;

        if (at >= n) {
            return -1;
        }
        l = q[at++];
        if (l == 0) {
            break;
        }
        if (l > 63 || at + l > n || len + l + 2 > (int)cap) {
            return -1;
        }
        if (len > 0) {
            name[len++] = '.';
        }
        memcpy(name + len, q + at, (size_t)l);
        len += l;
        at += l;
    }
    name[len] = '\0';
    *off = at;
    return len;
}

/* 0: no such name. 1: an A record, its four bytes. 2: an AAAA record, its
 * sixteen. */
static int lookup(const char *name, unsigned char rdata[16])
{
    static const unsigned char mapped[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1};
    static const unsigned char v6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static const struct {
        const char *name;
        unsigned char a[4];
    } names[] = {
        {"portal.test", {127, 0, 0, 1}}, {"big.test", {127, 0, 0, 1}},
        {"chunk.test", {127, 0, 0, 1}},  {"redir.test", {127, 0, 0, 1}},
        {"guest.test", {192, 168, 10, 7}}, {"bearer.test", {10, 0, 0, 5}},
        {"lan.test", {192, 168, 9, 5}},  {"other.test", {127, 0, 0, 2}},
    };
    size_t i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(name, names[i].name) == 0) {
            memcpy(rdata, names[i].a, 4);
            return 1;
        }
    }
    if (strcmp(name, "mapped.test") == 0) {
        memcpy(rdata, mapped, 16);
        return 2;
    }
    if (strcmp(name, "v6.test") == 0) {
        memcpy(rdata, v6, 16);
        return 2;
    }
    return 0;
}

static void dns_answer(int fd)
{
    unsigned char q[512], r[620], rdata[16];
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    char name[256], line[300];
    int n, off = 12, kind, at, an = 0;
    unsigned flags;

    n = (int)recvfrom(fd, q, sizeof(q), 0, (struct sockaddr *)&peer, &plen);
    if (n < 17 || qname(q, n, &off, name, sizeof(name)) < 0 || off + 4 > n) {
        return;
    }
    if (q[off] != 0 || q[off + 1] != 1) {
        return;                     /* the broker asks A, and nothing else */
    }
    snprintf(line, sizeof(line), "%s A\n", name);
    log_text("dns.log", line, strlen(line));
    kind = lookup(name, rdata);
    memset(r, 0, sizeof(r));
    r[0] = q[0];
    r[1] = q[1];
    flags = 0x8180u | (kind == 0 ? 3u : 0u);
    r[2] = (unsigned char)(flags >> 8);
    r[3] = (unsigned char)(flags & 0xff);
    r[5] = 1;                       /* one question, the one that came */
    memcpy(r + 12, q + 12, (size_t)(off + 4 - 12));
    at = off + 4;
    if (kind != 0) {
        int rdlen = kind == 1 ? 4 : 16;

        an = 1;
        r[at++] = 0xc0;             /* the name in the question */
        r[at++] = 0x0c;
        r[at++] = 0;
        r[at++] = (unsigned char)(kind == 1 ? 1 : 28);
        r[at++] = 0;
        r[at++] = 1;                /* class IN */
        r[at++] = 0;
        r[at++] = 0;
        r[at++] = 0;
        r[at++] = 60;               /* sixty seconds */
        r[at++] = 0;
        r[at++] = (unsigned char)rdlen;
        memcpy(r + at, rdata, (size_t)rdlen);
        at += rdlen;
    }
    r[7] = (unsigned char)an;
    (void)!sendto(fd, r, (size_t)at, 0, (struct sockaddr *)&peer, plen);
}

/* ---- the servers ----------------------------------------------------------- */

struct wire {
    int fd;
    SSL *ssl;
};

struct request {
    char text[REQUEST_MAX + 1];     /* the head and the body, as they came */
    size_t len;
    size_t head_end;                /* 0 while the head is not whole: through its last CRLF */
    size_t body_at;
    size_t body_len;
    char method[12], target[1024];
};

static int wire_write(struct wire *w, const void *buf, size_t len)
{
    const unsigned char *p = buf;

    while (len > 0) {
        size_t n;

        if (w->ssl != NULL) {
            int k = SSL_write(w->ssl, p, (int)(len > 16384 ? 16384 : len));

            if (k <= 0) {
                return -1;
            }
            n = (size_t)k;
        } else {
            ssize_t k = write(w->fd, p, len);

            if (k < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -1;
            }
            n = (size_t)k;
        }
        p += n;
        len -= n;
    }
    return 0;
}

static ssize_t wire_read(struct wire *w, void *buf, size_t cap)
{
    if (w->ssl != NULL) {
        int k = SSL_read(w->ssl, buf, (int)cap);

        return k <= 0 ? -1 : k;
    }
    return read(w->fd, buf, cap);
}

static void timeouts(int fd, int ms)
{
    struct timeval tv;

    tv.tv_sec = ms / 1000;
    tv.tv_usec = (suseconds_t)(ms % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* A header's value in the request, whatever the case of its name; NULL when
 * the request has none. */
static const char *req_header(const struct request *r, const char *name, size_t *vlen)
{
    size_t at = 0, nlen = strlen(name);

    while (at < r->head_end && r->text[at] != '\n') {
        at++;                      /* the request line */
    }
    if (at >= r->head_end) {
        return NULL;
    }
    at++;
    while (at + 2 < r->head_end) {
        size_t eol = at, colon;

        while (eol < r->head_end && r->text[eol] != '\r') {
            eol++;
        }
        if (eol + 1 >= r->head_end || r->text[eol + 1] != '\n') {
            break;
        }
        colon = at;
        while (colon < eol && r->text[colon] != ':') {
            colon++;
        }
        if (colon < eol && colon - at == nlen) {
            size_t i, vs, ve;

            for (i = 0; i < nlen; i++) {
                char a = r->text[at + i];

                if (a >= 'A' && a <= 'Z') {
                    a = (char)(a + 32);
                }
                if (a != name[i]) {
                    break;
                }
            }
            if (i == nlen) {
                vs = colon + 1;
                ve = eol;
                while (vs < ve && (r->text[vs] == ' ' || r->text[vs] == '\t')) {
                    vs++;
                }
                while (ve > vs && (r->text[ve - 1] == ' ' || r->text[ve - 1] == '\t')) {
                    ve--;
                }
                *vlen = ve - vs;
                return r->text + vs;
            }
        }
        at = eol + 2;
    }
    return NULL;
}

/* 0 when the whole request came: its head, and the body its length promised. */
static int read_request(struct wire *w, struct request *r)
{
    memset(r, 0, sizeof(*r));
    for (;;) {
        ssize_t n;

        if (r->head_end == 0) {
            const char *end = strstr(r->text, "\r\n\r\n");

            if (end != NULL) {
                r->head_end = (size_t)(end - r->text) + 2;
                r->body_at = (size_t)(end - r->text) + 4;
            }
        }
        if (r->head_end != 0) {
            size_t vlen = 0, want = 0, i;
            const char *v = req_header(r, "content-length", &vlen);

            for (i = 0; v != NULL && i < vlen && v[i] >= '0' && v[i] <= '9'; i++) {
                want = want * 10 + (size_t)(v[i] - '0');
            }
            if (v == NULL || (i == vlen && r->len >= r->body_at + want)) {
                r->body_len = v == NULL ? 0 : want;
                if (sscanf(r->text, "%11s %1023s", r->method, r->target) != 2) {
                    return -1;
                }
                return 0;
            }
        }
        if (r->len >= sizeof(r->text) - 1) {
            return -1;
        }
        n = wire_read(w, r->text + r->len, sizeof(r->text) - 1 - r->len);
        if (n <= 0) {
            return -1;
        }
        r->len += (size_t)n;
        r->text[r->len] = '\0';
    }
}

/* The head as it came, its carriage returns left out - so that the suite
 * reads it as lines - then a blank line, then the body. */
static void log_request(const struct request *r)
{
    size_t i, at = 0;

    for (i = 0; i < r->head_end; i++) {
        if (r->text[i] == '\r') {
            log_text("requests.log", r->text + at, i - at);
            at = i + 1;
        }
    }
    log_text("requests.log", r->text + at, r->head_end - at);
    log_text("requests.log", "\n", 1);
    if (r->body_len > 0) {
        log_text("requests.log", r->text + r->body_at, r->body_len);
        log_text("requests.log", "\n", 1);
    }
}

static void respond(struct wire *w, const struct request *r)
{
    static const char chunked[] =
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n\r\n"
        "a\r\nchunk-one|\r\na\r\nchunk-two|\r\nb\r\nchunk-three\r\n0\r\n\r\n";
    static char piece[1024];
    char head[512], host[128];
    size_t hl = 0;
    const char *v = req_header(r, "host", &hl);
    char *colon;
    int n, i;

    memset(host, 0, sizeof(host));
    if (v != NULL) {
        memcpy(host, v, hl < sizeof(host) - 1 ? hl : sizeof(host) - 1);
    }
    colon = strchr(host, ':');
    if (colon != NULL) {
        *colon = '\0';
    }
    if (strcmp(host, "big.test") == 0) {
        memset(piece, 'b', sizeof(piece));
        n = snprintf(head, sizeof(head),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %d\r\n\r\n",
                     BIG_BYTES);
        if (wire_write(w, head, (size_t)n) == 0) {
            for (i = 0; i < BIG_BYTES; i += (int)sizeof(piece)) {
                size_t left = (size_t)(BIG_BYTES - i);

                if (wire_write(w, piece, left < sizeof(piece) ? left : sizeof(piece)) != 0) {
                    break;         /* the broker stopped at its record's end */
                }
            }
        }
    } else if (strcmp(host, "chunk.test") == 0) {
        (void)wire_write(w, chunked, sizeof(chunked) - 1);
    } else if (strcmp(host, "redir.test") == 0) {
        n = snprintf(head, sizeof(head),
                     "HTTP/1.1 302 Found\r\nLocation: http://portal.test/next\r\nContent-Length: 0\r\n\r\n");
        (void)wire_write(w, head, (size_t)n);
    } else if (strcmp(r->method, "HEAD") == 0) {
        n = snprintf(head, sizeof(head), "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n",
                     (int)strlen(HELLO));
        (void)wire_write(w, head, (size_t)n);
    } else if (strcmp(r->method, "POST") == 0) {
        n = snprintf(head, sizeof(head),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/x-www-form-urlencoded\r\nX-Echo: 1\r\n"
                     "Content-Length: %d\r\n\r\n", (int)r->body_len);
        if (wire_write(w, head, (size_t)n) == 0 && r->body_len > 0) {
            (void)wire_write(w, r->text + r->body_at, r->body_len);
        }
    } else {
        n = snprintf(head, sizeof(head),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nX-Portal: 1\r\nContent-Length: %d\r\n\r\n",
                     (int)strlen(HELLO));
        if (wire_write(w, head, (size_t)n) == 0) {
            (void)wire_write(w, HELLO, strlen(HELLO));
        }
    }
}

/* One connection, in a process of its own: it never holds the loop up. */
static void handle(int fd, SSL_CTX *ctx)
{
    static struct request r;
    struct wire w;
    char line[128];

    (void)signal(SIGPIPE, SIG_IGN);
    timeouts(fd, 5000);
    memset(&w, 0, sizeof(w));
    w.fd = fd;
    if (ctx != NULL) {
        const char *sni;

        w.ssl = SSL_new(ctx);
        if (w.ssl == NULL || SSL_set_fd(w.ssl, fd) != 1 || SSL_accept(w.ssl) <= 0) {
            _exit(0);               /* the broker refused the certificate: the plugin's word says so */
        }
        sni = SSL_get_servername(w.ssl, TLSEXT_NAMETYPE_host_name);
        snprintf(line, sizeof(line), "tls sni=%s\n", sni != NULL ? sni : "-");
        log_text("requests.log", line, strlen(line));
    }
    if (read_request(&w, &r) == 0) {
        log_request(&r);
        respond(&w, &r);
    }
    if (w.ssl != NULL) {
        /* No waiting for the far end's close: the answer is what was asked. */
        SSL_set_shutdown(w.ssl, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
        SSL_free(w.ssl);
    }
    _exit(0);
}

static void spawn(int listen_fd, SSL_CTX *ctx)
{
    int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);

    if (fd < 0) {
        return;
    }
    if (fork() == 0) {
        close(listen_fd);
        handle(fd, ctx);
    }
    close(fd);
}

/* The state bus, as far as the runner asks of it: whether the clock is set. */
static void bus_answer(int fd, int synced)
{
    int c = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
    char line[256], reply[32];
    size_t n = 0;

    if (c < 0) {
        return;
    }
    timeouts(c, 3000);
    while (n < sizeof(line) - 1) {
        char ch;
        ssize_t k = read(c, &ch, 1);

        if (k <= 0 || ch == '\n') {
            break;
        }
        line[n++] = ch;
    }
    line[n] = '\0';
    if (strncmp(line, "GET time.synced", 15) == 0) {
        snprintf(reply, sizeof(reply), "OK %d\n", synced);
    } else {
        snprintf(reply, sizeof(reply), "ERR no such fact\n");
    }
    (void)!write(c, reply, strlen(reply));
    close(c);
}

/* ---- the wire, for eap: two virtual devices and an authenticator ------------ */

#define EAP_SUPP "veth0"
#define EAP_AUTH "veth1"
#define EAP_BODY_LOGGED 64                 /* a body's first bytes, in a line of eap.log */
#define EAP_NOISE_BODY 1600                /* more than the 1500 a body may be */

/* The two ends' addresses, as bytes: no address is written as one in this
 * tree - the leak gate keeps every one out, a sample's as well. */
static const unsigned char eap_supp_addr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};   /* the link's own */
static const unsigned char eap_auth_addr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};   /* the authenticator's */

#ifndef VETH_INFO_PEER
#define VETH_INFO_PEER 1
#endif

static unsigned g_eap_rx, g_eap_tx;        /* the frames the authenticator saw, and sent */
static int g_eap_noise;                    /* frames to send first that a supplicant must not be given */
static int g_eap_local = -1;               /* a socket on the link's end: another process of the box's */

static void msg_put(struct nlmsghdr *n, const void *data, size_t len)
{
    size_t at = NLMSG_ALIGN(n->nlmsg_len);

    memcpy((char *)n + at, data, len);
    n->nlmsg_len = (unsigned)(at + len);
}

static struct rtattr *attr_start(struct nlmsghdr *n, unsigned type)
{
    struct rtattr *rta = (struct rtattr *)((char *)n + NLMSG_ALIGN(n->nlmsg_len));
    struct rtattr head;

    head.rta_type = (unsigned short)type;
    head.rta_len = (unsigned short)RTA_LENGTH(0);
    msg_put(n, &head, sizeof(head));
    return rta;
}

static void attr_end(struct nlmsghdr *n, struct rtattr *rta)
{
    rta->rta_len = (unsigned short)((char *)n + n->nlmsg_len - (char *)rta);
}

static void attr_put(struct nlmsghdr *n, unsigned type, const void *data, size_t len)
{
    struct rtattr *rta = attr_start(n, type);

    msg_put(n, data, len);
    attr_end(n, rta);
}

/* One request to the kernel's routing sockets, and its acknowledgement. */
static int nl_talk(struct nlmsghdr *n)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    char buf[4096];
    int err = -1;
    ssize_t len;

    if (fd < 0) {
        return -1;
    }
    n->nlmsg_seq = 1;
    n->nlmsg_pid = 0;
    if (send(fd, n, n->nlmsg_len, 0) < 0) {
        close(fd);
        return -1;
    }
    for (;;) {
        struct nlmsghdr *h;
        unsigned rem;

        len = recv(fd, buf, sizeof(buf), 0);
        if (len < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (h = (struct nlmsghdr *)buf, rem = (unsigned)len; NLMSG_OK(h, rem);
             h = NLMSG_NEXT(h, rem)) {
            if (h->nlmsg_seq != 1 || h->nlmsg_type != NLMSG_ERROR) {
                continue;
            }
            err = ((const struct nlmsgerr *)NLMSG_DATA(h))->error;
            if (err != 0) {
                errno = -err;
                err = -1;
            }
            close(fd);
            return err;
        }
    }
    close(fd);
    return err;
}

/* The pair, by a request of the kernel's own: no `ip` is asked of the venue. */
static int veth_pair(const char *a, const char *b)
{
    struct {
        struct nlmsghdr n;
        struct ifinfomsg i;
        char buf[512];
    } req;
    struct rtattr *link, *data, *peer;
    struct ifinfomsg peer_info;

    memset(&req, 0, sizeof(req));
    req.n.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
    req.n.nlmsg_type = RTM_NEWLINK;
    req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
    req.i.ifi_family = AF_UNSPEC;
    attr_put(&req.n, IFLA_IFNAME, a, strlen(a) + 1);
    link = attr_start(&req.n, IFLA_LINKINFO);
    attr_put(&req.n, IFLA_INFO_KIND, "veth", 5);
    data = attr_start(&req.n, IFLA_INFO_DATA);
    peer = attr_start(&req.n, VETH_INFO_PEER);
    memset(&peer_info, 0, sizeof(peer_info));
    msg_put(&req.n, &peer_info, sizeof(peer_info));
    attr_put(&req.n, IFLA_IFNAME, b, strlen(b) + 1);
    attr_end(&req.n, peer);
    attr_end(&req.n, data);
    attr_end(&req.n, link);
    return nl_talk(&req.n);
}

static int if_named(struct ifreq *ifr, const char *name)
{
    if (strlen(name) >= sizeof(ifr->ifr_name)) {
        return -1;
    }
    memset(ifr, 0, sizeof(*ifr));
    memcpy(ifr->ifr_name, name, strlen(name) + 1);
    return 0;
}

/* One end of the pair: its address, set while it is down as a real one's is,
 * and then up. */
static int veth_end(const char *name, const unsigned char *addr)
{
    struct ifreq ifr;
    int fd, rc = -1;

    if (if_named(&ifr, name) != 0) {
        return -1;
    }
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    memcpy(ifr.ifr_hwaddr.sa_data, addr, 6);
    ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
    if (ioctl(fd, SIOCSIFHWADDR, &ifr) != 0) {
        goto out;
    }
    /* Room for a frame longer than an Ethernet frame's most: the noise one. */
    ifr.ifr_mtu = 9000;
    if (ioctl(fd, SIOCSIFMTU, &ifr) != 0) {
        goto out;
    }
    if (if_named(&ifr, name) != 0 || ioctl(fd, SIOCGIFFLAGS, &ifr) != 0) {
        goto out;
    }
    ifr.ifr_flags |= IFF_UP;
    if (ioctl(fd, SIOCSIFFLAGS, &ifr) != 0) {
        goto out;
    }
    rc = 0;
out:
    close(fd);
    return rc;
}

static int eap_listener(void)
{
    struct sockaddr_ll sll;
    unsigned int ifindex = if_nametoindex(EAP_AUTH);
    int fd;

    if (ifindex == 0) {
        return -1;
    }
    fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_PAE));
    if (fd < 0) {
        return -1;
    }
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_PAE);
    sll.sll_ifindex = (int)ifindex;
    if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* A socket on the link's end, for no protocol: it hears nothing, and what it
 * sends leaves the link as another process's frame would. */
static int eap_local_socket(void)
{
    struct sockaddr_ll sll;
    unsigned int ifindex = if_nametoindex(EAP_SUPP);
    int fd;

    if (ifindex == 0) {
        return -1;
    }
    fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_ifindex = (int)ifindex;
    if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* One line in eap.log: a frame as it was on the wire. The body's length is
 * what the EAPOL header says it holds, as the runner reads it: a short frame
 * is padded on the wire, and the padding is nobody's. */
static void eap_log(const char *way, const unsigned char *frame, size_t n)
{
    char line[600];
    size_t body = n > 14 ? n - 14 : 0;
    unsigned want;
    int o;

    if (body >= 4) {
        want = ((unsigned)frame[16] << 8) | frame[17];
        if (4 + want <= body) {
            body = 4 + want;
        }
    }
    o = snprintf(line, sizeof(line), "%s %u dst=%02x:%02x:%02x:%02x:%02x:%02x "
                                    "src=%02x:%02x:%02x:%02x:%02x:%02x type=%02x%02x len=%zu body=",
                 way, strcmp(way, "rx") == 0 ? g_eap_rx : g_eap_tx, frame[0], frame[1], frame[2],
                 frame[3], frame[4], frame[5], frame[6], frame[7], frame[8], frame[9], frame[10],
                 frame[11], frame[12], frame[13], body);
    for (size_t i = 0; i < body && i < EAP_BODY_LOGGED && o > 0 && (size_t)o < sizeof(line) - 4;
         i++) {
        o += snprintf(line + o, sizeof(line) - (size_t)o, "%02x", frame[14 + i]);
    }
    if (body > EAP_BODY_LOGGED && o > 0 && (size_t)o < sizeof(line) - 4) {
        o += snprintf(line + o, sizeof(line) - (size_t)o, "...");
    }
    if (o > 0 && (size_t)o < sizeof(line) - 1) {
        snprintf(line + o, sizeof(line) - (size_t)o, "\n");
        log_text("eap.log", line, strlen(line));
    }
}

/* One frame from the authenticator, padded to an Ethernet frame's least length. */
static void eap_reply(int fd, const unsigned char *dst, const unsigned char *body, size_t len)
{
    static unsigned char frame[14 + EAP_NOISE_BODY];
    struct sockaddr_ll sll;
    const unsigned char *src = eap_auth_addr;
    unsigned int ifindex = if_nametoindex(EAP_AUTH);
    size_t n = 14 + len;

    if (ifindex == 0 || len > EAP_NOISE_BODY) {
        return;
    }
    if (n < 60) {
        n = 60;
    }
    memset(frame, 0, sizeof(frame));
    memcpy(frame, dst, 6);
    memcpy(frame + 6, src, 6);
    frame[12] = 0x88;
    frame[13] = 0x8e;
    memcpy(frame + 14, body, len);
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_PAE);
    sll.sll_ifindex = (int)ifindex;
    sll.sll_halen = 6;
    memcpy(sll.sll_addr, dst, 6);
    if (sendto(fd, frame, n, 0, (struct sockaddr *)&sll, sizeof(sll)) == (ssize_t)n) {
        g_eap_tx++;
        eap_log("tx", frame, n);
    }
}

/* What a supplicant must not be given (--eap-noise): an EAPOL frame to an
 * address that is not the link's, one with a body longer than a body may be,
 * and one that leaves the link from the box itself - another process's, which
 * a socket bound to a protocol never hears. The real answer follows them. */
static void eap_send_noise(int fd)
{
    static unsigned char big[EAP_NOISE_BODY];
    static const unsigned char stray[8] = {1, 0, 0, 4, 1, 9, 0, 4};    /* a Request, to nobody */
    static const unsigned char local[8] = {1, 0, 0, 4, 1, 10, 0, 4};   /* a Request, from the box */
    static const unsigned char local_src[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x11};
    unsigned char frame[60];
    struct sockaddr_ll sll;
    unsigned int ifindex = if_nametoindex(EAP_SUPP);
    const unsigned char group[6] = {0x01, 0x80, 0xc2, 0x00, 0x00, 0x03};
    const unsigned char other[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x09};

    eap_reply(fd, other, stray, sizeof(stray));
    memset(big, 0x6e, sizeof(big));
    big[0] = 1;
    big[2] = (unsigned char)((EAP_NOISE_BODY - 4) >> 8);
    big[3] = (unsigned char)(EAP_NOISE_BODY - 4);          /* says 1596, and the frame carries it */
    eap_reply(fd, group, big, sizeof(big));
    if (g_eap_local < 0 || ifindex == 0) {
        return;
    }
    memset(frame, 0, sizeof(frame));
    memcpy(frame, group, 6);
    memcpy(frame + 6, local_src, 6);
    frame[12] = 0x88;
    frame[13] = 0x8e;
    memcpy(frame + 14, local, sizeof(local));
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_ifindex = (int)ifindex;
    sll.sll_halen = 6;
    memcpy(sll.sll_addr, group, 6);
    if (sendto(g_eap_local, frame, sizeof(frame), 0, (struct sockaddr *)&sll, sizeof(sll)) ==
        (ssize_t)sizeof(frame)) {
        g_eap_tx++;
        eap_log("tx", frame, sizeof(frame));
    }
}

/* The authenticator, as far as an exchange goes: a Start is answered with a
 * request for the identity, an identity with an MD5 challenge, any other
 * response with a success - each to the address the frame came from. Every
 * frame is written to eap.log as it came, header and all: the suite judges
 * the header, which is the runner's to build and never the plugin's. */
static void eap_frame(int fd)
{
    static unsigned char frame[14 + EAP_NOISE_BODY + 64];
    static const unsigned char identity[9] = {1, 0, 0, 5, 1, 1, 0, 5, 1};
    static const unsigned char challenge[26] = {1, 0, 0, 22, 1, 2, 0, 22, 4, 16,
                                                0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    static const unsigned char success[8] = {1, 0, 0, 4, 3, 2, 0, 4};
    static const unsigned char local_src[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x11};
    struct sockaddr_ll sll;
    socklen_t alen;
    const unsigned char *body;
    unsigned char supp[6];
    ssize_t n;
    size_t len;

    for (;;) {
        alen = sizeof(sll);
        memset(&sll, 0, sizeof(sll));
        n = recvfrom(fd, frame, sizeof(frame), MSG_DONTWAIT, (struct sockaddr *)&sll, &alen);
        if (n < 0) {
            return;
        }
        if (n < 14 || sll.sll_pkttype == PACKET_OUTGOING) {
            continue;               /* its own frame, handed back by the wire */
        }
        if (memcmp(frame + 6, local_src, 6) == 0) {
            continue;               /* the noise the box itself sent: heard, not counted */
        }
        g_eap_rx++;
        eap_log("rx", frame, (size_t)n);
        if (g_eap_noise) {
            g_eap_noise = 0;
            eap_send_noise(fd);
        }
        body = frame + 14;
        len = (size_t)n - 14;
        memcpy(supp, frame + 6, 6);
        if (len < 4) {
            continue;
        }
        if (body[1] == 1) {
            eap_reply(fd, supp, identity, sizeof(identity));
        } else if (body[1] == 0 && len >= 6 && body[4] == 2) {
            if (body[5] == 1) {
                eap_reply(fd, supp, challenge, sizeof(challenge));
            } else {
                eap_reply(fd, supp, success, sizeof(success));
            }
        }
    }
}

/* The servers, in a process of their own, until the runner is gone: the pipe
 * it holds the other end of closes then. */
static void serve(int keep, int synced, SSL_CTX *ctx, int dnsfd, int httpfd, int httpsfd,
                  int busfd, int eapfd)
{
    struct pollfd fds[6];
    int null;

    null = open("/dev/null", O_RDWR);
    if (null >= 0) {
        dup2(null, 0);
        dup2(null, 1);
        dup2(null, 2);
        if (null > 2) {
            close(null);
        }
    }
    (void)signal(SIGPIPE, SIG_IGN);
    for (;;) {
        fds[0].fd = keep;
        fds[1].fd = dnsfd;
        fds[2].fd = httpfd;
        fds[3].fd = httpsfd;
        fds[4].fd = busfd;
        fds[5].fd = eapfd;             /* -1, and poll passes it over, when there is no wire */
        for (int i = 0; i < 6; i++) {
            fds[i].events = POLLIN;
            fds[i].revents = 0;
        }
        if (poll(fds, 6, -1) < 0) {
            if (errno == EINTR) {
                while (waitpid(-1, NULL, WNOHANG) > 0) {
                }
                continue;
            }
            _exit(1);
        }
        while (waitpid(-1, NULL, WNOHANG) > 0) {
        }
        if (fds[0].revents != 0) {
            _exit(0);               /* the runner is gone: so is the network */
        }
        if (fds[1].revents & POLLIN) {
            dns_answer(dnsfd);
        }
        if (fds[2].revents & POLLIN) {
            spawn(httpfd, NULL);
        }
        if (fds[3].revents & POLLIN) {
            spawn(httpsfd, ctx);
        }
        if (fds[4].revents & POLLIN) {
            bus_answer(busfd, synced);
        }
        if (eapfd >= 0 && (fds[5].revents & POLLIN)) {
            eap_frame(eapfd);
        }
    }
}

int main(int argc, char **argv)
{
    char **cmd;
    int sv[2], fds[4], first, i, eapfd;
    int unsynced = 0, untrusted = 0, wrong_name = 0, wire = 0, noise = 0;
    pid_t pid;

    if (argc < 5) {
        return usage();
    }
    if (strlen(argv[1]) >= sizeof(g_dir) - 12) {
        fprintf(stderr, "plugin_fakeportal: the venue's path is too long for a socket in it\n");
        return EXIT_SETUP;
    }
    snprintf(g_dir, sizeof(g_dir), "%s", argv[1]);
    first = 2;
    while (first < argc && argv[first][0] == '-') {
        if (strcmp(argv[first], "--") == 0) {
            break;
        }
        if (strcmp(argv[first], "--unsynced") == 0) {
            unsynced = 1;
        } else if (strcmp(argv[first], "--untrusted") == 0) {
            untrusted = 1;
        } else if (strcmp(argv[first], "--wrong-name") == 0) {
            wrong_name = 1;
        } else if (strcmp(argv[first], "--eap") == 0) {
            wire = 1;
        } else if (strcmp(argv[first], "--eap-noise") == 0) {
            wire = 1;
            noise = 1;
        } else {
            return usage();
        }
        first++;
    }
    if (first + 1 >= argc || strcmp(argv[first], "--") != 0) {
        return usage();
    }
    cmd = argv + first + 1;

    if (make_certificates() != 0) {
        fprintf(stderr, "plugin_fakeportal: the certificates could not be made: %s\n",
                ERR_reason_error_string(ERR_peek_last_error()));
        return EXIT_SETUP;
    }
    log_open("dns.log");
    log_open("requests.log");
    if (unshare(CLONE_NEWNET) != 0) {
        fprintf(stderr, "plugin_fakeportal: this venue makes no network namespace: %s\n",
                strerror(errno));
        return EXIT_NO_NAMESPACE;
    }
    if (lo_up() != 0) {
        fprintf(stderr, "plugin_fakeportal: the loopback would not come up: %s\n", strerror(errno));
        return EXIT_SETUP;
    }
    /* The wire, when one is asked for: the pair, each end with its address
     * and up, and the authenticator's socket on its end. */
    eapfd = -1;
    if (wire) {
        if (veth_pair(EAP_SUPP, EAP_AUTH) != 0 || veth_end(EAP_SUPP, eap_supp_addr) != 0 ||
            veth_end(EAP_AUTH, eap_auth_addr) != 0 || (eapfd = eap_listener()) < 0) {
            fprintf(stderr, "plugin_fakeportal: the eap wire could not be made: %s\n", strerror(errno));
            return EXIT_SETUP;
        }
        g_eap_noise = noise;
        log_open("eap.log");
        if ((g_eap_local = eap_local_socket()) < 0) {
            fprintf(stderr, "plugin_fakeportal: no socket on %s for another process's frame: %s\n",
                    EAP_SUPP, strerror(errno));
            return EXIT_SETUP;
        }
    }
    fds[0] = listener(SOCK_DGRAM, 53);
    fds[1] = listener(SOCK_STREAM, 80);
    fds[2] = listener(SOCK_STREAM, 443);
    fds[3] = bus_listener();
    if (fds[0] < 0 || fds[1] < 0 || fds[2] < 0 || fds[3] < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        fprintf(stderr, "plugin_fakeportal: the network's sockets could not be made: %s\n",
                strerror(errno));
        return EXIT_SETUP;
    }
    pid = fork();
    if (pid < 0) {
        fprintf(stderr, "plugin_fakeportal: fork: %s\n", strerror(errno));
        return EXIT_SETUP;
    }
    if (pid == 0) {
        SSL_CTX *ctx;
        X509 *cert = wrong_name ? g_other : untrusted ? g_bad : g_leaf;
        EVP_PKEY *key = untrusted ? g_bad_key : g_leaf_key;

        ctx = tls_context(cert, key);
        close(sv[1]);
        if (ctx == NULL) {
            _exit(EXIT_SETUP);
        }
        serve(sv[0], !unsynced, ctx, fds[0], fds[1], fds[2], fds[3], eapfd);
        _exit(0);
    }
    /* The runner keeps the pipe's other end: when it is gone, so are the
     * servers. Its own descriptors close on the exec. */
    close(sv[0]);
    for (i = 0; i < 4; i++) {
        close(fds[i]);
    }
    if (eapfd >= 0) {
        close(eapfd);
    }
    if (g_eap_local >= 0) {
        close(g_eap_local);
    }
    execvp(cmd[0], cmd);
    fprintf(stderr, "plugin_fakeportal: %s: %s\n", cmd[0], strerror(errno));
    return 127;
}
