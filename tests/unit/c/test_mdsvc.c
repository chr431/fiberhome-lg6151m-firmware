/* Host unit tests for src/lg6151m-modemd/mdsvc.c. Original code, MIT.
 *
 * The vectors are frames captured on the box on 2026-11-30
 * (_local/evidence/2026-11-30-sms-ims/exp4-ims-cfg-csms.log and
 * exp6-0607-cmgl-raw.log), and the IMS decision is walked through the
 * sessions the box has shown: a cold start with IMS off, a modem already
 * on, a refused write, one that is not registering, a lost registration. */
#define _POSIX_C_SOURCE 200809L

#include "mdsvc.h"
#include "mipc.h"
#include "sms_pdu.h"
#include "lg_util.h"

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

static int same_hex(const uint8_t *got, int n, const char *want)
{
    uint8_t w[600];
    int wn = hex_of(want, w, sizeof w);

    return n >= 0 && wn == n && memcmp(got, w, (size_t)n) == 0;
}

static const uint8_t CFG_OFF[6] = { 0, 0, 0, 0, 0, 0 };

static void test_ims_codecs(void)
{
    uint8_t out[64];
    uint8_t pay[600];
    uint8_t cfg[6];
    int state = -1;
    int n;

    /* exp4 step B: "REQ> 0x0a00 ... payload 24 bytes". */
    n = mdsvc_ims_set_config_payload(mdsvc_ims_config_want, out, sizeof out);
    CHECK(n == 24 && same_hex(out, n, "000104000000000002010600010000000101000000000000"),
          "the IMS configuration request is the frame that registered");
    n = mdsvc_ims_query_payload(out, sizeof out);
    CHECK(n == 8 && same_hex(out, n, "0001040000000000"), "the query payload is TLV 0x0100 = 0");

    /* exp4: 0x0A03 before and after the write. */
    n = hex_of("000004000000000000010600000000000000000000000000", pay, sizeof pay);
    CHECK(mdsvc_ims_config_parse(pay, (size_t)n, cfg) == 0 && memcmp(cfg, CFG_OFF, 6) == 0 &&
              !mdsvc_ims_config_is_want(cfg),
          "the modem's answer at start reads as all zeros, IMS off");
    n = hex_of("000004000100000000010600010000000101000000000000", pay, sizeof pay);
    CHECK(mdsvc_ims_config_parse(pay, (size_t)n, cfg) == 0 && mdsvc_ims_config_is_want(cfg),
          "and after the write as the configuration that registers");
    CHECK(mdsvc_ims_config_parse(pay, 10, cfg) == -1, "a frame without the TLV is refused");

    /* IND 0x4A01 at 5.901 s: registered. */
    n = hex_of("000101000000000001010100010000000201040005000000", pay, sizeof pay);
    CHECK(mdsvc_ims_state_parse(pay, (size_t)n, &state) == 0 && state == 1, "0x4A01 carries 1");
    /* 0x0A05 at step A, its first TLVs: TLV 0x0101 = 0. */
    n = hex_of("060104000000000000000400000000000101010000000000", pay, sizeof pay);
    CHECK(mdsvc_ims_state_parse(pay, (size_t)n, &state) == 0 && state == 0, "0x0A05 carries 0");
    CHECK(mdsvc_ims_state_parse(pay, 16, &state) == -1, "no state TLV is -1");

    CHECK(mdsvc_csms_service("+CSMS: 1, 1, 1, 1\r\nOK\r\n") == 1, "+CSMS: 1 reads 1");
    CHECK(mdsvc_csms_service("+CSMS: 0, 1, 1, 1") == 0, "+CSMS: 0 reads 0");
    CHECK(mdsvc_csms_service("+CSMS: 1, 1, 1") == 1, "the set command's answer reads 1");
    CHECK(mdsvc_csms_service("ERROR") == -1 && mdsvc_csms_service(NULL) == -1, "no +CSMS is -1");
}

/* The final result code of an AT answer, judged over its length: the forms
 * the box sent on 2026-11-30 (sms_exp's trace), each with the time the old
 * rule left on the clock. */
static void test_at_final(void)
{
    static const char bare[] = "OK\r\n\0"; /* AT+CMGF=0, AT+CGSMS=2, AT+CSMP, AT+CSCS */
    static const char csms_set[] = "+CSMS: 1, 1, 1\r\n\r\nOK\r\n\0";
    static const char cmgs[] = "+CMGS: 43\r\nOK\r\n\0";
    static const char prompt[] = "\r\n> \0";
    static const char refused[] = "+CMS ERROR: 513\r\n\0";
    static const char no_ok[] = "+CSMS: 0, 1, 1, 1\r\n\0";
    static const char broken[] = "XBROKEN\r\n\0";
    int ok = -1;

    CHECK(lg_at_final(bare, sizeof bare - 1, &ok) == 1 && ok == 1,
          "a bare answer is whole: OK, its CRs and its NUL");
    CHECK(lg_at_final("OK", 2, &ok) == 1 && ok == 1, "OK alone");
    CHECK(lg_at_final("OK\r", 3, &ok) == 1 && ok == 1, "OK and a CR, the NUL not yet read");
    CHECK(lg_at_final(csms_set, sizeof csms_set - 1, &ok) == 1 && ok == 1, "lines, then OK");
    CHECK(lg_at_final(cmgs, sizeof cmgs - 1, &ok) == 1 && ok == 1, "+CMGS, then OK");
    CHECK(lg_at_final(prompt, sizeof prompt - 1, &ok) == 0, "a prompt is not a final code");
    CHECK(lg_at_final(refused, sizeof refused - 1, &ok) == 1 && ok == 0, "an error is final");
    CHECK(lg_at_final("ERROR\0", 6, &ok) == 1 && ok == 0, "a bare ERROR is final");
    CHECK(lg_at_final(no_ok, sizeof no_ok - 1, &ok) == 0, "a value without a code is not whole");
    CHECK(lg_at_final(broken, sizeof broken - 1, &ok) == 0, "OK inside a word is no code");
    {
        static const char then_more[] = "\r\nOK\r\n+CREG: 1\r\n";

        CHECK(lg_at_final(then_more, sizeof then_more - 1, &ok) == 1 && ok == 1,
              "a code in the middle still ends the answer");
    }
    CHECK(lg_at_final(NULL, 4, &ok) == 0 && lg_at_final("OK", 2, NULL) == 0, "nothing to judge");
}

static void test_clock_codec(void)
{
    uint8_t out[64];
    int n;

    /* exp3: the 48-byte form, "26/11/30 06:30:36" as six u32. */
    n = mdsvc_time_set_payload(2026, 11, 30, 6, 30, 36, out, sizeof out);
    CHECK(n == 48, "six u32 TLVs are 48 bytes");
    CHECK(same_hex(out, n, "00010400ea070000010104000b000000020104001e0000000301040006000000"
                           "040104001e0000000501040024000000"),
          "year, month, day, hour, minute, second in TLVs 0x0100..0x0105");
    CHECK(mdsvc_time_set_payload(-1, 1, 1, 0, 0, 0, out, sizeof out) == -1, "a negative field");
    CHECK(mdsvc_time_set_payload(2026, 11, 30, 6, 30, 36, out, 40) == -1, "no room");
}

static void test_sms_codecs(void)
{
    uint8_t out[400];
    uint8_t rsp[600];
    struct mdsvc_sms_record rec;
    uint32_t result = 9;
    int count = -1;
    unsigned index = 99;
    int n;

    /* Read: exp5 "REQ> 0x0607 ... payload 24 bytes" for slot 1. */
    n = mdsvc_sms_read_payload(1, out, sizeof out);
    CHECK(n == 24 && same_hex(out, n, "000101000000000001010100050000000201020001000000"),
          "mode 0, select 5, index 1");
    CHECK(mdsvc_sms_read_payload(70000, out, sizeof out) == -1, "an index past u16");

    /* The answer for slot 1 (exp6): result 0, count 1, the 264-byte record. */
    {
        static const char head[] = "0000040000000000030102000100000004010801";
        char hex[1024];

        snprintf(hex, sizeof hex, "%s0100%02x01fe000000%s", head, 24,
                 "0891689102020005F0200D91683108108300f000006211928194522304F4F29C0E");
        /* pad the record to 264 bytes */
        {
            size_t have = strlen(hex) / 2;
            size_t want = 8 + 8 + 4 + 264;

            while (have < want) {
                strcat(hex, "00");
                have++;
            }
            n = hex_of(hex, rsp, sizeof rsp);
            CHECK(n == (int)want, "the answer is 284 bytes");
        }
        CHECK(mdsvc_sms_read_parse(rsp, (size_t)n, &result, &count, &rec) == 0 && result == 0 &&
                  count == 1 && rec.index == 1 && rec.tp_len == 24 && rec.status == 1,
              "slot 1, TPDU 24 octets, unread");
        CHECK(rec.pdu_len == 33 && rec.pdu[0] == 8, "the PDU is the centre's 9 octets and the TPDU");
        {
            struct sms_raw_part rp;

            CHECK(sms_pdu_parse_deliver(rec.pdu, rec.pdu_len, rec.index, rec.status, &rp) == 0 &&
                      strcmp(rp.body, "test") == 0 && strcmp(rp.from, "+8613800138000") == 0,
                  "the record's PDU is the message AT+CMGL showed");
        }
    }

    /* An empty slot and a refused index (exp5): result and count, no record. */
    n = hex_of("000004000000000003010200000000", rsp, sizeof rsp);
    CHECK(mdsvc_sms_read_parse(rsp, (size_t)n, &result, &count, &rec) == 0 && result == 0 &&
              count == 0 && rec.pdu_len == 0 && rec.index == -1,
          "slot 0 is empty");
    n = hex_of("000004001e00000003010200000000", rsp, sizeof rsp);
    CHECK(mdsvc_sms_read_parse(rsp, (size_t)n, &result, &count, NULL) == 0 && result == 0x1e,
          "slot 3 answers 0x1e, and no record is asked for");

    /* Delete: ql_ril_service@0041d9b0: TLV 0x0100 = 5, 0x0101 = the index. */
    n = mdsvc_sms_delete_payload(7, out, sizeof out);
    CHECK(n == 16 && same_hex(out, n, "00010100050000000101020007000000"), "flag 5, index 7");

    /* IND 0x4603: cri_core_mipc_sms_store_sta_ind_cb. */
    n = hex_of("00010400010000000101020005000000", rsp, sizeof rsp);
    CHECK(mdsvc_sms_store_ind_parse(rsp, (size_t)n, &result, &index) == 0 && result == 1 &&
              index == 5,
          "store flag 1, message 5");
    CHECK(mdsvc_sms_store_ind_parse(rsp, 8, &result, &index) == -1, "no index is malformed");
}

static void test_ims_cold_start(void)
{
    struct mdsvc_ims m;
    int a;

    /* The box at boot: IMS off (0x0A02 all zeros), not registered. */
    mdsvc_ims_init(&m, 1000);
    CHECK(m.reg == -1 && m.csms == -1, "nothing known at start");
    a = mdsvc_ims_next(&m, 1500);
    CHECK(a == MDSVC_IMS_QUERY_STATE, "the first thing is the registration state");
    CHECK(mdsvc_ims_state_result(&m, 1600, 0) == 1, "the first reading is a change");
    CHECK(mdsvc_ims_next(&m, 1600) == MDSVC_IMS_QUERY_CONFIG, "then the configuration");
    mdsvc_ims_config_result(&m, 1700, CFG_OFF);
    CHECK(!m.cfg_ok, "all zeros is not the wanted configuration");
    CHECK(mdsvc_ims_next(&m, 1700) == MDSVC_IMS_WRITE_CONFIG, "so it is written");
    mdsvc_ims_config_written(&m, 1800);
    CHECK(m.cfg_writes == 1 && !m.cfg_known, "and read back before it is trusted");
    CHECK(mdsvc_ims_next(&m, 1800) == MDSVC_IMS_QUERY_CONFIG, "the read-back");
    mdsvc_ims_config_result(&m, 1900, mdsvc_ims_config_want);
    CHECK(m.cfg_ok, "the modem kept it");
    CHECK(mdsvc_ims_next(&m, 1900) == MDSVC_IMS_NOTHING, "then it waits for the registration");
    /* exp4: IND 0x4A01 registered 5.9 s after the write. */
    CHECK(mdsvc_ims_state_result(&m, 7700, 1) == 1, "the indication is a change");
    CHECK(mdsvc_ims_next(&m, 7700) == MDSVC_IMS_ENSURE_CSMS, "and the SMS domain follows at once");
    mdsvc_ims_csms_result(&m, 7800, 1);
    CHECK(m.csms == 1, "SMS over IMS selected");
    CHECK(mdsvc_ims_next(&m, 7800) == MDSVC_IMS_NOTHING, "and nothing more now");
    CHECK(mdsvc_ims_next(&m, 22699) == MDSVC_IMS_NOTHING, "a reading holds 15 s");
    CHECK(mdsvc_ims_next(&m, 22700) == MDSVC_IMS_QUERY_STATE, "then the state is read again");
    CHECK(mdsvc_ims_state_result(&m, 22710, 1) == 0, "an unchanged reading is not a change");
    CHECK(mdsvc_ims_next(&m, 22710) == MDSVC_IMS_NOTHING, "registered, domain set: nothing");
    CHECK(mdsvc_ims_next(&m, 67799) == MDSVC_IMS_QUERY_STATE, "the state, as every 15 s");
    (void)mdsvc_ims_state_result(&m, 67800, 1);
    CHECK(mdsvc_ims_next(&m, 67800) == MDSVC_IMS_ENSURE_CSMS, "the domain is re-read after 60 s");
    mdsvc_ims_csms_result(&m, 67810, 1);
    CHECK(mdsvc_ims_next(&m, 67810) == MDSVC_IMS_NOTHING, "and then nothing");
}

static void test_ims_already_on(void)
{
    struct mdsvc_ims m;

    /* The state the box was left in on 2026-11-30: registered, CSMS 1. */
    mdsvc_ims_init(&m, 0);
    CHECK(mdsvc_ims_next(&m, 0) == MDSVC_IMS_QUERY_STATE, "state first");
    (void)mdsvc_ims_state_result(&m, 10, 1);
    CHECK(mdsvc_ims_next(&m, 10) == MDSVC_IMS_ENSURE_CSMS, "registered: the domain");
    mdsvc_ims_csms_result(&m, 20, 1);
    CHECK(mdsvc_ims_next(&m, 20) == MDSVC_IMS_NOTHING, "then nothing: no write, no CSMS set");
    CHECK(m.cfg_writes == 0, "a modem already registering is not written to");
    /* CSMS on another service: corrected, but not asked again at once. */
    mdsvc_ims_csms_result(&m, 60020, 0);
    CHECK(m.csms == 0, "another service is remembered");
    CHECK(mdsvc_ims_next(&m, 70000) == MDSVC_IMS_QUERY_STATE, "the state is still read");
    (void)mdsvc_ims_state_result(&m, 70010, 1);
    CHECK(mdsvc_ims_next(&m, 70010) == MDSVC_IMS_NOTHING, "10 s must pass first");
    CHECK(mdsvc_ims_next(&m, 70021) == MDSVC_IMS_ENSURE_CSMS, "and then it is selected");
}

static void test_ims_failures(void)
{
    struct mdsvc_ims m;

    /* A write without an answer: the configuration is read again after
     * 30 s, and written then; not before. */
    mdsvc_ims_init(&m, 0);
    (void)mdsvc_ims_state_result(&m, 10, 0);
    mdsvc_ims_config_result(&m, 20, CFG_OFF);
    CHECK(mdsvc_ims_next(&m, 20) == MDSVC_IMS_WRITE_CONFIG, "a write is due");
    mdsvc_ims_failed(&m, 100, MDSVC_IMS_WRITE_CONFIG);
    CHECK(mdsvc_ims_next(&m, 30100) == MDSVC_IMS_QUERY_STATE, "30 s later the state is read");
    (void)mdsvc_ims_state_result(&m, 30100, 0);
    CHECK(mdsvc_ims_next(&m, 30100) == MDSVC_IMS_QUERY_CONFIG, "and the configuration again");
    mdsvc_ims_config_result(&m, 30110, CFG_OFF);
    CHECK(mdsvc_ims_next(&m, 30110) == MDSVC_IMS_WRITE_CONFIG, "still off: written again");

    /* The same, 29 s on: the read is not even asked. */
    mdsvc_ims_init(&m, 0);
    (void)mdsvc_ims_state_result(&m, 10, 0);
    mdsvc_ims_config_result(&m, 20, CFG_OFF);
    mdsvc_ims_failed(&m, 20, MDSVC_IMS_WRITE_CONFIG);
    (void)mdsvc_ims_state_result(&m, 29100, 0);
    CHECK(mdsvc_ims_next(&m, 29100) == MDSVC_IMS_NOTHING, "29 s later is too early");

    /* A read without an answer: 3 s. */
    mdsvc_ims_init(&m, 0);
    CHECK(mdsvc_ims_next(&m, 0) == MDSVC_IMS_QUERY_STATE, "the first read");
    mdsvc_ims_failed(&m, 10, MDSVC_IMS_QUERY_STATE);
    CHECK(mdsvc_ims_next(&m, 3009) == MDSVC_IMS_NOTHING, "not before 3 s");
    CHECK(mdsvc_ims_next(&m, 3010) == MDSVC_IMS_QUERY_STATE, "the state read is retried in 3 s");

    /* Configured and still not registering: written again at 3 minutes. */
    mdsvc_ims_init(&m, 0);
    (void)mdsvc_ims_state_result(&m, 10, 0);
    mdsvc_ims_config_result(&m, 20, mdsvc_ims_config_want);
    m.config_ms = 20;
    CHECK(mdsvc_ims_next(&m, 60000) == MDSVC_IMS_QUERY_STATE, "the state is read while waiting");
    (void)mdsvc_ims_state_result(&m, 60100, 0);
    CHECK(mdsvc_ims_next(&m, 60100) == MDSVC_IMS_QUERY_CONFIG, "the configuration is re-read after 30 s");
    mdsvc_ims_config_result(&m, 60200, mdsvc_ims_config_want);
    m.config_ms = 20;
    CHECK(mdsvc_ims_next(&m, 180019) == MDSVC_IMS_QUERY_STATE, "the state, as every 5 s");
    (void)mdsvc_ims_state_result(&m, 180019, 0);
    (void)mdsvc_ims_next(&m, 180019); /* the configuration re-read */
    mdsvc_ims_config_result(&m, 180019, mdsvc_ims_config_want);
    m.config_ms = 20;
    CHECK(mdsvc_ims_next(&m, 180019) == MDSVC_IMS_NOTHING, "not written one millisecond early");
    (void)mdsvc_ims_state_result(&m, 180020, 0);
    CHECK(mdsvc_ims_next(&m, 180020) == MDSVC_IMS_WRITE_CONFIG, "written at 3 minutes");

    /* A lost registration (a modem start): the configuration is read
     * again and, if the start lost it, written. */
    mdsvc_ims_init(&m, 0);
    (void)mdsvc_ims_state_result(&m, 10, 1);
    mdsvc_ims_csms_result(&m, 20, 1);
    (void)mdsvc_ims_next(&m, 20000);
    CHECK(mdsvc_ims_state_result(&m, 20010, 0) == 1, "the loss is a change");
    CHECK(mdsvc_ims_next(&m, 20010) == MDSVC_IMS_QUERY_CONFIG, "re-read at once: 30 s have passed");
    mdsvc_ims_config_result(&m, 20020, CFG_OFF);
    CHECK(mdsvc_ims_next(&m, 20020) == MDSVC_IMS_WRITE_CONFIG, "and written");
}

static void test_sms_read_short_tlv(void)
{
    uint8_t pay[64];
    uint8_t rec8[8] = { 1, 0, 0, 1, 0, 0, 0, 0 };
    size_t off = 0;
    uint32_t result = 1;
    int count = -1;
    struct mdsvc_sms_record rec;

    CHECK(mipc_tlv_put(pay, sizeof pay, 0, 0x8104u, rec8, sizeof rec8, &off) == 0, "short 8-byte record TLV");
    CHECK(mdsvc_sms_read_parse(pay, off, &result, &count, &rec) == 0, "short record parses safely");
    CHECK(rec.index == -1 && rec.pdu_len == 0, "8-byte 0x8104 TLV does not read past end");
}

int main(void)
{
    test_ims_codecs();
    test_clock_codec();
    test_at_final();
    test_sms_codecs();
    test_sms_read_short_tlv();
    test_ims_cold_start();
    test_ims_already_on();
    test_ims_failures();
    printf("test_mdsvc: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
