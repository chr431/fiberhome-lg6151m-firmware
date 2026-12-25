/* Host unit tests for src/lg6151m-modemd/sms_pdu.c. Original code, MIT.
 *
 * The vectors are of two kinds: the two messages the box's store held on
 * 2026-11-30 (exp6-0607-cmgl-raw.log: a 0x0607 read that matched
 * AT+CMGL=4 byte for byte), and octets worked out from TS 23.038 by hand
 * ("hello" is E8 32 9B FD 06). */
#define _POSIX_C_SOURCE 200809L

#include "sms.h"
#include "sms_pdu.h"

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

static int hex_of(const char *hex, uint8_t *out, size_t max)
{
    size_t n = strlen(hex) / 2;

    if (n > max) {
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;

        if (sscanf(hex + 2 * i, "%2x", &v) != 1) {
            return -1;
        }
        out[i] = (uint8_t)v;
    }
    return (int)n;
}

/* The store's slot 1 and slot 2 on 2026-11-30: "test" from +8613800138000. */
static const char *DELIVER1 = "0891689102020005F0200D91683108108300f000006211928194522304F4F29C0E";
static const char *DELIVER2 = "0891689102020005F0240D91683108108300f000006211920200742304F4F29C0E";

static void test_gsm7_alphabet(void)
{
    uint8_t oct[300];
    size_t no = 0;
    size_t ns = 0;
    char text[512];
    static const uint8_t hello[5] = { 0xE8, 0x32, 0x9B, 0xFD, 0x06 };
    static const uint8_t brace[4] = { 0xE1, 0x0D, 0x4A, 0x0C };

    CHECK(sms_gsm7_pack("hello", oct, sizeof oct, &no, &ns) == 0, "hello packs");
    CHECK(no == 5 && ns == 5, "hello is 5 septets in 5 octets");
    CHECK(memcmp(oct, hello, 5) == 0, "hello is E8 32 9B FD 06");
    CHECK(sms_gsm7_unpack(oct, no, ns, 0, text, sizeof text) == 5 && strcmp(text, "hello") == 0,
          "hello unpacks");
    CHECK(sms_gsm7_pack("a{b", oct, sizeof oct, &no, &ns) == 0, "an extension character packs");
    CHECK(no == 4 && ns == 4 && memcmp(oct, brace, 4) == 0, "a{b is E1 0D 4A 0C");
    CHECK(sms_gsm7_unpack(oct, no, ns, 0, text, sizeof text) == 3 && strcmp(text, "a{b") == 0,
          "a{b unpacks");
    CHECK(sms_gsm7_pack("^}\\|~\f", oct, sizeof oct, &no, &ns) == 0, "every extension character");
    CHECK(ns == 12, "six extension characters are twelve septets");
    CHECK(sms_gsm7_unpack(oct, no, ns, 0, text, sizeof text) == 6 &&
              strcmp(text, "^}\\|~\f") == 0,
          "and come back");
    CHECK(sms_gsm7_pack("hello", oct, 4, &no, &ns) == -1, "no room is refused");
    CHECK(sms_gsm7_pack("a", oct, sizeof oct, &no, &ns) == 0 && ns == 1 && oct[0] == 0x61,
          "one character in the alphabet packs (it once read as outside it)");
    CHECK(sms_gsm7_pack("\xe4\xbd\xa0", oct, sizeof oct, &no, &ns) == 1,
          "a character outside the alphabet says UCS2");
    CHECK(sms_gsm7_pack("\xff", oct, sizeof oct, &no, &ns) == -1, "invalid UTF-8 is refused");

    /* The store's own user data: four septets. */
    {
        static const uint8_t ud[4] = { 0xF4, 0xF2, 0x9C, 0x0E };

        CHECK(sms_gsm7_unpack(ud, 4, 4, 0, text, sizeof text) == 4 && strcmp(text, "test") == 0,
              "F4 F2 9C 0E is \"test\"");
    }
}

static void test_submit_single(void)
{
    struct sms_pdu_part parts[SMS_MAX_PARTS];
    enum sms_pdu_enc enc;
    char err[128] = "";
    /* The forms the modem took on 2026-11-30: no report request, no validity
     * period (first octet 0x01), the length AT+CMGS names without the centre. */
    static const uint8_t gsm[] = { 0x00, 0x01, 0x00, 0x05, 0x81, 0x01, 0x80, 0xF6,
                                   0x00, 0x00, 0x05, 0xE8, 0x32, 0x9B, 0xFD, 0x06 };
    static const uint8_t ucs2[] = { 0x00, 0x01, 0x00, 0x0D, 0x91, 0x68, 0x31, 0x08, 0x10, 0x83,
                                    0x00, 0xF0, 0x00, 0x08, 0x04, 0x4F, 0x60, 0x59, 0x7D };
    int n;

    n = sms_pdu_build_submit("10086", "hello", parts, SMS_MAX_PARTS, &enc, err, sizeof err);
    CHECK(n == 1 && enc == SMS_PDU_ENC_GSM7, "hello to 10086 is one GSM 7-bit part");
    CHECK(parts[0].len == sizeof gsm && memcmp(parts[0].pdu, gsm, sizeof gsm) == 0,
          "the octets are the worked-out SMS-SUBMIT");
    CHECK(sms_pdu_tp_len(parts[0].pdu, parts[0].len) == 15, "the TPDU is 15 octets");
    CHECK(parts[0].total == 1 && parts[0].seq == 1, "one part");

    /* The alphabet decides, not the length: one character in it is GSM 7-bit
     * (a one-character text once read as UCS2), uppercase ASCII is in the
     * 3GPP TS 23.038 default alphabet, and an extension character is two septets. */
    n = sms_pdu_build_submit("10086", "x", parts, SMS_MAX_PARTS, &enc, err, sizeof err);
    CHECK(n == 1 && enc == SMS_PDU_ENC_GSM7 && parts[0].len == 12 && parts[0].pdu[10] == 1 &&
              parts[0].pdu[11] == 0x78,
          "x is one GSM 7-bit part: UDL 1, the septet 0x78");
    n = sms_pdu_build_submit("10086", "V", parts, SMS_MAX_PARTS, &enc, err, sizeof err);
    CHECK(n == 1 && enc == SMS_PDU_ENC_GSM7 && parts[0].len == 12 && parts[0].pdu[10] == 1 &&
              parts[0].pdu[11] == 0x56,
          "V is one GSM 7-bit part: UDL 1, the septet 0x56");
    n = sms_pdu_build_submit("10086", "a{b", parts, SMS_MAX_PARTS, &enc, err, sizeof err);
    CHECK(n == 1 && enc == SMS_PDU_ENC_GSM7 && parts[0].pdu[10] == 4,
          "a{b is GSM 7-bit, four septets: the brace two");

    n = sms_pdu_build_submit("+8613800138000", "\xe4\xbd\xa0\xe5\xa5\xbd", parts, SMS_MAX_PARTS,
                             &enc, err, sizeof err);
    CHECK(n == 1 && enc == SMS_PDU_ENC_UCS2, "two Chinese characters are one UCS2 part");
    CHECK(parts[0].len == sizeof ucs2 && memcmp(parts[0].pdu, ucs2, sizeof ucs2) == 0,
          "the octets are the worked-out UCS2 SMS-SUBMIT");
    CHECK(sms_pdu_tp_len(parts[0].pdu, parts[0].len) == 18, "the TPDU is 18 octets");

    /* 160 septets is one message; 161 is two. */
    {
        char text[256];

        memset(text, 'a', 160);
        text[160] = '\0';
        n = sms_pdu_build_submit("10086", text, parts, SMS_MAX_PARTS, &enc, err, sizeof err);
        CHECK(n == 1 && parts[0].pdu[parts[0].len - 141] == 160, "160 characters: one part");
        text[160] = 'a';
        text[161] = '\0';
        n = sms_pdu_build_submit("10086", text, parts, SMS_MAX_PARTS, &enc, err, sizeof err);
        CHECK(n == 2, "161 characters: two parts");
        text[153] = '{';
        /* 153 'a' and an escape pair would not fit the first part's 153
         * septets: the pair moves whole to the second part. */
        n = sms_pdu_build_submit("10086", text, parts, SMS_MAX_PARTS, &enc, err, sizeof err);
        CHECK(n == 2, "an escape pair is not cut");
    }
    CHECK(sms_pdu_build_submit("10086", "", parts, SMS_MAX_PARTS, &enc, err, sizeof err) == -1,
          "an empty text is refused");
    CHECK(sms_pdu_build_submit(NULL, "x", parts, SMS_MAX_PARTS, &enc, err, sizeof err) == -1,
          "no destination is refused");
}

static void test_submit_concatenated(void)
{
    struct sms_pdu_part parts[SMS_MAX_PARTS];
    enum sms_pdu_enc enc;
    char err[128] = "";
    char text[SMS_PDU_GSM7_SINGLE + 2];
    int n;

    /* GSM 7-bit: 160 characters and one. The first part takes 153 (160
     * less the header's 7 septets), the second the other eight. The fixed
     * part before the user data is 11 octets: centre length, first octet,
     * MR, a 5-octet address, PID, DCS, UDL. */
    memset(text, 'a', SMS_PDU_GSM7_SINGLE);
    text[SMS_PDU_GSM7_SINGLE] = 'z';
    text[SMS_PDU_GSM7_SINGLE + 1] = '\0';
    n = sms_pdu_build_submit("10086", text, parts, SMS_MAX_PARTS, &enc, err, sizeof err);
    CHECK(n == 2 && enc == SMS_PDU_ENC_GSM7, "161 characters are two GSM 7-bit parts");
    CHECK(parts[0].total == 2 && parts[0].seq == 1 && parts[1].seq == 2 &&
              parts[0].ref == parts[1].ref,
          "the parts name their message and their order");
    CHECK(parts[0].pdu[1] == 0x41, "the first octet says submit with a header");
    CHECK(parts[0].len == 11u + 140u, "the first part's user data is 140 octets");
    {
        const uint8_t *ud = parts[0].pdu + 11;

        CHECK(ud[-1] == 160, "UDL counts the header's 7 septets: 160");
        CHECK(ud[0] == 0x05 && ud[1] == 0x00 && ud[2] == 0x03 && ud[4] == 0x02 && ud[5] == 0x01,
              "information element 0x00, concatenation, two parts, this is the first");
        CHECK(ud[6] == 0xC2, "the first character starts one fill bit in");
        /* Eight characters are UDL 15, in 14 octets: the header, seven of
         * characters, and the last bit of 'z'. */
        CHECK(parts[1].len == 11u + 14u, "the second part's user data is 14 octets");
        CHECK(parts[1].pdu[10] == 15 && parts[1].pdu[11] == 0x05 && parts[1].pdu[16] == 0x02 &&
                  parts[1].pdu[17] == 0xC2 && parts[1].pdu[parts[1].len - 1] == 0x01,
              "the second part: UDL 15, the header, 'a' one bit in, 'z' ending on a bit");
    }

    /* UCS2: 67 characters and one. */
    {
        static const char ni[] = "\xe4\xbd\xa0";
        char big[SMS_PDU_UCS2_PART * 3 + 4];

        big[0] = '\0';
        for (int i = 0; i < SMS_PDU_UCS2_PART; i++) {
            strcat(big, ni);
        }
        strcat(big, "\xe5\xa5\xbd");
        n = sms_pdu_build_submit("10086", big, parts, SMS_MAX_PARTS, &enc, err, sizeof err);
        CHECK(n == 2 && enc == SMS_PDU_ENC_UCS2, "68 Chinese characters are two UCS2 parts");
        CHECK(parts[0].len == 11u + 140u && parts[0].pdu[10] == 140,
              "UDL 140 with the 6-octet header");
        CHECK(parts[1].len == 11u + 8u && parts[1].pdu[10] == 8 &&
                  parts[1].pdu[11] == 0x05 && parts[1].pdu[12] == 0x00 && parts[1].pdu[13] == 0x03 &&
                  parts[1].pdu[15] == 0x02 && parts[1].pdu[16] == 0x02,
              "the second part's header: element 0x00, two parts, this is the second");
    }

    /* Beyond SMS_MAX_PARTS is refused, not truncated. */
    {
        char longtext[SMS_PDU_GSM7_SINGLE * SMS_MAX_PARTS + 2];

        memset(longtext, 'a', SMS_PDU_GSM7_SINGLE * SMS_MAX_PARTS + 1);
        longtext[sizeof longtext - 1] = '\0';
        n = sms_pdu_build_submit("10086", longtext, parts, SMS_MAX_PARTS, &enc, err, sizeof err);
        CHECK(n == -1 && strstr(err, "too long") != NULL, "nine parts' worth is refused");
        n = sms_pdu_build_submit("10086", longtext, parts, 1, &enc, err, sizeof err);
        CHECK(n == -1, "and so is more parts than the caller has room for");
    }
}

static void test_deliver(void)
{
    uint8_t pdu[256];
    struct sms_raw_part part;
    struct sms_msg msgs[4];
    int n;

    n = hex_of(DELIVER1, pdu, sizeof pdu);
    CHECK(n == 33, "slot 1 is 33 octets");
    CHECK(sms_pdu_parse_deliver(pdu, (size_t)n, 1, 1, &part) == 0, "slot 1 parses");
    CHECK(part.idx == 1 && strcmp(part.from, "+8613800138000") == 0, "the sender");
    CHECK(strcmp(part.time, "2026/11/29 18:49:25+32") == 0, "the service centre time stamp");
    CHECK(strcmp(part.status, "REC UNREAD") == 0, "status 1 is REC UNREAD");
    CHECK(part.has_dcs && part.dcs == 0 && !part.has_udh, "GSM 7-bit, one part");
    CHECK(strcmp(part.body, "test") == 0, "the text");
    CHECK(sms_pdu_tp_len(pdu, (size_t)n) == 24, "the TPDU length matches AT+CMGL's 24");

    n = hex_of(DELIVER2, pdu, sizeof pdu);
    CHECK(sms_pdu_parse_deliver(pdu, (size_t)n, 2, 2, &part) == 0 &&
              strcmp(part.time, "2026/11/29 20:00:47+32") == 0 && strcmp(part.status, "REC READ") == 0,
          "slot 2, and status 2 is REC READ");

    /* A UCS2 message, built here as the network would send it. */
    {
        static const uint8_t ucs2[] = { 0x00, 0x00, 0x0D, 0x91, 0x68, 0x31, 0x08, 0x10, 0x83,
                                        0x00, 0xF0, 0x00, 0x08, 0x62, 0x11, 0x92, 0x81, 0x94,
                                        0x52, 0x23, 0x04, 0x4F, 0x60, 0x59, 0x7D };

        CHECK(sms_pdu_parse_deliver(ucs2, sizeof ucs2, 3, 1, &part) == 0, "UCS2 parses");
        CHECK(strcmp(part.body, "4F60597D") == 0, "the user data is hex");
        CHECK(sms_reassemble(&part, 1, msgs, 4) == 1 && strcmp(msgs[0].text, "\xe4\xbd\xa0\xe5\xa5\xbd") == 0,
              "and reassembles to two Chinese characters");
        CHECK(strcmp(msgs[0].from, "+8613800138000") == 0, "the sender survives reassembly");
    }

    /* A status report is not a message to show. */
    {
        static const uint8_t report[] = { 0x00, 0x02, 0x01, 0x02, 0x0B, 0x91, 0x68, 0x31, 0x08,
                                          0x10, 0x83, 0x00, 0xF0, 0x00, 0x00, 0x62, 0x11, 0x92,
                                          0x81, 0x94, 0x52, 0x23, 0x62, 0x11, 0x92, 0x81, 0x94,
                                          0x52, 0x23, 0x00 };

        CHECK(sms_pdu_parse_deliver(report, sizeof report, 4, 1, &part) == 1, "a status report");
    }

    /* Malformed: cut inside the address, and a length past the buffer. */
    n = hex_of(DELIVER1, pdu, sizeof pdu);
    CHECK(sms_pdu_parse_deliver(pdu, 6, 1, 1, &part) == -1, "cut short is refused");
    pdu[0] = 200;
    CHECK(sms_pdu_parse_deliver(pdu, (size_t)n, 1, 1, &part) == -1, "a service centre past the end");
    CHECK(sms_pdu_tp_len(pdu, 0) == -1, "no PDU, no length");
}

static void test_concatenated_deliver(void)
{
    struct sms_pdu_part parts[SMS_MAX_PARTS];
    enum sms_pdu_enc enc;
    char err[128];
    struct sms_raw_part raw[SMS_MAX_PARTS];
    struct sms_msg msgs[4];
    char text[SMS_PDU_GSM7_SINGLE * 2 + 2];

    /* Two delivered parts, made from this unit's own submit: the header
     * and the fill bit have to be read back the way they were written. */
    memset(text, 'a', SMS_PDU_GSM7_SINGLE);
    text[SMS_PDU_GSM7_SINGLE] = 'z';
    text[SMS_PDU_GSM7_SINGLE + 1] = '\0';
    {
        static const uint8_t head[] = { 0x00, 0x40, 0x0D, 0x91, 0x68, 0x31, 0x08, 0x10, 0x83,
                                        0x00, 0xF0, 0x00, 0x00, 0x62, 0x11, 0x92, 0x81, 0x94,
                                        0x52, 0x23 };
        int n = sms_pdu_build_submit("10086", text, parts, SMS_MAX_PARTS, &enc, err, sizeof err);

        CHECK(n == 2, "two parts to deliver");
        for (int i = 0; i < n; i++) {
            /* The submit's user data is its UDL and everything after. */
            uint8_t pdu[300];
            size_t tail = parts[i].len - 11u;
            size_t k = sizeof head + 1 + tail;

            memcpy(pdu, head, sizeof head);
            pdu[sizeof head] = parts[i].pdu[10];
            memcpy(pdu + sizeof head + 1, parts[i].pdu + 11, tail);
            CHECK(sms_pdu_parse_deliver(pdu, k, i + 1, 1, &raw[i]) == 0, "the part parses");
            CHECK(raw[i].has_udh && raw[i].udh_total == 2 && raw[i].udh_seq == (uint8_t)(i + 1) &&
                      raw[i].udh_ref == parts[i].ref,
                  "the concatenation element is read");
            CHECK(strcmp(raw[i].time, "2026/11/29 18:49:25+32") == 0 &&
                      strcmp(raw[i].from, "+8613800138000") == 0,
                  "the sender and the time stamp");
        }
        CHECK(strlen(raw[0].body) == SMS_PDU_GSM7_PART && strcmp(raw[1].body, "aaaaaaaz") == 0,
              "153 characters, then eight");
        CHECK(sms_reassemble(raw, 2, msgs, 4) == 1, "one message from two parts");
        CHECK(strcmp(msgs[0].text, text) == 0, "and it is the text that was sent");
        CHECK(msgs[0].nindices == 2 && msgs[0].indices[0] == 1 && msgs[0].indices[1] == 2,
              "both slots are named for the delete");
    }
}

static void test_status_names(void)
{
    CHECK(strcmp(sms_pdu_status_name(1), "REC UNREAD") == 0, "1");
    CHECK(strcmp(sms_pdu_status_name(2), "REC READ") == 0, "2");
    CHECK(strcmp(sms_pdu_status_name(3), "STO SENT") == 0, "3");
    CHECK(strcmp(sms_pdu_status_name(99), "REC READ") == 0, "an unknown status reads as read");
}

static void test_concatenated_ucs2_deliver(void)
{
    /* Concatenated UCS2 DELIVER (TP-UDHI=1, DCS=0x08, UDH=05 00 03 7A 02 01, body="4F60" = U+4F60).
     * Per 3GPP TS 23.040, TP-UDL = 6 (UDH) + 2 (text) = 8 octets. */
    static const uint8_t pdu[] = {
        0x00, 0x40, 0x0D, 0x91, 0x68, 0x31, 0x08, 0x10, 0x83, 0x00, 0xF0,
        0x00, 0x08, 0x62, 0x11, 0x92, 0x81, 0x94, 0x52, 0x23,
        0x08,                         /* TP-UDL = 8 octets total (6 UDH + 2 text) */
        0x05, 0x00, 0x03, 0x7A, 0x02, 0x01, /* 6-byte UDH */
        0x4F, 0x60                    /* "你" in UCS2-BE */
    };
    struct sms_raw_part raw;

    CHECK(sms_pdu_parse_deliver(pdu, sizeof pdu, 1, 1, &raw) == 0, "concatenated UCS2 parses");
    CHECK(raw.has_udh && raw.udh_ref == 0x7A && raw.udh_total == 2 && raw.udh_seq == 1,
          "UCS2 UDH metadata parsed");
    CHECK(strcmp(raw.body, "4F60") == 0, "UCS2 payload excludes UDH bytes");
}

int main(void)
{
    test_gsm7_alphabet();
    test_submit_single();
    test_submit_concatenated();
    test_deliver();
    test_concatenated_deliver();
    test_concatenated_ucs2_deliver();
    test_status_names();
    printf("test_sms_pdu: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
