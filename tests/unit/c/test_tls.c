/* test_tls.c - the certificate the box mints for itself, and the door it sits in.
 *
 * Host-only and real OpenSSL: the point of this file is that the shapes a
 * browser checks (fingerprint, key mode, SAN list, an unmatched key) are judged
 * without a device and without a browser. The socket-level behaviour lives in
 * tests/unit/webd_http_test.py.
 */
#define _GNU_SOURCE
#include "tls.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks;
static int g_fails;

#define CHECK(cond, what)                                                       \
    do {                                                                        \
        g_checks++;                                                             \
        if (cond) {                                                             \
            printf("ok   %s\n", (what));                                        \
        } else {                                                                \
            printf("FAIL %s (%s:%d)\n", (what), __FILE__, __LINE__);            \
            g_fails++;                                                          \
        }                                                                       \
    } while (0)

static const char *k_names[] = {"192.168.9.1", "127.0.0.1", "localhost", "v5-gateway"};

static void join(char *out, size_t outsz, const char *dir, const char *name)
{
    snprintf(out, outsz, "%s/%s", dir, name);
}

static int mode_of(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return -1;
    }
    return (int)(st.st_mode & 0777);
}

static int slurp(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    if (f == NULL) {
        return -1;
    }
    n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    return (int)n;
}

static void test_mint(char *dir)
{
    char cert[V5TLS_PATH_MAX];
    char key[V5TLS_PATH_MAX];
    char fp[V5TLS_FP_MAX];
    char err[256] = "";
    long long left = 0;
    int colons = 0;

    join(cert, sizeof(cert), dir, "gui.crt");
    join(key, sizeof(key), dir, "gui.key");
    CHECK(v5tls_make_cert(cert, key, k_names, 4, fp, sizeof(fp), err, sizeof(err)) == 0,
          "a certificate and key are minted");
    CHECK(strncmp(fp, "SHA256:", 7) == 0, "the fingerprint is a SHA-256 digest");
    for (const char *p = fp; *p != '\0'; p++) {
        if (*p == ':') {
            colons++;
        }
    }
    CHECK(strlen(fp) == 102 && colons == 32,
          "the fingerprint is 32 pairs: the whole digest, not a prefix");
    CHECK(mode_of(cert) == 0644, "the certificate is world readable, as a certificate is");
    CHECK(mode_of(key) == 0600, "the private key is 0600");
    CHECK(v5tls_read_cert(cert, NULL, 0, &left, err, sizeof(err)) == 0 && left > 0,
          "the minted certificate parses and is still valid");
    CHECK(v5tls_read_cert(cert, fp, sizeof(fp), NULL, err, sizeof(err)) == 0,
          "its fingerprint can be read back");
    printf("     certificate fingerprint %s\n", fp);
}

static void test_refusals(char *dir)
{
    char cert[V5TLS_PATH_MAX];
    char key[V5TLS_PATH_MAX];
    char fp[V5TLS_FP_MAX];
    char err[256] = "";
    const char *bad[] = {"192.168.9.1,bad", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
    const char *none[1] = {""};
    const char *inject[] = {"192.168.9.1,DNS:evil.example"};

    join(cert, sizeof(cert), dir, "x.crt");
    join(key, sizeof(key), dir, "x.key");
    err[0] = '\0';
    CHECK(v5tls_make_cert(cert, key, bad, 1, fp, sizeof(fp), err, sizeof(err)) != 0 && err[0] != '\0',
          "a comma inside a name is refused, so a name cannot append a SAN");
    err[0] = '\0';
    CHECK(v5tls_make_cert(cert, key, bad + 1, 1, fp, sizeof(fp), err, sizeof(err)) != 0,
          "an over-long name is refused");
    err[0] = '\0';
    CHECK(v5tls_make_cert(cert, key, none, 1, fp, sizeof(fp), err, sizeof(err)) != 0,
          "a certificate with no names is refused");
    err[0] = '\0';
    CHECK(v5tls_make_cert(cert, key, inject, 1, fp, sizeof(fp), err, sizeof(err)) != 0,
          "a name that tries to spell its own SAN prefix is refused");
}

static void test_mismatch(char *dir)
{
    char ca[V5TLS_PATH_MAX], ka[V5TLS_PATH_MAX];
    char cb[V5TLS_PATH_MAX], kb[V5TLS_PATH_MAX];
    char fp[V5TLS_FP_MAX];
    char err[256] = "";
    struct v5tls t;

    join(ca, sizeof(ca), dir, "a.crt");
    join(ka, sizeof(ka), dir, "a.key");
    join(cb, sizeof(cb), dir, "b.crt");
    join(kb, sizeof(kb), dir, "b.key");
    CHECK(v5tls_make_cert(ca, ka, k_names, 4, fp, sizeof(fp), err, sizeof(err)) == 0,
          "one pair mints");
    CHECK(v5tls_make_cert(cb, kb, k_names, 4, fp, sizeof(fp), err, sizeof(err)) == 0,
          "a second pair mints");
    err[0] = '\0';
    CHECK(v5tls_open(&t, ca, kb, k_names, 4, err, sizeof(err)) != 0,
          "a certificate and a key that do not match are refused");
    CHECK(err[0] != '\0', "and the refusal says why");
}

static void test_garbage(char *dir)
{
    char cert[V5TLS_PATH_MAX];
    char key[V5TLS_PATH_MAX];
    char fp[V5TLS_FP_MAX];
    char fp2[V5TLS_FP_MAX];
    char err[256] = "";
    struct v5tls t;
    FILE *f;

    join(cert, sizeof(cert), dir, "g.crt");
    join(key, sizeof(key), dir, "g.key");
    f = fopen(cert, "wb");
    CHECK(f != NULL, "the venue accepts a file");
    if (f != NULL) {
        fputs("not a certificate\n", f);
        fclose(f);
    }
    err[0] = '\0';
    CHECK(v5tls_read_cert(cert, fp, sizeof(fp), NULL, err, sizeof(err)) != 0,
          "a file that is not a certificate is refused");
    CHECK(v5tls_open(&t, cert, key, k_names, 4, err, sizeof(err)) == 0,
          "and the daemon mints a replacement instead of serving nothing");
    snprintf(fp2, sizeof(fp2), "%s", t.fp);
    v5tls_close(&t);
    CHECK(strncmp(fp2, "SHA256:", 7) == 0, "the replacement is a real certificate");
    CHECK(v5tls_read_cert(cert, fp, sizeof(fp), NULL, err, sizeof(err)) == 0,
          "the refused file has been replaced on disk");
}

static void test_session(char *dir)
{
    char cert[V5TLS_PATH_MAX];
    char key[V5TLS_PATH_MAX];
    char err[256] = "";
    struct v5tls t;
    int sv[2] = {-1, -1};
    void *s = NULL;
    char byte = 'x';

    join(cert, sizeof(cert), dir, "s.crt");
    join(key, sizeof(key), dir, "s.key");
    CHECK(v5tls_open(&t, cert, key, k_names, 4, err, sizeof(err)) == 0,
          "a context opens on a fresh venue");
    CHECK(t.left_s > 0 && strlen(t.fp) > 7, "the context reports validity and a fingerprint");
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "a socket pair exists");
    if (sv[0] >= 0) {
        (void)fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL, 0) | O_NONBLOCK);
        s = v5tls_session(&t, sv[0]);
        CHECK(s != NULL, "a session is created for an accepted socket");
        CHECK(v5tls_handshake(s) == 0, "a peer that has said nothing wants bytes, it does not fail");
        CHECK(v5tls_write(s, &byte, 1, 100) < 0,
              "writing before the handshake fails instead of leaking a plaintext byte");
        v5tls_free(s);
        (void)close(sv[0]);
        (void)close(sv[1]);
    }
    v5tls_close(&t);
    CHECK(t.ctx == NULL, "closing the context leaves no handle behind");
}

int main(void)
{
    char dir[] = "/tmp/v5tls-XXXXXX";
    char junk[4096];

    if (mkdtemp(dir) == NULL) {
        printf("FAIL no venue (%s)\n", strerror(errno));
        return 1;
    }
    test_mint(dir);
    test_refusals(dir);
    test_mismatch(dir);
    test_garbage(dir);
    test_session(dir);
    (void)junk;
    (void)slurp;
    printf("%d checks, %d failures\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
