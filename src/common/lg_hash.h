/* lg_hash - MD5, SHA-1 and SHA-256 with HMAC, for the code that runs where no
 * crypto library may reach (ADR-0054: the plugin host's sandbox has no
 * socket, so the kernel's AF_ALG is not an option there).
 *
 * Original code, MIT. The three are FIPS 180-4's and RFC 1321's algorithms
 * as they stand; the test suite judges them against the published vectors
 * (RFC 1321's, FIPS 180-4's, RFC 2202's and RFC 4231's).
 */
#ifndef LG_HASH_H
#define LG_HASH_H

#include <stddef.h>
#include <stdint.h>

enum {
    LG_HASH_MD5 = 1,
    LG_HASH_SHA1 = 2,
    LG_HASH_SHA256 = 3
};

/* Every digest here works on 64-byte blocks; no key is longer. */
#define LG_HASH_BLOCK 64u
#define LG_HASH_MAX_DIGEST 32u

/* One context, copyable: an HMAC keeps two of them. */
struct lg_hash {
    int alg;
    uint32_t h[8];
    unsigned long long bytes;
    unsigned char buf[LG_HASH_BLOCK];
    size_t n;
};

/* A digest by number; 0 for a name that is not one of "md5", "sha1", "sha256". */
int lg_hash_alg(const char *name);

/* The digest's size in bytes; 0 for another number. */
size_t lg_hash_len(int alg);

void lg_hash_init(struct lg_hash *c, int alg);
void lg_hash_update(struct lg_hash *c, const void *data, size_t len);
/* Writes lg_hash_len(c->alg) bytes; the context is spent. */
void lg_hash_final(struct lg_hash *c, unsigned char *out);

/* A lowercase hex digest - 33, 41 or 65 bytes with its NUL - in one call. */
void lg_hash_hex(int alg, const void *data, size_t len, char *out);

/* RFC 2104: a key longer than the block is hashed first. */
void lg_hmac_hex(int alg, const void *key, size_t key_len, const void *data, size_t len,
                char *out);

#endif
