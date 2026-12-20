/* Host unit tests for src/lg6151m-modemd/sms.c. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L

#include "sms.h"
#include "lg_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
static int fails;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        checks++;                                                             \
        if (!(cond)) {                                                        \
            fails++;                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));   \
        }                                                                     \
    } while (0)

static void test_number_and_mask(void)
{
    char masked[16];

    CHECK(sms_validate_number("10086") == 0, "short carrier code ok");
    CHECK(sms_validate_number("+8613800138000") == 0, "E.164 ok");
    CHECK(sms_validate_number("123") == 0, "3 digits ok");
    CHECK(sms_validate_number("12345678901234567890") == 0, "20 digits ok");
    CHECK(sms_validate_number("") != 0, "empty rejected");
    CHECK(sms_validate_number("12") != 0, "2 digits rejected");
    CHECK(sms_validate_number("+12") != 0, "+2 digits rejected");
    CHECK(sms_validate_number("123456789012345678901") != 0, "21 digits rejected");
    CHECK(sms_validate_number("10086;AT") != 0, "AT injection rejected");
    CHECK(sms_validate_number("++10086") != 0, "double plus rejected");
    CHECK(sms_validate_number("100 86") != 0, "space rejected");

    sms_mask_number("+8613800138000", masked, sizeof masked);
    CHECK(strcmp(masked, "***8000") == 0, "mask keeps last 4 digits");
    sms_mask_number("1008", masked, sizeof masked);
    CHECK(strcmp(masked, "***") == 0, "mask hides short numbers");
}

static void test_encode_and_decode(void)
{
    enum sms_enc enc;
    char out[1024];
    char dec[1024];
    char err[128];

    CHECK(sms_encode_send("Hello V5!", &enc, out, sizeof out, err, sizeof err) == 0,
          "ASCII encode ok");
    CHECK(enc == SMS_ENC_GSM7, "plain ASCII uses GSM7");
    CHECK(strcmp(out, "Hello V5!") == 0, "GSM7 literal preserved");

    /* Double quote forces UCS2 so AT+EMGS="..." is never broken */
    CHECK(sms_encode_send("say \"hi\"", &enc, out, sizeof out, err, sizeof err) == 0,
          "quote ASCII encode ok");
    CHECK(enc == SMS_ENC_UCS2, "quote forces UCS2");
    CHECK(sms_decode_ucs2_hex(out, strlen(out), dec, sizeof dec) > 0, "quote round-trip decodes");
    CHECK(strcmp(dec, "say \"hi\"") == 0, "quote round-trip matches");

    /* Chinese UTF-8 -> UCS2-BE hex -> UTF-8 */
    CHECK(sms_encode_send("\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C",
                          &enc, out, sizeof out, err, sizeof err) == 0,
          "Chinese encode ok");
    CHECK(enc == SMS_ENC_UCS2, "Chinese uses UCS2");
    CHECK(strcmp(out, "4F60597D4E16754C") == 0, "Chinese UCS2-BE hex exact");
    CHECK(sms_decode_ucs2_hex(out, strlen(out), dec, sizeof dec) == 12, "Chinese decode len 12");
    CHECK(strcmp(dec, "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C") == 0,
          "Chinese round-trip exact");

    /* Surrogate pair (U+1F600 = F0 9F 98 80 -> D83D DE00) */
    CHECK(sms_encode_send("\xF0\x9F\x98\x80", &enc, out, sizeof out, err, sizeof err) == 0,
          "emoji encode ok");
    CHECK(enc == SMS_ENC_UCS2, "emoji uses UCS2");
    CHECK(strcmp(out, "D83DDE00") == 0, "emoji surrogate pair hex exact");
    CHECK(sms_decode_ucs2_hex(out, strlen(out), dec, sizeof dec) == 4, "emoji decode len 4");
    CHECK(strcmp(dec, "\xF0\x9F\x98\x80") == 0, "emoji round-trip exact");

    /* Rejections */
    CHECK(sms_encode_send("", &enc, out, sizeof out, err, sizeof err) != 0, "empty rejected");
    CHECK(sms_encode_send("bad\x01" "ctrl", &enc, out, sizeof out, err, sizeof err) != 0,
          "control byte rejected");
    CHECK(sms_encode_send("\xFF\xFE", &enc, out, sizeof out, err, sizeof err) != 0,
          "invalid UTF-8 rejected");
    CHECK(sms_decode_ucs2_hex("4F6", 3, dec, sizeof dec) < 0, "non-multiple-of-4 hex rejected");
    CHECK(sms_decode_ucs2_hex("ZZZZ", 4, dec, sizeof dec) < 0, "non-hex rejected");
}

static void test_cpms_and_cmgr(void)
{
    struct sms_cpms cpms;
    struct sms_raw_part parts[6];
    struct sms_msg msgs[6];
    int n;

    CHECK(sms_parse_cpms("\r\n+CPMS: \"SM\",2,50,\"SM\",2,50,\"SM\",2,50\r\n\r\nOK\r\n", &cpms) == 0,
          "parse standard CPMS");
    CHECK(strcmp(cpms.storage, "SM") == 0 && cpms.used == 2 && cpms.total == 50,
          "CPMS values exact");

    CHECK(sms_parse_cpms("+CPMS: \"ME\", 0, 100, \"ME\", 0, 100\r\nOK", &cpms) == 0,
          "parse spaced CPMS");
    CHECK(strcmp(cpms.storage, "ME") == 0 && cpms.used == 0 && cpms.total == 100,
          "spaced CPMS values exact");

    CHECK(sms_parse_cpms("ERROR\r\n", &cpms) != 0, "ERROR CPMS rejected");

    /* Empty / error slot */
    CHECK(sms_parse_cmgr(1, "\r\n+CMS ERROR: 321\r\n", &parts[0]) != 0, "CMS ERROR rejected");
    CHECK(sms_parse_cmgr(1, "\r\nOK\r\n", &parts[0]) != 0, "empty OK slot rejected");

    /* Plain GSM7 numeric code "1234" without CSDH=1 must stay "1234" */
    CHECK(sms_parse_cmgr(1,
          "\r\n+CMGR: \"REC READ\",\"10086\",\"\",\"26/11/29,17:00:00+32\"\r\n1234\r\n\r\nOK\r\n",
          &parts[0]) == 0, "parse GSM7 1234");
    /* Plain GSM7 with CSDH=1 (dcs=0) */
    CHECK(sms_parse_cmgr(2,
          "\r\n+CMGR: \"REC UNREAD\",\"+8610010\",\"\",\"26/11/29,17:01:00+32\",145,4,0,0,\"+8613800100500\",145,5\r\nHello\r\n\r\nOK\r\n",
          &parts[1]) == 0, "parse GSM7 CSDH=1");
    CHECK(parts[1].has_dcs == 1 && parts[1].dcs == 0, "dcs=0 extracted");

    /* Out-of-order multipart Chinese SMS (part 2 at slot 3, part 1 at slot 4) */
    CHECK(sms_parse_cmgr(3,
          "\r\n+CMGR: \"REC READ\",\"00310030003000380036\",\"\",\"26/11/29,17:02:00+32\",129,68,0,8,\"+8613800100500\",145,10\r\n"
          "050003A102024E16754C\r\n\r\nOK\r\n",
          &parts[2]) == 0, "parse multipart seg 2");
    CHECK(strcmp(parts[2].from, "10086") == 0, "UCS2 sender decoded");
    CHECK(parts[2].has_udh == 1 && parts[2].udh_ref == 0xA1 &&
          parts[2].udh_total == 2 && parts[2].udh_seq == 2, "UDH seg 2 parsed");

    CHECK(sms_parse_cmgr(4,
          "\r\n+CMGR: \"REC READ\",\"10086\",\"\",\"26/11/29,17:02:00+32\",129,68,0,8,\"+8613800100500\",145,10\r\n"
          "050003A102014F60597D\r\n\r\nOK\r\n",
          &parts[3]) == 0, "parse multipart seg 1");

    n = sms_reassemble(parts, 4, msgs, 6);
    CHECK(n == 3, "4 parts reassemble into 3 messages");
    CHECK(strcmp(msgs[0].text, "1234") == 0, "GSM7 1234 not mangled as UCS2");
    CHECK(strcmp(msgs[1].text, "Hello") == 0, "GSM7 Hello intact");
    CHECK(msgs[2].nindices == 2 && msgs[2].indices[0] == 4 && msgs[2].indices[1] == 3,
          "multipart indices ordered by seq (slot 4 then slot 3)");
    CHECK(strcmp(msgs[2].text, "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C") == 0,
          "multipart Chinese reassembled in seq order");

    /* JSON formatting round-trip */
    {
        struct lg_buf buf;
        struct lg_json *doc;
        char jerr[96];

        cpms.used = 4;
        cpms.total = 50;
        snprintf(cpms.storage, sizeof cpms.storage, "SM");
        lg_buf_init(&buf);
        CHECK(sms_format_list_json(&cpms, msgs, n, &buf) == 0, "format list json ok");
        doc = lg_json_parse(lg_buf_cstr(&buf), jerr, sizeof jerr);
        CHECK(doc != NULL, "formatted JSON parses cleanly");
        if (doc != NULL) {
            CHECK(strcmp(lg_json_get_str(doc, "schema", ""), "lg6151m.sms.list.v1") == 0,
                  "schema is lg6151m.sms.list.v1");
            CHECK(lg_json_get_int(doc, "used", -1) == 4, "used is 4");
            CHECK(lg_json_len(lg_json_obj_get(doc, "messages")) == 3, "3 messages in JSON");
            lg_json_free(doc);
        }
        lg_buf_free(&buf);
    }
}

static void test_utf8_truncated(void)
{
    const unsigned char trunc3[] = { 0xE4, 0x00 };
    const unsigned char trunc4a[] = { 0xF0, 0x00 };
    const unsigned char trunc4b[] = { 0xF0, 0x90, 0x00 };
    const unsigned char *p;
    uint32_t cp = 0;

    p = trunc3;
    CHECK(sms_utf8_next(&p, &cp) == -1, "truncated 3-byte UTF-8 rejected safely");
    p = trunc4a;
    CHECK(sms_utf8_next(&p, &cp) == -1, "truncated 4-byte UTF-8 (2 bytes) rejected safely");
    p = trunc4b;
    CHECK(sms_utf8_next(&p, &cp) == -1, "truncated 4-byte UTF-8 (3 bytes) rejected safely");
}

int main(void)
{
    test_number_and_mask();
    test_encode_and_decode();
    test_cpms_and_cmgr();
    test_utf8_truncated();
    printf("test_sms: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
