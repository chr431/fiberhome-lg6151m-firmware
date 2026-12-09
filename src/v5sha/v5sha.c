/*
 * v5sha256 - sha256 over an exact byte count, for the update chain (ADR-0025).
 *
 * Why it exists: one apply hashes ~300 MB in phase 1 (the bundle once, the
 * backup pair twice, the update kernel's read-back) and ~100 MB in phase 2,
 * and busybox's sha256sum measured 2.0 MB/s on the box (2026-11-20: 32 MiB in
 * 16.35 s, identical from a file, through a pipe and from a partition). That
 * was 159 s of a deploy spent in the hasher alone. The kernel already carries
 * the same algorithm and promotes it through the crypto API; asking it over
 * AF_ALG removes the pipe and the byte-at-a-time loop: the same 32 MiB went
 * from 16.35 s to a fraction of a second, and the numbers - with the protocol
 * trap that cost a wrong digest first - are docs/adr/0025-update-chain.md's.
 *
 * usage: v5sha256 <path> [<bytes>]
 *   the whole file when <bytes> is omitted (or when it is the only argument
 *   the caller knows); the lowercase hex digest is the only output.
 *
 * exit: 0 ok, 1 read/hash failure, 2 usage, 3 no AF_ALG sha256 here.
 *
 * 3 is a separate code on purpose: a kernel built without
 * CONFIG_CRYPTO_USER_API_HASH must make an update slower, never failed - the
 * caller falls back to busybox's sha256sum and the job still runs.
 *
 * A short read is an error, never a digest over less data. `head -c` truncates
 * silently, which for a partition hash is a wrong answer dressed as a right
 * one; here the extent must be there in full or nothing is printed.
 *
 * The AF_ALG protocol has one trap that cost a wrong digest here (caught by the
 * host test, 2026-11-20): algif_hash starts a NEW request for every sendmsg
 * that arrives without MSG_MORE (`if (!continuing) { hash_free_result(); }`
 * in crypto/algif_hash.c), so a plain write() per chunk hashes only the last
 * chunk. Every data chunk therefore goes out with MSG_MORE, and one
 * zero-length message without it is what finalises the request; reading the
 * digest afterwards just copies the result.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/if_alg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define DIGEST_LEN 32u
/* algif_hash accepts at most ALG_MAX_PAGES (16) pages per sendmsg and returns
 * a short count beyond that; one buffer of exactly that size keeps every
 * write whole, so a partial write means a real error, not a bigger chunk. */
#define BUF_LEN (16u * 4096u)
#define EXIT_NO_API 3

static int open_op(const char *alg, int *tfm_out)
{
    struct sockaddr_alg sa;
    int tfm;
    int op;

    tfm = socket(AF_ALG, SOCK_SEQPACKET, 0);
    if (tfm < 0)
        return -1;
    memset(&sa, 0, sizeof sa);
    sa.salg_family = AF_ALG;
    memcpy(sa.salg_type, "hash", sizeof "hash");
    memcpy(sa.salg_name, alg, strlen(alg) + 1);
    if (bind(tfm, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(tfm);
        return -1;
    }
    op = accept(tfm, NULL, NULL);
    if (op < 0) {
        close(tfm);
        return -1;
    }
    *tfm_out = tfm;
    return op;
}

static int read_digest(int op, unsigned char *dig)
{
    size_t got = 0;

    while (got < DIGEST_LEN) {
        ssize_t n = read(op, dig + got, DIGEST_LEN - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    return got == DIGEST_LEN ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *path;
    unsigned long long want = 0;
    unsigned long long left = 0;
    unsigned long long total = 0;
    unsigned char *buf = NULL;
    unsigned char dig[DIGEST_LEN];
    int limited = 0;
    int fd = -1;
    int tfm = -1;
    int op = -1;
    int rc = 0;
    size_t i;
    char *end = NULL;

    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: v5sha256 <path> [<bytes>]\n");
        return 2;
    }
    path = argv[1];
    if (argc == 3) {
        errno = 0;
        want = strtoull(argv[2], &end, 10);
        if (errno != 0 || end == argv[2] || *end != '\0') {
            fprintf(stderr, "v5sha256: bad byte count '%s'\n", argv[2]);
            return 2;
        }
        limited = 1;
        left = want;
    }

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "v5sha256: %s: %s\n", path, strerror(errno));
        return 1;
    }
    op = open_op("sha256", &tfm);
    if (op < 0) {
        fprintf(stderr, "v5sha256: no AF_ALG sha256 here: %s\n", strerror(errno));
        close(fd);
        return EXIT_NO_API;
    }
    buf = malloc(BUF_LEN);
    if (buf == NULL) {
        fprintf(stderr, "v5sha256: out of memory\n");
        rc = 1;
        goto out;
    }

    for (;;) {
        size_t cap = BUF_LEN;
        ssize_t n;
        size_t off = 0;

        if (limited && left == 0)
            break;
        if (limited && (unsigned long long)cap > left)
            cap = (size_t)left;
        n = read(fd, buf, cap);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "v5sha256: %s: %s\n", path, strerror(errno));
            rc = 1;
            goto out;
        }
        if (n == 0)
            break;
        while (off < (size_t)n) {
            ssize_t w = send(op, buf + off, (size_t)n - off, MSG_MORE);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                fprintf(stderr, "v5sha256: hash update: %s\n", strerror(errno));
                rc = 1;
                goto out;
            }
            if (w == 0) {
                fprintf(stderr, "v5sha256: hash update stalled\n");
                rc = 1;
                goto out;
            }
            off += (size_t)w;
        }
        total += (unsigned long long)n;
        if (limited)
            left -= (unsigned long long)n;
    }
    if (limited && left != 0) {
        fprintf(stderr, "v5sha256: %s: %llu of %llu bytes (short extent)\n",
                path, total, want);
        rc = 1;
        goto out;
    }
    /* The end of the data: MSG_MORE off and nothing to append is algif_hash's
     * "No data - finalise the prev req" branch. */
    if (send(op, "", 0, 0) < 0) {
        fprintf(stderr, "v5sha256: finalise: %s\n", strerror(errno));
        rc = 1;
        goto out;
    }
    if (read_digest(op, dig) != 0) {
        fprintf(stderr, "v5sha256: no digest: %s\n", strerror(errno));
        rc = 1;
        goto out;
    }
    for (i = 0; i < DIGEST_LEN; i++)
        printf("%02x", dig[i]);
    putchar('\n');

out:
    free(buf);
    if (op >= 0)
        close(op);
    if (tfm >= 0)
        close(tfm);
    close(fd);
    return rc;
}
