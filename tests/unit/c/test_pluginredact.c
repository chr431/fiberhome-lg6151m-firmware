/* test_pluginredact - every word a plugin says is redacted before it is
 * written (ADR-0054, the design's sections 10 and 15).
 *
 * A secret and the forms a portal asks for - itself, percent-encoded as curl
 * writes it, base64 in either alphabet with or without padding, hex in either
 * case - are placed in a text and in the string values of a JSON text, and
 * must come out as asterisks; a key, a word that is only spelled like a
 * secret, and a text's shape must come out as they went in. The whole text is
 * redacted before a cut falls, so a secret straddling a line's end is gone.
 * The encodings below were worked out before the code was run.
 * Usage: test_pluginredact
 */
#define _GNU_SOURCE
#include "pluginredact.h"
#include "lg_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;

#define CHECK(name, cond) check(name, (cond))

static void check(const char *name, int cond)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL %s\n", name);
    }
}

static struct redact_set g_set;
static char g_buf[70000];

/* The secrets of a case: at most two. */
static int make(const char *a, const char *b)
{
    const char *secrets[2] = { a, b };
    int lens[2];

    lens[0] = a != NULL ? (int)strlen(a) : 0;
    lens[1] = b != NULL ? (int)strlen(b) : 0;
    return redact_make(&g_set, secrets, lens, (b != NULL) ? 2 : 1);
}

/* Redact a copy of `text`; NULL when it did not fit the buffer. */
static const char *redact(const char *text)
{
    size_t len = strlen(text);

    if (len >= sizeof(g_buf)) {
        return NULL;
    }
    memcpy(g_buf, text, len + 1);
    g_buf[redact_text(&g_set, g_buf, len)] = '\0';
    return g_buf;
}

static const char *redact_j(const char *text)
{
    size_t len = strlen(text);
    size_t out;

    if (len >= sizeof(g_buf)) {
        return NULL;
    }
    memcpy(g_buf, text, len + 1);
    out = redact_json(&g_set, g_buf, len);
    if (out == (size_t)-1) {
        return "(refused)";
    }
    return g_buf;
}

static int same(const char *name, const char *got, const char *want)
{
    int ok = got != NULL && strcmp(got, want) == 0;

    if (!ok) {
        printf("  want [%s]\n  got  [%s]\n", want, got != NULL ? got : "(too long)");
    }
    check(name, ok);
    return ok;
}

int main(void)
{
    static char long_text[70000];
    const char *out;

    /* --- no secret at all ------------------------------------------------- */
    {
        int rc = redact_make(&g_set, NULL, NULL, 0);

        CHECK("a plugin with no password has an empty set", rc == 0 && g_set.n == 0);
        same("and its words are not touched", redact("password is a word, not a secret"),
             "password is a word, not a secret");
    }

    /* --- the forms of one secret ----------------------------------------- */
    CHECK("a secret of four bytes makes its patterns", make("fix+ture@pw", NULL) == 0);
    same("itself, percent in both cases, base64 padded and not, hex in both cases",
         redact("plain fix+ture@pw|pct fix%2Bture%40pw|lower fix%2bture%40pw|"
                "b64 Zml4K3R1cmVAcHc=|nopad Zml4K3R1cmVAcHc|hex 6669782b74757265407077|"
                "HEX 6669782B74757265407077|"),
         "plain ****|pct ****|lower ****|b64 ****|nopad ****|hex ****|HEX ****|");
    same("a text without the secret is the same text",
         redact("the portal answered 204 and nothing else"), "the portal answered 204 and nothing else");
    same("two beside each other", redact("fix+ture@pwfix+ture@pw"), "********");
    same("at the start and at the end", redact("fix+ture@pw said fix+ture@pw"), "**** said ****");
    same("another case of its letters is another word", redact("FIX+TURE@PW fix+Ture@pw"),
         "FIX+TURE@PW fix+Ture@pw");
    same("a part of it is left alone", redact("fix+ture fix+ture@p"), "fix+ture fix+ture@p");

    /* --- the url alphabet, where standard base64 has + and / --------------- */
    CHECK("a second secret makes its patterns", make("a???b", NULL) == 0);
    same("standard and url, padded and not, percent in both cases, hex in both",
         redact("YT8/P2I= YT8/P2I YT8_P2I= YT8_P2I a%3F%3F%3Fb a%3f%3f%3fb 613f3f3f62 613F3F3F62 a???b"),
         "**** **** **** **** **** **** **** **** ****");

    /* --- two secrets, one a prefix of the other's word --------------------- */
    CHECK("two secrets make their patterns", make("alpha-one", "alpha-two") == 0);
    same("each by itself, and one with a tail", redact("alpha-one alpha-two alpha-one's alpha-three"),
         "**** **** ****'s alpha-three");
    same("their base64 forms too", redact("YWxwaGEtb25l,YWxwaGEtdHdv"), "****,****");

    /* --- a secret that is another word's beginning ------------------------ */
    CHECK("digits make patterns", make("1234", NULL) == 0);
    same("wherever it is, even inside a longer word", redact("12345 1234 x1234 12"), "****5 **** x**** 12");

    /* --- a secret that is too short to redact ------------------------------ */
    CHECK("two bytes are refused", make("ab", NULL) == -1);
    CHECK("three bytes are refused", make("abc", NULL) == -1);
    CHECK("four bytes are taken", make("abcd", NULL) == 0);

    /* --- the cut falls after the redaction -------------------------------- */
    CHECK("the first secret again", make("fix+ture@pw", NULL) == 0);
    memset(long_text, 'x', 190);
    snprintf(long_text + 190, sizeof(long_text) - 190, "fix+ture@pw and the rest of it");
    out = redact(long_text);
    CHECK("a secret at a line's end is gone", out != NULL && strncmp(out + 190, "**** a", 6) == 0);
    CHECK("and the line is four asterisks longer than its cut was",
          out != NULL && strlen(out) == 190 + 4 + strlen(" and the rest of it"));
    CHECK("nothing of it is left in the first 200 bytes",
          out != NULL && strstr(out, "fix") == NULL && strstr(out, "ture") == NULL);

    /* --- a JSON text: its string values, and never its keys --------------- */
    same("values in a plan's note",
         redact_j("{\"ttl_s\":600,\"note\":\"pw fix+ture@pw Zm no: Zml4K3R1cmVAcHc= fix%2Bture%40pw\"}"),
         "{\"ttl_s\":600,\"note\":\"pw **** Zm no: **** ****\"}");
    same("a key that is spelled like the secret stays",
         redact_j("{\"fix+ture@pw\":1,\"note\":\"fix+ture@pw\"}"), "{\"fix+ture@pw\":1,\"note\":\"****\"}");
    same("escapes go back as they came",
         redact_j("{\"note\":\"say \\\"fix+ture@pw\\\" tab\\tfix+ture@pw nl\\nend\"}"),
         "{\"note\":\"say \\\"****\\\" tab\\t**** nl\\nend\"}");
    same("a control character's escape is kept",
         redact_j("{\"note\":\"a\\u0001fix+ture@pw\\u001f b\"}"), "{\"note\":\"a\\u0001****\\u001f b\"}");
    same("UTF-8 beside it is not touched", redact_j("{\"note\":\"\xe5\xaf\x86\xe7\xa0\x81 fix+ture@pw\"}"),
         "{\"note\":\"\xe5\xaf\x86\xe7\xa0\x81 ****\"}");
    same("arrays and objects in the plan", redact_j("{\"interfaces\":[\"fix+ture@pw\"],\"a\":{\"b\":[1,\"x\"]}}"),
         "{\"interfaces\":[\"****\"],\"a\":{\"b\":[1,\"x\"]}}");
    same("a string that never ends is refused, not passed on", redact_j("{\"note\":\"fix+ture@pw"),
         "(refused)");
    CHECK("a secret that is spelled like a token is taken in a value only",
          make("true", NULL) == 0);
    same("true and null are not strings", redact_j("{\"on\":true,\"n\":null,\"note\":\"true\"}"),
         "{\"on\":true,\"n\":null,\"note\":\"****\"}");

    /* --- the codec, by itself ---------------------------------------------- */
    {
        char buf[64];
        int rc;

        rc = lg_b64_encode(buf, sizeof(buf), (const unsigned char *)"hello, world", 12, LG_B64_PADDED);
        CHECK("base64 of a text", rc == 16 && strcmp(buf, "aGVsbG8sIHdvcmxk") == 0);
        rc = lg_b64_encode(buf, sizeof(buf), (const unsigned char *)"\xff\xff", 2, LG_B64_PADDED);
        CHECK("base64 of two bytes is padded", rc == 4 && strcmp(buf, "//8=") == 0);
        rc = lg_b64_encode(buf, sizeof(buf), (const unsigned char *)"\xff\xff", 2, LG_B64_URL);
        CHECK("the url alphabet, without padding", rc == 3 && strcmp(buf, "__8") == 0);
        rc = lg_b64_decode("//8=", 4, buf, sizeof(buf));
        CHECK("the standard alphabet decodes, padded", rc == 2 && memcmp(buf, "\xff\xff", 2) == 0);
        rc = lg_b64_decode("__8\n", 4, buf, sizeof(buf));
        CHECK("the url alphabet decodes, without padding, past a line break",
              rc == 2 && memcmp(buf, "\xff\xff", 2) == 0);
        rc = lg_b64_decode("Zm9v\n//8=\n", 10, buf, sizeof(buf));
        CHECK("a line break inside a text is skipped",
              rc == 5 && memcmp(buf, "foo\xff\xff", 5) == 0);
        rc = lg_b64_decode("YQ==n", 5, buf, sizeof(buf));
        CHECK("a character after the padding is not base64", rc == -1);
        rc = lg_b64_decode("AAAA==", 6, buf, sizeof(buf));
        CHECK("padding a whole group is not base64", rc == -1);
        rc = lg_b64_decode("A", 1, buf, sizeof(buf));
        CHECK("a lone character is not base64", rc == -1);
        rc = lg_hex_encode(buf, sizeof(buf), (const unsigned char *)"\x01\x02\xff", 3, 0);
        CHECK("hex, lower-case", rc == 6 && strcmp(buf, "0102ff") == 0);
        rc = lg_hex_encode(buf, sizeof(buf), (const unsigned char *)"\x01\x02\xff", 3, 1);
        CHECK("hex, upper-case", rc == 6 && strcmp(buf, "0102FF") == 0);
        rc = lg_hex_decode("0102FF", 6, buf, sizeof(buf));
        CHECK("hex decodes in either case", rc == 3 && memcmp(buf, "\x01\x02\xff", 3) == 0);
        rc = lg_hex_decode("abc", 3, buf, sizeof(buf));
        CHECK("an odd number of digits is not hex", rc == -1);
        rc = lg_pct_encode(buf, sizeof(buf), (const unsigned char *)"a b&c=/~", 8, 1);
        CHECK("percent, as curl writes it", rc == 16 && strcmp(buf, "a%20b%26c%3D%2F~") == 0);
        rc = lg_pct_decode("a%20b%2bc%2C", 12, buf, sizeof(buf));
        CHECK("percent decodes in either case", rc == 6 && memcmp(buf, "a b+c,", 6) == 0);
        rc = lg_pct_decode("a%zz", 4, buf, sizeof(buf));
        CHECK("a bad escape is refused", rc == -1);
        rc = lg_pct_decode("a%2", 3, buf, sizeof(buf));
        CHECK("an escape that is cut short is refused", rc == -1);
        rc = lg_b64_encode(buf, 8, (const unsigned char *)"12345678", 8, LG_B64_PADDED);
        CHECK("a buffer too small is refused, not overrun", rc == -1);
        rc = lg_pct_encode(buf, 4, (const unsigned char *)"a b", 3, 0);
        CHECK("percent with no room is refused", rc == -1);
    }

    printf("test_pluginredact: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
