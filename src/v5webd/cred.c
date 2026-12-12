/* v5cred - see cred.h. Original code, MIT. */
#include "cred.h"

#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* The image default, once. It is published on purpose (docs/adr/0027): an
 * operator has to be able to type it without touching the box, and it dies at
 * the first sign-in because every provisioned record carries must_change=1.
 * Nothing here writes it anywhere. */
static const char k_image_default[] = "v5gw-first";

void v5cred_default_pass(char *out, size_t outsz)
{
    if (outsz == 0) {
        return;
    }
    snprintf(out, outsz, "%s", k_image_default);
}

/* ---- PBKDF2-HMAC-SHA256 (OpenSSL) ------------------------------------- */

void v5cred_hash_pw(const char *pw, size_t len, const unsigned char *salt, size_t salt_len,
                    unsigned long iterations, unsigned char out[V5CRED_HASH_BYTES])
{
    if (salt_len > V5CRED_SALT_BYTES) {
        salt_len = V5CRED_SALT_BYTES;
    }
    if (iterations == 0) {
        iterations = 1;
    }
    if (pw == NULL || salt == NULL || iterations > (unsigned long)INT_MAX ||
        len > (size_t)INT_MAX || salt_len > (size_t)INT_MAX ||
        PKCS5_PBKDF2_HMAC(pw, (int)len, salt, (int)salt_len, (int)iterations,
                          EVP_sha256(), V5CRED_HASH_BYTES, out) != 1) {
        memset(out, 0, V5CRED_HASH_BYTES);
    }
}

/* ---- hex ------------------------------------------------------------- */

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

static int hex_to(const char *in, unsigned char *out, size_t outlen)
{
    for (size_t i = 0; i < outlen; i++) {
        int hi = hexval((unsigned char)in[i * 2]);
        int lo = hi < 0 ? -1 : hexval((unsigned char)in[i * 2 + 1]);
        if (lo < 0) {
            return -1;
        }
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

static void hex_from(const unsigned char *in, size_t len, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

/* ---- the record ------------------------------------------------------ */

/* The record carries must_change as 0/1 (the shape the reference documents),
 * but a hand-edited file may hold true/false: accept both, fail closed. */
static int json_flag(const struct lg_json *obj, const char *key, int dflt)
{
    const struct lg_json *v = lg_json_obj_get(obj, key);
    if (v == NULL) {
        return dflt;
    }
    if (v->type == LG_JSON_BOOL) {
        return v->boolean ? 1 : 0;
    }
    if (v->type == LG_JSON_NUM) {
        return v->num != 0.0 ? 1 : 0;
    }
    return dflt;
}

int v5cred_parse(const char *text, size_t len, struct v5cred *c, char *err, size_t errsz)
{
    struct lg_json *root;
    const char *schema;
    const char *user;
    const char *algo;
    const char *salt;
    const char *hash;
    char perr[64];
    long long iters;

    memset(c, 0, sizeof(*c));
    if (len == 0 || len >= V5CRED_FILE_MAX) {
        snprintf(err, errsz, "credential file is not a bounded document");
        return -1;
    }
    root = lg_json_parse(text, perr, sizeof(perr));
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        snprintf(err, errsz, "credential is not a JSON object: %s", perr);
        return -1;
    }
    schema = lg_json_get_str(root, "schema", "");
    user = lg_json_get_str(root, "user", "");
    algo = lg_json_get_str(root, "algo", "");
    salt = lg_json_get_str(root, "salt", "");
    hash = lg_json_get_str(root, "hash", "");
    iters = lg_json_get_int(root, "iterations", 0);
    /* must_change and changed_ms are read before the root is freed below. */
    c->must_change = json_flag(root, "must_change", 1);
    c->changed_ms = (unsigned long long)lg_json_get_int(root, "changed_ms", 0);
    if (strcmp(schema, V5CRED_SCHEMA) != 0) {
        snprintf(err, errsz, "schema is not %s", V5CRED_SCHEMA);
        lg_json_free(root);
        return -1;
    }
    if (strcmp(user, V5CRED_USER) != 0) {
        snprintf(err, errsz, "user is not %s", V5CRED_USER);
        lg_json_free(root);
        return -1;
    }
    if (strcmp(algo, V5CRED_ALGO) != 0) {
        snprintf(err, errsz, "algo is not %s", V5CRED_ALGO);
        lg_json_free(root);
        return -1;
    }
    if (iters < 1000 || iters > V5CRED_ITERS_MAX) {
        snprintf(err, errsz, "iterations %lld outside 1000..%d", iters, V5CRED_ITERS_MAX);
        lg_json_free(root);
        return -1;
    }
    if (strlen(salt) != V5CRED_SALT_HEX || hex_to(salt, c->salt, V5CRED_SALT_BYTES) != 0) {
        snprintf(err, errsz, "salt must be %d hex characters", V5CRED_SALT_HEX);
        lg_json_free(root);
        return -1;
    }
    if (strlen(hash) != V5CRED_HASH_HEX || hex_to(hash, c->hash, V5CRED_HASH_BYTES) != 0) {
        snprintf(err, errsz, "hash must be %d hex characters", V5CRED_HASH_HEX);
        lg_json_free(root);
        return -1;
    }
    c->iterations = (unsigned long)iters;
    lg_json_free(root);
    return 0;
}

int v5cred_format(const struct v5cred *c, struct lg_buf *out)
{
    char salt[V5CRED_SALT_HEX + 1];
    char hash[V5CRED_HASH_HEX + 1];

    hex_from(c->salt, V5CRED_SALT_BYTES, salt);
    hex_from(c->hash, V5CRED_HASH_BYTES, hash);
    lg_buf_puts(out, "{\"schema\":\"" V5CRED_SCHEMA "\",\"user\":\"" V5CRED_USER
                     "\",\"algo\":\"" V5CRED_ALGO "\",\"iterations\":");
    lg_buf_put_json_int(out, (long long)c->iterations);
    lg_buf_puts(out, ",\"salt\":");
    lg_buf_put_json_string(out, salt);
    lg_buf_puts(out, ",\"hash\":");
    lg_buf_put_json_string(out, hash);
    lg_buf_puts(out, ",\"must_change\":");
    lg_buf_put_json_int(out, c->must_change ? 1 : 0);
    lg_buf_puts(out, ",\"changed_ms\":");
    lg_buf_put_json_int(out, (long long)c->changed_ms);
    lg_buf_puts(out, "}\n");
    return out->failed ? -1 : 0;
}

int v5cred_make(struct v5cred *c, const char *pw, size_t len, int must_change,
                const unsigned char salt[V5CRED_SALT_BYTES], unsigned long long now_ms)
{
    if (pw == NULL || salt == NULL) {
        return -1;
    }
    memset(c, 0, sizeof(*c));
    memcpy(c->salt, salt, V5CRED_SALT_BYTES);
    c->iterations = V5CRED_ITERS;
    c->must_change = must_change ? 1 : 0;
    c->changed_ms = now_ms;
    v5cred_hash_pw(pw, len, c->salt, V5CRED_SALT_BYTES, c->iterations, c->hash);
    return 0;
}

int v5cred_verify(const struct v5cred *c, const char *pw, size_t len)
{
    unsigned char calc[V5CRED_HASH_BYTES];
    int match;

    if (pw == NULL) {
        return 0;
    }
    v5cred_hash_pw(pw, len, c->salt, V5CRED_SALT_BYTES, c->iterations, calc);
    match = CRYPTO_memcmp(calc, c->hash, sizeof(calc)) == 0 ? 1 : 0;
    OPENSSL_cleanse(calc, sizeof(calc));
    return match;
}

int v5cred_policy(const char *pw, size_t len, char *err, size_t errsz)
{
    static const char *const deny[] = {"password1", "1234567890", "qwertyuiop",
                                       "admin12345", "v5gateway1", "changeme12"};
    char dflt[64];
    int same = 1;

    if (pw == NULL || len < V5CRED_PW_MIN) {
        snprintf(err, errsz, "a new password needs at least %d characters", V5CRED_PW_MIN);
        return -1;
    }
    if (len > V5CRED_PW_MAX) {
        snprintf(err, errsz, "a new password may not exceed %d characters", V5CRED_PW_MAX);
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)pw[i] < 0x20) {
            snprintf(err, errsz, "no control characters");
            return -1;
        }
        if (i > 0 && pw[i] != pw[0]) {
            same = 0;
        }
    }
    if (same) {
        snprintf(err, errsz, "a single repeated character is not a password");
        return -1;
    }
    v5cred_default_pass(dflt, sizeof(dflt));
    if (len == strlen(dflt) && memcmp(pw, dflt, len) == 0) {
        snprintf(err, errsz, "the image default cannot be kept");
        return -1;
    }
    for (size_t i = 0; i < sizeof(deny) / sizeof(deny[0]); i++) {
        if (len == strlen(deny[i]) && memcmp(pw, deny[i], len) == 0) {
            snprintf(err, errsz, "that password is on the refusal list");
            return -1;
        }
    }
    return 0;
}
