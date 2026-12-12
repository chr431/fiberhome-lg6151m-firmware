/* Host unit test for lg_hash: MD5, SHA-1, SHA-256 and HMAC.
 *
 * Every expectation is a published known-answer value - RFC 1321's suite,
 * FIPS 180-4's examples, RFC 2202's and RFC 4231's HMAC cases - so a broken
 * round function cannot agree with itself. The long messages go in through
 * uneven pieces, because the block boundary is where a stream goes wrong.
 */
#include "lg_hash.h"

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

static int eq(const char *got, const char *want)
{
    return strcmp(got, want) == 0;
}

static void stream(int alg, const char *data, size_t len, size_t piece, char out[65])
{
    struct lg_hash c;
    unsigned char digest[LG_HASH_MAX_DIGEST];
    static const char digits[] = "0123456789abcdef";
    size_t n = lg_hash_len(alg);

    lg_hash_init(&c, alg);
    for (size_t off = 0; off < len; off += piece) {
        size_t take = len - off < piece ? len - off : piece;

        lg_hash_update(&c, data + off, take);
    }
    lg_hash_final(&c, digest);
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[digest[i] >> 4];
        out[2 * i + 1] = digits[digest[i] & 15];
    }
    out[2 * n] = '\0';
}

int main(void)
{
    static char million[1000000];
    char out[65];
    char key[131];

    memset(million, 'a', sizeof(million));
    memset(key, 0xaa, sizeof(key));

    /* --- the names and the sizes ------------------------------------------ */
    CHECK(lg_hash_alg("md5") == LG_HASH_MD5, "md5 is a digest");
    CHECK(lg_hash_alg("sha1") == LG_HASH_SHA1, "sha1 is a digest");
    CHECK(lg_hash_alg("sha256") == LG_HASH_SHA256, "sha256 is a digest");
    CHECK(lg_hash_alg("md4") == 0, "md4 is not a digest here");
    CHECK(lg_hash_alg(NULL) == 0, "no name is no digest");
    CHECK(lg_hash_len(LG_HASH_MD5) == 16 && lg_hash_len(LG_HASH_SHA1) == 20 &&
          lg_hash_len(LG_HASH_SHA256) == 32, "the three sizes");
    CHECK(lg_hash_len(99) == 0, "another number has no size");

    /* --- MD5: RFC 1321's suite --------------------------------------------- */
    lg_hash_hex(LG_HASH_MD5, "", 0, out);
    CHECK(eq(out, "d41d8cd98f00b204e9800998ecf8427e"), "md5 of nothing");
    lg_hash_hex(LG_HASH_MD5, "abc", 3, out);
    CHECK(eq(out, "900150983cd24fb0d6963f7d28e17f72"), "md5 of abc");
    lg_hash_hex(LG_HASH_MD5, "message digest", 14, out);
    CHECK(eq(out, "f96b697d7cb7938d525a2f31aaf161d0"), "md5 of message digest");
    lg_hash_hex(LG_HASH_MD5, "abcdefghijklmnopqrstuvwxyz", 26, out);
    CHECK(eq(out, "c3fcd3d76192e4007dfb496cca67e13b"), "md5 of the alphabet");
    lg_hash_hex(LG_HASH_MD5,
               "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", 62, out);
    CHECK(eq(out, "d174ab98d277d9f5a5611c2c9f419d9f"), "md5 of the alphanumerics");
    lg_hash_hex(LG_HASH_MD5, "123456789012345678901234567890123456789012345678901234567890"
               "12345678901234567890", 80, out);
    CHECK(eq(out, "57edf4a22be3c955ac49da2e2107b67a"), "md5 of eight decades of digits");
    stream(LG_HASH_MD5, million, sizeof(million), 64, out);
    CHECK(eq(out, "7707d6ae4e027c70eea2a935c2296f21"), "md5 of a million a, by the block");
    stream(LG_HASH_MD5, million, sizeof(million), 37, out);
    CHECK(eq(out, "7707d6ae4e027c70eea2a935c2296f21"), "md5 of a million a, by 37");

    /* --- SHA-1: FIPS 180-4's examples -------------------------------------- */
    lg_hash_hex(LG_HASH_SHA1, "", 0, out);
    CHECK(eq(out, "da39a3ee5e6b4b0d3255bfef95601890afd80709"), "sha1 of nothing");
    lg_hash_hex(LG_HASH_SHA1, "abc", 3, out);
    CHECK(eq(out, "a9993e364706816aba3e25717850c26c9cd0d89d"), "sha1 of abc");
    lg_hash_hex(LG_HASH_SHA1, "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
               out);
    CHECK(eq(out, "84983e441c3bd26ebaae4aa1f95129e5e54670f1"), "sha1 of the two-block message");
    stream(LG_HASH_SHA1, million, sizeof(million), 1000, out);
    CHECK(eq(out, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"), "sha1 of a million a, by 1000");
    stream(LG_HASH_SHA1, million, sizeof(million), 1, out);
    CHECK(eq(out, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"), "sha1 of a million a, by one");

    /* --- SHA-256: FIPS 180-4's examples ------------------------------------ */
    lg_hash_hex(LG_HASH_SHA256, "", 0, out);
    CHECK(eq(out, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
          "sha256 of nothing");
    lg_hash_hex(LG_HASH_SHA256, "abc", 3, out);
    CHECK(eq(out, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
          "sha256 of abc");
    lg_hash_hex(LG_HASH_SHA256, "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
               out);
    CHECK(eq(out, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"),
          "sha256 of the two-block message");
    stream(LG_HASH_SHA256, million, sizeof(million), 641, out);
    CHECK(eq(out, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"),
          "sha256 of a million a, by 641");

    /* --- every padding boundary, each streamed three ways ------------------
     * The block is where a stream goes wrong: before the 56-byte seam, at it,
     * after it, at a whole block, and just either side of one. */
    static const struct { int alg; size_t len; const char *hex; } bounds[] = {
        {LG_HASH_MD5, 1, "0cc175b9c0f1b6a831c399e269772661"},
        {LG_HASH_MD5, 54, "eced9e0b81ef2bba605cbc5e2e76a1d0"},
        {LG_HASH_MD5, 55, "ef1772b6dff9a122358552954ad0df65"},
        {LG_HASH_MD5, 56, "3b0c8ac703f828b04c6c197006d17218"},
        {LG_HASH_MD5, 57, "652b906d60af96844ebd21b674f35e93"},
        {LG_HASH_MD5, 63, "b06521f39153d618550606be297466d5"},
        {LG_HASH_MD5, 64, "014842d480b571495a4a0363793f7367"},
        {LG_HASH_MD5, 65, "c743a45e0d2e6a95cb859adae0248435"},
        {LG_HASH_MD5, 119, "8a7bd0732ed6a28ce75f6dabc90e1613"},
        {LG_HASH_MD5, 120, "5f61c0ccad4cac44c75ff505e1f1e537"},
        {LG_HASH_MD5, 127, "020406e1d05cdc2aa287641f7ae2cc39"},
        {LG_HASH_MD5, 128, "e510683b3f5ffe4093d021808bc6ff70"},
        {LG_HASH_MD5, 129, "b325dc1c6f5e7a2b7cf465b9feab7948"},
        {LG_HASH_MD5, 1000, "cabe45dcc9ae5b66ba86600cca6b8ba8"},
        {LG_HASH_MD5, 4096, "21a199c53f422a380e20b162fb6ebe9c"},
        {LG_HASH_MD5, 65536, "2d61aa54b58c2e94403fb092c3dbc027"},
        {LG_HASH_SHA1, 1, "86f7e437faa5a7fce15d1ddcb9eaeaea377667b8"},
        {LG_HASH_SHA1, 54, "b05d71c64979cb95fa74a33cdb31a40d258ae02e"},
        {LG_HASH_SHA1, 55, "c1c8bbdc22796e28c0e15163d20899b65621d65a"},
        {LG_HASH_SHA1, 56, "c2db330f6083854c99d4b5bfb6e8f29f201be699"},
        {LG_HASH_SHA1, 57, "f08f24908d682555111be7ff6f004e78283d989a"},
        {LG_HASH_SHA1, 63, "03f09f5b158a7a8cdad920bddc29b81c18a551f5"},
        {LG_HASH_SHA1, 64, "0098ba824b5c16427bd7a1122a5a442a25ec644d"},
        {LG_HASH_SHA1, 65, "11655326c708d70319be2610e8a57d9a5b959d3b"},
        {LG_HASH_SHA1, 119, "ee971065aaa017e0632a8ca6c77bb3bf8b1dfc56"},
        {LG_HASH_SHA1, 120, "f34c1488385346a55709ba056ddd08280dd4c6d6"},
        {LG_HASH_SHA1, 127, "89d95fa32ed44a7c610b7ee38517ddf57e0bb975"},
        {LG_HASH_SHA1, 128, "ad5b3fdbcb526778c2839d2f151ea753995e26a0"},
        {LG_HASH_SHA1, 129, "d96debf1bdcbc896e6c134ea76e8141f40d78536"},
        {LG_HASH_SHA1, 1000, "291e9a6c66994949b57ba5e650361e98fc36b1ba"},
        {LG_HASH_SHA1, 4096, "8c51fb6a0b587ec95ca74acfa43df7539b486297"},
        {LG_HASH_SHA1, 65536, "79db5888b5d38e10afbdbd14a19cd1caa9044c65"},
        {LG_HASH_SHA256, 1, "ca978112ca1bbdcafac231b39a23dc4da786eff8147c4e72b9807785afee48bb"},
        {LG_HASH_SHA256, 54, "a3f01b6939256127582ac8ae9fb47a382a244680806a3f613a118851c1ca1d47"},
        {LG_HASH_SHA256, 55, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318"},
        {LG_HASH_SHA256, 56, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a"},
        {LG_HASH_SHA256, 57, "f13b2d724659eb3bf47f2dd6af1accc87b81f09f59f2b75e5c0bed6589dfe8c6"},
        {LG_HASH_SHA256, 63, "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34"},
        {LG_HASH_SHA256, 64, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb"},
        {LG_HASH_SHA256, 65, "635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0"},
        {LG_HASH_SHA256, 119, "31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb"},
        {LG_HASH_SHA256, 120, "2f3d335432c70b580af0e8e1b3674a7c020d683aa5f73aaaedfdc55af904c21c"},
        {LG_HASH_SHA256, 127, "c57e9278af78fa3cab38667bef4ce29d783787a2f731d4e12200270f0c32320a"},
        {LG_HASH_SHA256, 128, "6836cf13bac400e9105071cd6af47084dfacad4e5e302c94bfed24e013afb73e"},
        {LG_HASH_SHA256, 129, "c12cb024a2e5551cca0e08fce8f1c5e314555cc3fef6329ee994a3db752166ae"},
        {LG_HASH_SHA256, 1000, "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3"},
        {LG_HASH_SHA256, 4096, "c93eee2d0db02f10acc7460d9576e122dcf8cd53c4bf8dfcae1b3e74ebcfff5a"},
        {LG_HASH_SHA256, 65536, "bf718b6f653bebc184e1479f1935b8da974d701b893afcf49e701f3e2f9f9c5a"},
    };
    static const size_t pieces[] = {0, 7, 1000};
    int bounds_bad = 0;

    for (size_t i = 0; i < sizeof(bounds) / sizeof(bounds[0]); i++) {
        for (size_t j = 0; j < sizeof(pieces) / sizeof(pieces[0]); j++) {
            size_t piece = pieces[j] == 0 ? bounds[i].len : pieces[j];

            stream(bounds[i].alg, million, bounds[i].len, piece, out);
            if (!eq(out, bounds[i].hex)) {
                printf("FAIL digest %d of %zu bytes by %zu: %s\n", bounds[i].alg,
                       bounds[i].len, piece, out);
                bounds_bad++;
            }
        }
    }
    checks += (int)(sizeof(bounds) / sizeof(bounds[0])) * (int)(sizeof(pieces) / sizeof(pieces[0]));
    failures += bounds_bad;
    CHECK(bounds_bad == 0, "every digest at every padding boundary");

    /* --- HMAC: RFC 2202 and RFC 4231 --------------------------------------- */
    memset(key, 0x0b, 16);
    v5hmac_hex(LG_HASH_MD5, key, 16, "Hi There", 8, out);
    CHECK(eq(out, "9294727a3638bb1c13f48ef8158bfc9d"), "hmac-md5, a binary key");
    v5hmac_hex(LG_HASH_SHA1, key, 16, "Hi There", 8, out);
    CHECK(eq(out, "675b0b3a1b4ddf4e124872da6c2f632bfed957e9"), "hmac-sha1, a binary key");
    memset(key, 0x0b, 20);
    v5hmac_hex(LG_HASH_SHA256, key, 20, "Hi There", 8, out);
    CHECK(eq(out, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"),
          "hmac-sha256, a binary key");
    v5hmac_hex(LG_HASH_MD5, "Jefe", 4, "what do ya want for nothing?", 28, out);
    CHECK(eq(out, "750c783e6ab0b503eaa86e310a5db738"), "hmac-md5, Jefe");
    v5hmac_hex(LG_HASH_SHA1, "Jefe", 4, "what do ya want for nothing?", 28, out);
    CHECK(eq(out, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79"), "hmac-sha1, Jefe");
    v5hmac_hex(LG_HASH_SHA256, "Jefe", 4, "what do ya want for nothing?", 28, out);
    CHECK(eq(out, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"),
          "hmac-sha256, Jefe");
    /* A key longer than the block is hashed first. */
    memset(key, 0xaa, sizeof(key));
    v5hmac_hex(LG_HASH_SHA256, key, 131, "Test Using Larger Than Block-Size Key - Hash Key First",
               strlen("Test Using Larger Than Block-Size Key - Hash Key First"), out);
    CHECK(eq(out, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"),
          "hmac-sha256, a key longer than the block");
    v5hmac_hex(LG_HASH_MD5, key, 131, "key first", strlen("key first"), out);
    CHECK(eq(out, "294d988e7d3fd643d739637f4592fc85"), "hmac-md5, a key longer than the block");
    v5hmac_hex(LG_HASH_SHA1, key, 131, "key first", strlen("key first"), out);
    CHECK(eq(out, "ce05affd6d1503680b71cfda7bdf0524333a740b"), "hmac-sha1, a key longer than the block");
    /* The block itself is not longer than the block: it is padded, not hashed. */
    memset(key, 0xaa, 64);
    v5hmac_hex(LG_HASH_SHA1, key, 64, "key first", strlen("key first"), out);
    CHECK(!eq(out, "ce05affd6d1503680b71cfda7bdf0524333a740b"),
          "a key of exactly the block is not hashed first");

    printf("test_v5hash: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
