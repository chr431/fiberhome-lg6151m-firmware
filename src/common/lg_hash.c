/* lg_hash - see lg_hash.h. Original code, MIT. */
#include "lg_hash.h"

#include <string.h>

static uint32_t rol32(uint32_t x, int n)
{
    return (x << n) | (x >> (32 - n));
}

static uint32_t ror32(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static uint32_t ld_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t ld_be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

/* ---- MD5 (RFC 1321) ----------------------------------------------------- */

static const uint32_t md5_k[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au,
    0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u,
    0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
    0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
    0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u,
    0xffeff47du, 0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};

static const unsigned char md5_s[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

static void md5_block(uint32_t h[4], const unsigned char *p)
{
    uint32_t m[16];
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];

    for (int i = 0; i < 16; i++) {
        m[i] = ld_le32(p + 4 * i);
    }
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        uint32_t t;

        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) & 15;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) & 15;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) & 15;
        }
        t = d;
        d = c;
        c = b;
        b = b + rol32(a + f + md5_k[i] + m[g], md5_s[i]);
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
}

/* ---- SHA-1 and SHA-256 (FIPS 180-4) ------------------------------------- */

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static void sha1_block(uint32_t h[5], const unsigned char *p)
{
    uint32_t w[80];
    uint32_t a, b, c, d, e;

    for (int i = 0; i < 16; i++) {
        w[i] = ld_be32(p + 4 * i);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    a = h[0];
    b = h[1];
    c = h[2];
    d = h[3];
    e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k, t;

        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5a827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdcu;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6u;
        }
        t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

static void sha256_block(uint32_t h[8], const unsigned char *p)
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, hh;

    for (int i = 0; i < 16; i++) {
        w[i] = ld_be32(p + 4 * i);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);

        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0];
    b = h[1];
    c = h[2];
    d = h[3];
    e = h[4];
    f = h[5];
    g = h[6];
    hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = hh + (ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25)) +
                      ((e & f) ^ ((~e) & g)) + sha256_k[i] + w[i];
        uint32_t t2 = (ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22)) +
                      ((a & b) ^ (a & c) ^ (b & c));

        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}

/* ---- the shared stream --------------------------------------------------- */

int lg_hash_alg(const char *name)
{
    if (name == NULL) {
        return 0;
    }
    if (strcmp(name, "md5") == 0) {
        return LG_HASH_MD5;
    }
    if (strcmp(name, "sha1") == 0) {
        return LG_HASH_SHA1;
    }
    if (strcmp(name, "sha256") == 0) {
        return LG_HASH_SHA256;
    }
    return 0;
}

size_t lg_hash_len(int alg)
{
    switch (alg) {
    case LG_HASH_MD5:
        return 16;
    case LG_HASH_SHA1:
        return 20;
    case LG_HASH_SHA256:
        return 32;
    default:
        return 0;
    }
}

void lg_hash_init(struct lg_hash *c, int alg)
{
    static const uint32_t md5_iv[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    static const uint32_t sha1_iv[5] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u,
                                        0xc3d2e1f0u};
    static const uint32_t sha256_iv[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                          0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

    memset(c, 0, sizeof(*c));
    c->alg = alg;
    switch (alg) {
    case LG_HASH_MD5:
        memcpy(c->h, md5_iv, sizeof(md5_iv));
        break;
    case LG_HASH_SHA1:
        memcpy(c->h, sha1_iv, sizeof(sha1_iv));
        break;
    case LG_HASH_SHA256:
        memcpy(c->h, sha256_iv, sizeof(sha256_iv));
        break;
    default:
        break;
    }
}

static void block(struct lg_hash *c, const unsigned char *p)
{
    switch (c->alg) {
    case LG_HASH_MD5:
        md5_block(c->h, p);
        break;
    case LG_HASH_SHA1:
        sha1_block(c->h, p);
        break;
    case LG_HASH_SHA256:
        sha256_block(c->h, p);
        break;
    default:
        break;
    }
}

static void absorb(struct lg_hash *c, const unsigned char *p, size_t len)
{
    while (len > 0) {
        size_t take = LG_HASH_BLOCK - c->n;

        if (take > len) {
            take = len;
        }
        memcpy(c->buf + c->n, p, take);
        c->n += take;
        p += take;
        len -= take;
        if (c->n == LG_HASH_BLOCK) {
            block(c, c->buf);
            c->n = 0;
        }
    }
}

void lg_hash_update(struct lg_hash *c, const void *data, size_t len)
{
    const unsigned char *p = data;

    c->bytes += len;
    absorb(c, p, len);
}

void lg_hash_final(struct lg_hash *c, unsigned char *out)
{
    static const unsigned char pad[64] = {0x80};
    unsigned char lenbuf[8];
    unsigned long long bits = c->bytes * 8ULL;
    size_t pad_len;
    size_t words;
    size_t i;

    pad_len = (c->n < 56) ? (56 - c->n) : (120 - c->n);
    absorb(c, pad, pad_len);
    if (c->alg == LG_HASH_MD5) {
        for (i = 0; i < 8; i++) {
            lenbuf[i] = (unsigned char)(bits >> (8 * i));
        }
    } else {
        for (i = 0; i < 8; i++) {
            lenbuf[i] = (unsigned char)(bits >> (56 - 8 * i));
        }
    }
    absorb(c, lenbuf, 8);
    words = lg_hash_len(c->alg) / 4;
    for (i = 0; i < words; i++) {
        if (c->alg == LG_HASH_MD5) {
            out[4 * i] = (unsigned char)c->h[i];
            out[4 * i + 1] = (unsigned char)(c->h[i] >> 8);
            out[4 * i + 2] = (unsigned char)(c->h[i] >> 16);
            out[4 * i + 3] = (unsigned char)(c->h[i] >> 24);
        } else {
            out[4 * i] = (unsigned char)(c->h[i] >> 24);
            out[4 * i + 1] = (unsigned char)(c->h[i] >> 16);
            out[4 * i + 2] = (unsigned char)(c->h[i] >> 8);
            out[4 * i + 3] = (unsigned char)c->h[i];
        }
    }
    memset(c, 0, sizeof(*c));
}

static void to_hex(const unsigned char *in, size_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";

    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[in[i] >> 4];
        out[2 * i + 1] = digits[in[i] & 15];
    }
    out[2 * n] = '\0';
}

void lg_hash_hex(int alg, const void *data, size_t len, char *out)
{
    struct lg_hash c;
    unsigned char digest[LG_HASH_MAX_DIGEST];

    lg_hash_init(&c, alg);
    lg_hash_update(&c, data, len);
    lg_hash_final(&c, digest);
    to_hex(digest, lg_hash_len(alg), out);
}

void lg_hmac_hex(int alg, const void *key, size_t key_len, const void *data, size_t len,
                char *out)
{
    struct lg_hash inner, outer, c;
    unsigned char k[LG_HASH_BLOCK];
    unsigned char pad[LG_HASH_BLOCK];
    unsigned char mid[LG_HASH_MAX_DIGEST];
    size_t dlen = lg_hash_len(alg);

    memset(k, 0, sizeof(k));
    if (key_len > LG_HASH_BLOCK) {
        lg_hash_init(&c, alg);
        lg_hash_update(&c, key, key_len);
        lg_hash_final(&c, k);
    } else {
        memcpy(k, key, key_len);
    }
    for (size_t i = 0; i < LG_HASH_BLOCK; i++) {
        pad[i] = (unsigned char)(k[i] ^ 0x36);
    }
    lg_hash_init(&inner, alg);
    lg_hash_update(&inner, pad, sizeof(pad));
    for (size_t i = 0; i < LG_HASH_BLOCK; i++) {
        pad[i] = (unsigned char)(k[i] ^ 0x5c);
    }
    lg_hash_init(&outer, alg);
    lg_hash_update(&outer, pad, sizeof(pad));
    memset(k, 0, sizeof(k));
    memset(pad, 0, sizeof(pad));

    lg_hash_update(&inner, data, len);
    lg_hash_final(&inner, mid);
    lg_hash_update(&outer, mid, dlen);
    lg_hash_final(&outer, mid);
    to_hex(mid, dlen, out);
    memset(mid, 0, sizeof(mid));
}
