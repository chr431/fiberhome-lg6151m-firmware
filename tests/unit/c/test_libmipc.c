/* Host unit tests for libmipc.
 *
 * Original code, MIT. Every hex vector below is derived from the evidence in
 * docs/investigations/p5-modem.md (aarch64 disassembly of the vendor
 * libmipc_msg.so plus the live-verified V4 mipc_cellular client).
 *
 * Build and run on the host: tests/unit/c/run_libmipc_tests.sh
 */
#include "mipc.h"

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;
static int checks;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

static void eq_mem(const void *got, const void *want, size_t n, const char *what)
{
    checks++;
    if (memcmp(got, want, n) != 0) {
        failures++;
        printf("FAIL %s\n  got  ", what);
        for (size_t i = 0; i < n; i++) {
            printf("%02x ", ((const unsigned char *)got)[i]);
        }
        printf("\n  want ");
        for (size_t i = 0; i < n; i++) {
            printf("%02x ", ((const unsigned char *)want)[i]);
        }
        printf("\n");
    }
}

/* Vector A: cells request 0x0423, txid 1, no payload. */
static void test_encode_cells_request(void)
{
    static const unsigned char want[16] = {
        0x84, 0x19, 0x54, 0x24, 0x00, 0x00, 0x00, 0x00,
        0x10, 0x00, 0x23, 0x04, 0x01, 0x00, 0x00, 0x00,
    };
    unsigned char buf[32];

    ok(mipc_frame_encode(0x0423, 1, MIPC_TYPE_DEFAULT, NULL, 0, buf, sizeof buf) == 16,
       "cells request length 16");
    eq_mem(buf, want, sizeof want, "cells request bytes");
}

/* Vector B: get_band_info 0x044f with the 8-byte vendor query value. */
static void test_encode_band_request(void)
{
    static const unsigned char q[8] = { 0x00, 0x01, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00 };
    static const unsigned char want[24] = {
        0x84, 0x19, 0x54, 0x24, 0x00, 0x00, 0x00, 0x00,
        0x10, 0x00, 0x4f, 0x04, 0x01, 0x00, 0x08, 0x00,
        0x00, 0x01, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00,
    };
    unsigned char buf[32];

    ok(mipc_frame_encode(0x044f, 1, MIPC_TYPE_DEFAULT, q, sizeof q, buf, sizeof buf) == 24,
       "band request length 24");
    eq_mem(buf, want, sizeof want, "band request bytes");
}

static void test_header_fields(void)
{
    unsigned char buf[32];
    struct mipc_hdr h;
    struct mipc_frame f;
    static const unsigned char payload[3] = { 0x11, 0x22, 0x33 };

    memset(&h, 0, sizeof h);
    h.magic = MIPC_MAGIC;
    h.type = 0x10;
    h.msgid = 0x0424;
    h.txid = 1;
    h.len = 3;
    ok(mipc_hdr_encode(&h, buf) == 0, "hdr encode");
    ok(buf[0] == 0x84 && buf[1] == 0x19 && buf[2] == 0x54 && buf[3] == 0x24,
       "magic on the wire is 84 19 54 24");
    ok(mipc_hdr_decode(buf, sizeof buf, &h) == 0, "hdr decode");
    ok(h.magic == 0x24541984u, "magic decodes to 0x24541984");
    ok(h.msgid == 0x0424, "msgid little endian");
    ok(h.txid == 1, "txid little endian");

    ok(mipc_frame_decode(buf, 17, &f) == -4, "len=3 with one payload byte is incomplete");
    ok(mipc_frame_encode(0x0424, 1, MIPC_TYPE_DEFAULT, payload, sizeof payload, buf,
                         sizeof buf) == 19, "3-byte payload frame is 19 bytes");
    ok(mipc_frame_decode(buf, sizeof buf, &f) == 19, "decode returns consumed length");
    ok(f.payload_len == 3, "decoded payload length");
    eq_mem(f.payload, payload, sizeof payload, "decoded payload bytes");
}

static void test_frame_errors(void)
{
    unsigned char buf[32];
    struct mipc_frame f;
    static const unsigned char bogus[16] = { 0 };

    ok(mipc_frame_encode(0x0423, 1, MIPC_TYPE_DEFAULT, NULL, 0, buf, sizeof buf) == 16,
       "encode for error tests");
    buf[0] = 0xff;
    ok(mipc_frame_decode(buf, sizeof buf, &f) == -2, "bad magic rejected");
    ok(mipc_frame_encode(0x0423, 1, MIPC_TYPE_DEFAULT, NULL, 0, buf, sizeof buf) == 16,
       "re-encode");
    ok(mipc_frame_decode(buf, 8, &f) == -4, "short buffer is incomplete");
    ok(mipc_frame_decode(bogus, 0, &f) == -4, "zero length is incomplete");
    ok(mipc_frame_encode(0x0423, 1, MIPC_TYPE_DEFAULT, bogus, MIPC_MAX_PAYLOAD + 1, buf,
                         sizeof buf) == -1, "oversized payload rejected");
    ok(mipc_frame_encode(0x0423, 1, MIPC_TYPE_DEFAULT, NULL, 0, buf, 8) == -1,
       "undersized output rejected");
}

static void test_msgid_rules(void)
{
    ok(mipc_rsp_msgid(0x0423) == 0x0424, "cells response msgid");
    ok(mipc_rsp_msgid(0x044f) == 0x0450, "band response msgid");
    ok(mipc_rsp_msgid(0xffff) == 0, "response msgid wraps");
    ok(mipc_default_txid(0x0409) == 0, "sync msgid uses txid 0");
    ok(mipc_default_txid(0x4409) == MIPC_TXID_ASYNC, "async bit forces txid 0xffff");
}

static void test_tlv(void)
{
    unsigned char buf[64];
    size_t off = 0;
    size_t next = 0;
    const unsigned char *val = NULL;
    size_t len = 0;
    static const unsigned char want_one[8] = { 0x00, 0x01, 0x01, 0x00, 0x03, 0x00, 0x00, 0x00 };
    static const unsigned char eight[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    ok(mipc_tlv_size(0) == 8, "empty TLV occupies 8 bytes");
    ok(mipc_tlv_size(1) == 8, "1-byte TLV occupies 8 bytes");
    ok(mipc_tlv_size(4) == 8, "4-byte TLV occupies 8 bytes");
    ok(mipc_tlv_size(5) == 16, "5-byte TLV rounds to 16 bytes");
    ok(mipc_tlv_size(8) == 16, "8-byte TLV occupies 16 bytes");

    {
        unsigned char one = 3;
        ok(mipc_tlv_put(buf, sizeof buf, 0, 0x0100, &one, 1, &off) == 0, "put endc TLV");
        ok(off == 8, "endc TLV advances 8 bytes");
        eq_mem(buf, want_one, sizeof want_one, "endc TLV bytes");
    }
    ok(mipc_tlv_put(buf, sizeof buf, off, 0x0109, eight, sizeof eight, &next) == 0,
       "put 8-byte TLV");
    ok(next == off + 16, "8-byte TLV advances 16 bytes");
    ok(mipc_tlv_get(buf, next, 0x0109, &val, &len) == 0, "get 8-byte TLV");
    ok(len == 8, "8-byte TLV length");
    eq_mem(val, eight, sizeof eight, "8-byte TLV value");
    ok(mipc_tlv_get(buf, next, 0x0100, &val, &len) == 0, "get first TLV after second");
    ok(len == 1 && val[0] == 3, "first TLV value");
    ok(mipc_tlv_get(buf, next, 0x0101, &val, &len) == -1, "missing tag reports -1");
}

/* A TLV's identity is its low 15 bits (libmipc_msg.so keys its table on
 * tag & 0x7fff): MD1 sends an address block as 0x0105 and the vendor netagent
 * asks for 0x8105. Looking by the full 16 bits found nothing. */
static void test_tlv_key(void)
{
    unsigned char buf[64];
    size_t off = 0;
    const unsigned char *val = NULL;
    size_t len = 0;
    static const unsigned char blk[12] = { 0, 0, 0, 0, 10, 48, 73, 101, 10, 48, 73, 102 };

    ok(mipc_tlv_key(0x8105) == 0x0105 && mipc_tlv_key(0x0105) == 0x0105, "key strips bit 15");
    ok(mipc_tlv_put(buf, sizeof buf, 0, 0x0105, blk, sizeof blk, &off) == 0, "put block as sent");
    ok(mipc_tlv_get(buf, off, 0x8105, &val, &len) == 0 && len == 12 && val[7] == 101,
       "asked for by the 0x8105 spelling, found");
    ok(mipc_tlv_get(buf, off, 0x0105, &val, &len) == 0 && val[7] == 101, "found by its own tag");
    ok(mipc_tlv_get(buf, off, 0x0106, &val, &len) == -1, "a different key is absent");
    off = 0;
    ok(mipc_tlv_put(buf, sizeof buf, 0, 0x8100, "OK", 2, &off) == 0, "put string as sent");
    ok(mipc_tlv_get(buf, off, 0x0100, &val, &len) == 0 && len == 2 && val[1] == 'K',
       "found by the 0x0100 spelling");
}

static void test_tlv_result(void)
{
    unsigned char buf[16];
    size_t off = 0;
    unsigned char rc0[4] = { 0, 0, 0, 0 };
    unsigned char rc7[4] = { 7, 0, 0, 0 };
    uint32_t rc = 0xdeadbeefu;

    ok(mipc_tlv_put(buf, sizeof buf, 0, 0x0000, rc0, 4, &off) == 0, "put result TLV 0");
    ok(mipc_tlv_result(buf, off, &rc) == 0, "read result TLV");
    ok(rc == 0, "result TLV value 0");
    off = 0;
    ok(mipc_tlv_put(buf, sizeof buf, 0, 0x0000, rc7, 4, &off) == 0, "put result TLV 7");
    ok(mipc_tlv_result(buf, off, &rc) == 0 && rc == 7, "result TLV value 7");
    ok(mipc_tlv_result(buf, 0, &rc) == -1, "absent result TLV reports -1");
}

static void test_rx_reassembly(void)
{
    struct mipc_rx rx;
    struct mipc_frame f;
    unsigned char frame[32];
    static const unsigned char payload[3] = { 0xde, 0xad, 0x01 };
    int n;

    mipc_rx_reset(&rx);
    n = mipc_frame_encode(0x0424, 1, MIPC_TYPE_DEFAULT, payload, sizeof payload, frame,
                          sizeof frame);
    ok(n == 19, "reassembly frame encoded");
    ok(mipc_rx_feed(&rx, frame, 7) == 0, "feed partial frame");
    ok(mipc_rx_next(&rx, &f) == 0, "incomplete frame yields 0");
    ok(mipc_rx_feed(&rx, frame + 7, 5) == 0, "feed more");
    ok(mipc_rx_next(&rx, &f) == 0, "still incomplete");
    ok(mipc_rx_feed(&rx, frame + 12, (size_t)n - 12) == 0, "feed rest");
    ok(mipc_rx_next(&rx, &f) == 1, "complete frame pops");
    ok(f.hdr.msgid == 0x0424 && f.payload_len == 3, "popped frame header");
    eq_mem(f.payload, payload, 3, "popped frame payload");
    ok(mipc_rx_next(&rx, &f) == 0, "buffer drained");
    ok(mipc_rx_feed(&rx, frame, (size_t)n) == 0, "feed two frames back to back");
    ok(mipc_rx_feed(&rx, frame, (size_t)n) == 0, "second frame");
    ok(mipc_rx_next(&rx, &f) == 1, "first of two pops");
    ok(mipc_rx_next(&rx, &f) == 1, "second of two pops");
}

static void test_rx_resync(void)
{
    struct mipc_rx rx;
    struct mipc_frame f;
    unsigned char junk[5] = { 0x00, 0x01, 0x02, 0x03, 0x04 };
    unsigned char frame[16];

    mipc_rx_reset(&rx);
    ok(mipc_frame_encode(0x0423, 1, MIPC_TYPE_DEFAULT, NULL, 0, frame, sizeof frame) == 16,
       "resync frame encoded");
    ok(mipc_rx_feed(&rx, junk, sizeof junk) == 0, "feed junk");
    ok(mipc_rx_feed(&rx, frame, sizeof frame) == 0, "feed frame after junk");
    ok(mipc_rx_next(&rx, &f) == 1, "frame found after junk");
    ok(f.hdr.msgid == 0x0423, "resynced frame msgid");
    ok(rx.dropped == sizeof junk, "junk bytes counted as dropped");
}

static void test_port_registry(void)
{
    const struct mipc_port *p;
    char dev[32];

    ok(mipc_port_count() == 21, "21 registry names recovered");
    ok(mipc_port_at(0) != NULL && strcmp(mipc_port_at(0)->name, "system") == 0,
       "registry entry 0 is system");
    ok(mipc_port_at(20) != NULL && strcmp(mipc_port_at(20)->name, "sub_monitor") == 0,
       "registry entry 20 is sub_monitor");
    ok(mipc_port_at(21) == NULL, "registry entry past the end is NULL");
    p = mipc_port_by_name("mipc_wan_cli");
    ok(p != NULL && p->index == 6, "mipc_wan_cli maps to port 6");
    p = mipc_port_by_name("telephony");
    ok(p != NULL && p->index == 10, "telephony maps to port 10");
    p = mipc_port_by_name("no_such_client");
    ok(p == NULL, "unknown client is not registered");
    p = mipc_port_by_index(9);
    ok(p != NULL && strcmp(p->name, "ipfilter") == 0, "port 9 first name");
    ok(mipc_port_devname(14, dev, sizeof dev) == 0 && strcmp(dev, "/dev/ttyCMIPC14") == 0,
       "port 14 device name");
    ok(mipc_port_devname(15, dev, sizeof dev) == -1, "port 15 rejected");
    ok(mipc_port_devname(0, dev, sizeof dev) == 0 && strcmp(dev, "/dev/ttyCMIPC0") == 0,
       "fallback port 0 device name");
}

static void test_port_holders(void)
{
    struct mipc_holder holders[8];
    size_t count = 12345;
    int rc = mipc_port_holders(holders, 8, &count);

    /* On a host without CMIPC nodes there are no holders; on a host without
     * /proc the call reports -1. Both are acceptable, a crash is not. */
    ok(rc >= -1, "port holder scan returns a defined result");
    if (rc >= 0) {
        ok(count == (size_t)rc || count <= 8, "holder count bounded by the array");
        ok(count <= 8, "holder count never exceeds max");
    }
}

static void test_ccci_parse(void)
{
    int state = -1;

    ok(mipc_ccci_parse_state("md1:4", "md1", &state) == 0 && state == 4, "md1:4 parsed");
    ok(mipc_ccci_parse_state("md1:4\n", "md1", &state) == 0 && state == 4, "newline tolerated");
    ok(mipc_ccci_parse_state("md1:5", "md1", &state) == 0 && state == 5, "md1:5 parsed");
    ok(mipc_ccci_parse_state("md1:5 md3:4", "md3", &state) == 0 && state == 4, "md3 parsed");
    ok(mipc_ccci_parse_state("md1:5", "md3", &state) == -1, "absent md reports -1");
    ok(mipc_ccci_parse_state("garbage", "md1", &state) == -1, "garbage reports -1");
    ok(mipc_ccci_parse_state("md1:", "md1", &state) == -1, "empty state reports -1");
}

static void test_ind_cmd_sub(void)
{
    uint8_t pay[8];
    size_t plen = 0;
    struct mipc_frame f;
    int sv[2];

    ok(mipc_sub_payload(0x4302u, pay, &plen) == 0 && plen == 8, "sub payload 8B");
    ok(pay[0] == 0x00 && pay[1] == 0x01 && pay[2] == 0x02 && pay[3] == 0x00 &&
       pay[4] == 0x02 && pay[5] == 0x43, "sub payload TLV 0x0100 LE 0x4302");

    memset(&f, 0, sizeof f);
    f.hdr.msgid = 0x4302u;
    ok(mipc_frame_is_ind(&f) == 1 && mipc_frame_is_cmd(&f) == 0, "0x4302 is IND");
    f.hdr.msgid = 0x8303u;
    ok(mipc_frame_is_cmd(&f) == 1 && mipc_frame_is_ind(&f) == 0, "0x8303 is CMD");
    f.hdr.msgid = 0x0308u;
    ok(mipc_frame_is_cmd(&f) == 0 && mipc_frame_is_ind(&f) == 0, "0x0308 is RSP");

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        struct mipc_chan c;
        uint8_t wire[64];
        uint8_t rsp_wire[64];
        struct mipc_frame got;
        uint32_t zero = 0;
        uint8_t ok_pay[8];
        size_t ok_len = 0;
        int n;

        memset(&c, 0, sizeof c);
        c.fd = sv[0];
        c.next_txid = 7;

        ok(mipc_tlv_put(ok_pay, sizeof ok_pay, 0, 0x0000u, &zero, 4, &ok_len) == 0,
           "build ok result TLV");
        n = mipc_frame_encode(0x0308u, 7, MIPC_TYPE_DEFAULT, ok_pay, ok_len,
                              rsp_wire, sizeof rsp_wire);
        ok(n > 0 && write(sv[1], rsp_wire, (size_t)n) == n, "write mock 0x0308");
        ok(mipc_chan_register_ind(&c, MIPC_TYPE_DEFAULT, 0x4302u, 500) == 0,
           "register_ind 0x4302 succeeds");
        n = (int)read(sv[1], wire, sizeof wire);
        ok(n == 24 && mipc_frame_decode(wire, (size_t)n, &got) == 24 &&
           got.hdr.msgid == MIPC_MSGID_REG_IND_REQ &&
           got.hdr.type == MIPC_TYPE_DEFAULT && got.hdr.txid == 7,
           "register_ind sent exact 0x0307 frame");

        n = mipc_frame_encode(0x030cu, 8, MIPC_TYPE_SYS, ok_pay, ok_len,
                              rsp_wire, sizeof rsp_wire);
        ok(n > 0 && write(sv[1], rsp_wire, (size_t)n) == n, "write mock 0x030c");
        ok(mipc_chan_register_cmd(&c, 0x8303u, 500) == 0,
           "register_cmd 0x8303 succeeds");
        n = (int)read(sv[1], wire, sizeof wire);
        ok(n == 24 && mipc_frame_decode(wire, (size_t)n, &got) == 24 &&
           got.hdr.msgid == MIPC_MSGID_REG_CMD_REQ &&
           got.hdr.type == MIPC_TYPE_SYS && got.hdr.txid == 8,
           "register_cmd sent exact 0x030b type=0xff frame");

        {
            struct mipc_hdr req_hdr;
            memset(&req_hdr, 0, sizeof req_hdr);
            req_hdr.msgid = 0x8303u;
            req_hdr.txid = 42;
            req_hdr.type = MIPC_TYPE_SYS;
            ok(mipc_chan_send_rsp(&c, &req_hdr, ok_pay, ok_len) == 0, "send_rsp ok");
            n = (int)read(sv[1], wire, sizeof wire);
            ok(n == 24 && mipc_frame_decode(wire, (size_t)n, &got) == 24 &&
               got.hdr.msgid == 0x8304u && got.hdr.txid == 42 &&
               got.hdr.type == MIPC_TYPE_SYS,
               "send_rsp replied 0x8304 with matching txid and type");
        }
        close(sv[0]);
        close(sv[1]);
    }
}

int main(void)
{
    test_encode_cells_request();
    test_encode_band_request();
    test_header_fields();
    test_frame_errors();
    test_msgid_rules();
    test_tlv();
    test_tlv_key();
    test_tlv_result();
    test_rx_reassembly();
    test_rx_resync();
    test_port_registry();
    test_port_holders();
    test_ccci_parse();
    test_ind_cmd_sub();

    printf("libmipc host tests: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
