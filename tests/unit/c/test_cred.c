/* Host unit test for the GUI credential: PBKDF2, record, policy.
 *
 * Every hash expectation below is a published known-answer value (PBKDF2-HMAC-SHA256
 * vectors computed with a second implementation) pinning the deployed OpenSSL KDF.
 */
#include "cred.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond, name)                                                          \
    do {                                                                           \
        checks++;                                                                  \
        if (cond) {                                                                \
            printf("ok   %s\n", name);                                            \
        } else {                                                                   \
            printf("FAIL %s (line %d)\n", name, __LINE__);                        \
            failures++;                                                            \
        }                                                                          \
    } while (0)

static void hex_of(const unsigned char *in, size_t len, char *out)
{
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = d[in[i] >> 4];
        out[i * 2 + 1] = d[in[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

static void kdf_hex(const char *pw, const char *salt, unsigned long iters, char out[65])
{
    unsigned char md[V5CRED_HASH_BYTES];
    v5cred_hash_pw(pw, strlen(pw), (const unsigned char *)salt, strlen(salt), iters, md);
    hex_of(md, sizeof(md), out);
}

int main(void)
{
    char got[65];
    char err[96];
    struct v5cred c, back;
    struct v5_buf buf;
    unsigned char salt[V5CRED_SALT_BYTES];
    char dflt[64];
    char text[V5CRED_FILE_MAX];

    /* ---- PBKDF2-HMAC-SHA256 known answers ------------------------------ */
    kdf_hex("password", "salt", 1, got);
    CHECK(strcmp(got, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b") == 0,
          "pbkdf2 c=1");
    kdf_hex("password", "salt", 2, got);
    CHECK(strcmp(got, "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43") == 0,
          "pbkdf2 c=2 (the xor fold)");
    kdf_hex("password", "salt", 4096, got);
    CHECK(strcmp(got, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a") == 0,
          "pbkdf2 c=4096");

    /* ---- the image default -------------------------------------------- */
    v5cred_default_pass(dflt, sizeof(dflt));
    CHECK(strlen(dflt) >= 8, "the image default is at least 8 characters");
    {
        unsigned char md[V5CRED_HASH_BYTES];
        v5cred_hash_pw(dflt, strlen(dflt), (const unsigned char *)"0123456789abcdef", 16,
                       V5CRED_ITERS, md);
        hex_of(md, sizeof(md), got);
    }
    /* Golden vector for the image default at V5CRED_ITERS. When the Lead set the
     * cost to 100000 (A24, 2026-11-21) this literal kept the 20000 vector and
     * the unit went red without a gate noticing - this suite runs from
     * run_webd_tests.sh, not from make check. If the count moves again, move
     * this vector with it and say so in the commit. */
    CHECK(strcmp(got, "d53d41062b2faa0f364a5ac9cc9903babf544d2e68017ef63b1a763e33dcfdf9") == 0,
          "the default at the record's iteration count");

    /* ---- a record round trip ------------------------------------------ */
    for (int i = 0; i < V5CRED_SALT_BYTES; i++) {
        salt[i] = (unsigned char)(i * 7 + 1);
    }
    CHECK(v5cred_make(&c, "a-long-enough-secret", 20, 1, salt, 1763500000000ULL) == 0,
          "make a record");
    CHECK(c.must_change == 1 && c.iterations == V5CRED_ITERS, "a new record asks for a change");
    CHECK(v5cred_verify(&c, "a-long-enough-secret", 20) == 1, "the right password verifies");
    CHECK(v5cred_verify(&c, "a-long-enough-secreT", 20) == 0, "one wrong byte does not");
    CHECK(v5cred_verify(&c, "a-long-enough-secret!", 21) == 0, "a longer password does not");
    v5_buf_init(&buf);
    CHECK(v5cred_format(&c, &buf) == 0, "format a record");
    snprintf(text, sizeof(text), "%s", v5_buf_cstr(&buf));
    v5_buf_free(&buf);
    CHECK(strstr(text, "\"schema\":\"" V5CRED_SCHEMA "\"") != NULL, "the record names its schema");
    CHECK(strstr(text, "must_change\":1") != NULL, "the record carries the change request");
    memset(&back, 0xaa, sizeof(back));
    CHECK(v5cred_parse(text, strlen(text), &back, err, sizeof(err)) == 0, "parse it back");
    CHECK(back.must_change == 1 && back.iterations == c.iterations && back.changed_ms == c.changed_ms,
          "the parsed record keeps its fields");
    CHECK(memcmp(back.salt, c.salt, sizeof(c.salt)) == 0 && memcmp(back.hash, c.hash, sizeof(c.hash)) == 0,
          "the parsed record keeps salt and hash");
    CHECK(v5cred_verify(&back, "a-long-enough-secret", 20) == 1, "the parsed record verifies");
    {
        struct v5cred off;
        struct v5_buf b2;
        CHECK(v5cred_make(&off, "another-long-secret", 20, 0, salt, 7) == 0, "a settled record");
        v5_buf_init(&b2);
        CHECK(v5cred_format(&off, &b2) == 0, "format it");
        CHECK(v5cred_parse(v5_buf_cstr(&b2), b2.len, &back, err, sizeof(err)) == 0 &&
                  back.must_change == 0,
              "must_change=0 survives the round trip");
        v5_buf_free(&b2);
    }

    /* ---- refusals ------------------------------------------------------ */
    {
        const char *foreign = "{\"schema\":\"v5.gui.credential.v0\"}";
        CHECK(v5cred_parse(foreign, strlen(foreign), &back, err, sizeof(err)) != 0,
              "a foreign schema is refused");
    }
    CHECK(v5cred_parse("not json", 8, &back, err, sizeof(err)) != 0, "garbage is refused");
    CHECK(v5cred_parse("{}", 2, &back, err, sizeof(err)) != 0, "an empty object is refused");
    {
        char bad[V5CRED_FILE_MAX];
        snprintf(bad, sizeof(bad),
                 "{\"schema\":\"" V5CRED_SCHEMA "\",\"user\":\"admin\",\"algo\":\""
                 V5CRED_ALGO "\",\"iterations\":1,\"salt\":\"%032d\",\"hash\":\"%064d\"}",
                 0, 0);
        CHECK(v5cred_parse(bad, strlen(bad), &back, err, sizeof(err)) != 0,
              "an iteration count below the floor is refused");
        snprintf(bad, sizeof(bad),
                 "{\"schema\":\"" V5CRED_SCHEMA "\",\"user\":\"admin\",\"algo\":\""
                 V5CRED_ALGO "\",\"iterations\":20000,\"salt\":\"00\",\"hash\":\"%064d\"}",
                 0);
        CHECK(v5cred_parse(bad, strlen(bad), &back, err, sizeof(err)) != 0,
              "a short salt is refused");
        snprintf(bad, sizeof(bad),
                 "{\"schema\":\"" V5CRED_SCHEMA "\",\"user\":\"root\",\"algo\":\""
                 V5CRED_ALGO "\",\"iterations\":20000,\"salt\":\"%032d\",\"hash\":\"%064d\"}",
                 0, 0);
        CHECK(v5cred_parse(bad, strlen(bad), &back, err, sizeof(err)) != 0,
              "another user is refused");
        snprintf(bad, sizeof(bad),
                 "{\"schema\":\"" V5CRED_SCHEMA "\",\"user\":\"admin\",\"algo\":\""
                 V5CRED_ALGO "\",\"iterations\":20000,\"salt\":\"%032d\",\"hash\":\"%064d\"}",
                 0, 0);
        CHECK(v5cred_parse(bad, strlen(bad), &back, err, sizeof(err)) == 0 &&
                  back.must_change == 1,
              "a record without the flag still asks for a change");
    }
    CHECK(v5cred_parse(text, V5CRED_FILE_MAX, &back, err, sizeof(err)) != 0,
          "an oversized document is refused");

    /* ---- policy -------------------------------------------------------- */
    CHECK(v5cred_policy("short", 5, err, sizeof(err)) != 0, "a short password is refused");
    {
        char longpw[V5CRED_PW_MAX + 24];
        for (size_t i = 0; i < sizeof(longpw) - 1; i++) {
            longpw[i] = (char)('a' + (i % 26));
        }
        longpw[sizeof(longpw) - 1] = '\0';
        CHECK(v5cred_policy(longpw, sizeof(longpw), err, sizeof(err)) != 0,
              "an over-long password is refused");
        CHECK(v5cred_policy(longpw, V5CRED_PW_MAX, err, sizeof(err)) == 0,
              "the maximum length is accepted");
    }
    CHECK(v5cred_policy("has-a-control-char\t", 19, err, sizeof(err)) != 0,
          "a control character is refused");
    CHECK(v5cred_policy("aaaaaaaaaaaa", 12, err, sizeof(err)) != 0,
          "one repeated character is refused");
    CHECK(v5cred_policy(dflt, strlen(dflt), err, sizeof(err)) != 0,
          "the image default cannot be kept");
    CHECK(v5cred_policy("password1", 9, err, sizeof(err)) != 0, "a refusal-listed password is refused");
    CHECK(v5cred_policy("Admiral-Buttercup-9", 19, err, sizeof(err)) == 0,
          "a reasonable password is accepted");
    CHECK(v5cred_policy("correct horse battery", 21, err, sizeof(err)) == 0,
          "spaces are allowed");

    printf("\n%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
