/* v5cred - the gateway GUI's single account: a PBKDF2 record, no plaintext.
 *
 * Original code, MIT. Pure: this unit hashes, parses and formats, but never
 * opens a file or reads a clock (the adapter passes the salt and the time in).
 *
 * The record is one JSON object (docs/reference/gui-plane.md owns the shape):
 *
 *   {"schema":"v5.gui.credential.v1","user":"admin",
 *    "algo":"pbkdf2-hmac-sha256","iterations":100000,
 *    "salt":"<32 hex>","hash":"<64 hex>","must_change":1,"changed_ms":...}
 *
 * The image ships exactly one default password (v5cred_default_pass) and
 * provisioned credentials always carry must_change=1, so the default is dead
 * the first time somebody signs in and picks their own. Nothing in this file
 * ever holds that default in a stored form.
 */
#ifndef V5CRED_H
#define V5CRED_H

#include <stddef.h>

#include "lg_json.h"

#define V5CRED_SCHEMA "v5.gui.credential.v1"
#define V5CRED_USER "admin"
#define V5CRED_ALGO "pbkdf2-hmac-sha256"
#define V5CRED_SALT_BYTES 16
#define V5CRED_SALT_HEX (V5CRED_SALT_BYTES * 2)
#define V5CRED_HASH_BYTES 32
#define V5CRED_HASH_HEX (V5CRED_HASH_BYTES * 2)
/* 100k = 0.26 s steady-state (0.68 s first cold auth) via OpenSSL
 * PKCS5_PBKDF2_HMAC with ARMv8 SHA-2 (measured 2026-12-07 on 5.0.0-alpha.46.dev.1;
 * down from 1.45 s scalar C). The count lives in every record, so an existing
 * 20k record still verifies unchanged. Cost table: gui-plane.md section 3. */
#define V5CRED_ITERS 100000
#define V5CRED_ITERS_MAX 2000000
#define V5CRED_PW_MIN 10
#define V5CRED_PW_MAX 128
#define V5CRED_FILE_MAX 512

struct v5cred {
    int must_change;
    unsigned long iterations;
    unsigned char salt[V5CRED_SALT_BYTES];
    unsigned char hash[V5CRED_HASH_BYTES];
    unsigned long long changed_ms;
};

/* The image default, in the one place it lives. Callers copy it out; nothing
 * writes it to a file. */
void v5cred_default_pass(char *out, size_t outsz);

/* PBKDF2-HMAC-SHA256, one 32-byte block (dkLen is fixed at 32). */
void v5cred_hash_pw(const char *pw, size_t len, const unsigned char *salt, size_t salt_len,
                    unsigned long iterations, unsigned char out[V5CRED_HASH_BYTES]);

/* 0 ok; -1 refused with a reason. Text is bounded by V5CRED_FILE_MAX. */
int v5cred_parse(const char *text, size_t len, struct v5cred *c, char *err, size_t errsz);
/* Serialize with a trailing newline. */
int v5cred_format(const struct v5cred *c, struct lg_buf *out);
/* Fill a record from a password the operator supplied. must_change is stored
 * as given. The salt comes from the caller (entropy is the adapter's). */
int v5cred_make(struct v5cred *c, const char *pw, size_t len, int must_change,
                const unsigned char salt[V5CRED_SALT_BYTES], unsigned long long now_ms);
/* Constant-time compare of the derived key. 1 match, 0 no. */
int v5cred_verify(const struct v5cred *c, const char *pw, size_t len);
/* Policy for a new password: 0 ok, -1 refused (err carries the rule). */
int v5cred_policy(const char *pw, size_t len, char *err, size_t errsz);

#endif /* V5CRED_H */
