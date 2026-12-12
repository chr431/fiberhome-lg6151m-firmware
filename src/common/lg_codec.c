/* lg_codec - see lg_codec.h. Original code, MIT. */
#define _GNU_SOURCE
#include "lg_codec.h"

#include <string.h>

static const char b64_std[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char b64_url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static const char hex_lower[] = "0123456789abcdef";
static const char hex_upper[] = "0123456789ABCDEF";

int lg_b64_encode(char *out, size_t outsz, const unsigned char *in, size_t n, unsigned flags)
{
    const char *ab = (flags & LG_B64_URL) ? b64_url : b64_std;
    size_t i, o = 0;

    if (outsz < 4 * ((n + 2) / 3) + 1) {
        return -1;
    }
    for (i = 0; i + 2 < n; i += 3) {
        unsigned v = ((unsigned)in[i] << 16) | ((unsigned)in[i + 1] << 8) | in[i + 2];

        out[o++] = ab[(v >> 18) & 63];
        out[o++] = ab[(v >> 12) & 63];
        out[o++] = ab[(v >> 6) & 63];
        out[o++] = ab[v & 63];
    }
    if (i < n) {
        /* The last group: one byte makes two characters, two make three, and
         * the second character already takes the next byte's first bits. */
        unsigned v = (unsigned)in[i] << 16;

        if (i + 1 < n) {
            v |= (unsigned)in[i + 1] << 8;
        }
        out[o++] = ab[(v >> 18) & 63];
        out[o++] = ab[(v >> 12) & 63];
        if (i + 1 < n) {
            out[o++] = ab[(v >> 6) & 63];
            if (flags & LG_B64_PADDED) {
                out[o++] = '=';
            }
        } else if (flags & LG_B64_PADDED) {
            out[o++] = '=';
            out[o++] = '=';
        }
    }
    out[o] = '\0';
    return (o > 0x7fffffff) ? -1 : (int)o;
}

static int b64_value(int c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+' || c == '-') {
        return 62;
    }
    if (c == '/' || c == '_') {
        return 63;
    }
    return -1;
}

int lg_b64_decode(const char *in, size_t n, char *out, size_t outsz)
{
    size_t i, o = 0;
    unsigned acc = 0;
    int bits = 0;
    int pad = 0;

    for (i = 0; i < n; i++) {
        int c = (unsigned char)in[i];
        int v;

        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        if (c == '=') {
            /* Padding comes only at the end of a group that is short, and fills it. */
            if (++pad > 2) {
                return -1;
            }
            continue;
        }
        if (pad != 0) {
            return -1;
        }
        v = b64_value(c);
        if (v < 0) {
            return -1;
        }
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= outsz) {
                return -1;
            }
            out[o++] = (char)((acc >> bits) & 0xff);
        }
    }
    if (bits >= 6) {
        return -1;              /* a lone character in a group */
    }
    if ((bits == 0 && pad != 0) || (bits == 2 && pad != 0 && pad != 1) ||
        (bits == 4 && pad != 0 && pad != 2)) {
        return -1;
    }
    return (o > 0x7fffffff) ? -1 : (int)o;
}

int lg_hex_encode(char *out, size_t outsz, const unsigned char *in, size_t n, int upper)
{
    const char *hex = upper ? hex_upper : hex_lower;
    size_t i;

    if (outsz < 2 * n + 1) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        out[2 * i] = hex[in[i] >> 4];
        out[2 * i + 1] = hex[in[i] & 15];
    }
    out[2 * n] = '\0';
    return (2 * n > 0x7fffffff) ? -1 : (int)(2 * n);
}

static int hex_value(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

int lg_hex_decode(const char *in, size_t n, char *out, size_t outsz)
{
    size_t i;

    if ((n & 1) != 0 || n / 2 > outsz) {
        return -1;
    }
    for (i = 0; i < n; i += 2) {
        int hi = hex_value((unsigned char)in[i]);
        int lo = hex_value((unsigned char)in[i + 1]);

        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i / 2] = (char)((hi << 4) | lo);
    }
    return (n / 2 > 0x7fffffff) ? -1 : (int)(n / 2);
}

static int unreserved(int c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_' || c == '~';
}

int lg_pct_encode(char *out, size_t outsz, const unsigned char *in, size_t n, int upper)
{
    const char *hex = upper ? hex_upper : hex_lower;
    size_t i, o = 0;

    if (n > (outsz - 1) / 3) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (unreserved(in[i])) {
            out[o++] = (char)in[i];
        } else {
            out[o++] = '%';
            out[o++] = hex[in[i] >> 4];
            out[o++] = hex[in[i] & 15];
        }
    }
    out[o] = '\0';
    return (o > 0x7fffffff) ? -1 : (int)o;
}

int lg_pct_decode(const char *in, size_t n, char *out, size_t outsz)
{
    size_t i, o = 0;

    if (n > outsz) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (in[i] == '%') {
            int hi, lo;

            if (i + 2 >= n) {
                return -1;
            }
            hi = hex_value((unsigned char)in[i + 1]);
            lo = hex_value((unsigned char)in[i + 2]);
            if (hi < 0 || lo < 0) {
                return -1;
            }
            out[o++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            out[o++] = in[i];
        }
    }
    return (o > 0x7fffffff) ? -1 : (int)o;
}
