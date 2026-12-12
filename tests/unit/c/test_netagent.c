/* Host unit tests for src/lg6151m-modemd/netagent.c (ADR-0047). Original code, MIT.
 *
 * The frames are shaped as MD1 sends them (tags with bit 15 clear, the
 * address blocks behind a 4-byte head), which is what the vendor netagent
 * asks for by the 0x810x spelling: the TLV key is the low 15 bits. */
#define _POSIX_C_SOURCE 200809L

#include "mipc.h"
#include "netagent.h"

#include <stdio.h>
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

static size_t put_u32(uint8_t *pay, size_t off, uint16_t tag, uint32_t v)
{
    (void)mipc_tlv_put(pay, 256, off, tag, &v, 4, &off);
    return off;
}

static size_t put_u8(uint8_t *pay, size_t off, uint16_t tag, uint8_t v)
{
    (void)mipc_tlv_put(pay, 256, off, tag, &v, 1, &off);
    return off;
}

/* A captured frame, as the evidence log prints it. */
static size_t hex_load(uint8_t *out, size_t max, const char *hex)
{
    size_t n = 0;

    while (hex[2 * n] != '\0' && hex[2 * n + 1] != '\0' && n < max) {
        unsigned v = 0;

        if (sscanf(hex + 2 * n, "%2x", &v) != 1) {
            break;
        }
        out[n++] = (uint8_t)v;
    }
    return n;
}

/* An IMS-style IFUP: the v6 block MD1 sends for ccmni3 (24 B, address at +4). */
static void test_eif_ifup_v6(void)
{
    uint8_t pay[256];
    size_t off = 0;
    struct netagent_eif_ev out;
    uint8_t blk[24] = { 0x06, 0x00, 0x00, 0x00,
                        0x24, 0x0a, 0x42, 0xcc, 0xc1, 0x2b, 0x8d, 0x92,
                        0xa2, 0x81, 0x8f, 0x74, 0x69, 0xba, 0x35, 0xc2,
                        0x40, 0x00, 0x00, 0x00 };

    off = put_u32(pay, off, 0x0100u, 1601);
    off = put_u8(pay, off, 0x0108u, 3);
    off = put_u8(pay, off, 0x0101u, NETAGENT_EIF_IFUP);
    off = put_u32(pay, off, 0x0102u, 0);
    off = put_u32(pay, off, 0x0103u, 1500);
    off = put_u8(pay, off, 0x0106u, 1);
    (void)mipc_tlv_put(pay, sizeof pay, off, 0x0107u, blk, sizeof blk, &off);

    CHECK(netagent_parse_eif_ind(pay, off, &out) == 0, "parse IFUP v6");
    CHECK(out.if_id == 1601 && out.event == NETAGENT_EIF_IFUP, "if_id/event");
    CHECK(out.if_index == 3, "TLV 0x0108 preserved");
    CHECK(out.mtu == 1500 && out.cause == 0, "IFUP reads 0x0103 mtu and 0x0102 cause");
    CHECK(out.v6_count == 1 && out.v4_count == 0, "counts");
    CHECK(out.addr_type == NETAGENT_ADDR_V6, "addr type v6");
    CHECK(out.has_v6 == 1 && out.has_v4 == 0, "has v6 only");
    CHECK(memcmp(out.v6, blk + 4, 16) == 0, "v6 is the block at +4");
    /* Vendor configureNetworkInterface uses transIntfId % 100 regardless of 0x0108. */
    CHECK(netagent_ccmni_id(out.if_id, out.if_index) == 1, "1601 maps to ccmni1 despite 0x0108=3");
    CHECK(netagent_ccmni_id(1801, 3) == 1, "1801 maps to ccmni1 despite 0x0108=3");
    CHECK(netagent_ccmni_id(1702, 2) == 2, "1702 maps to ccmni2");
    CHECK(netagent_ccmni_id(901, -1) == 1, "901 maps to ccmni1");

    /* The same field sent with the type bit set parses identically. */
    off = 0;
    off = put_u32(pay, off, 0x8100u, 1601);
    off = put_u8(pay, off, 0x0101u, NETAGENT_EIF_IFUP);
    off = put_u8(pay, off, 0x0106u, 1);
    (void)mipc_tlv_put(pay, sizeof pay, off, 0x8107u, blk, sizeof blk, &off);
    CHECK(netagent_parse_eif_ind(pay, off, &out) == 0 && out.if_id == 1601 &&
          out.if_index == -1 && out.has_v6 == 1 && memcmp(out.v6, blk + 4, 16) == 0,
          "0x8100/0x8107 spelling is the same field");
}

static void test_eif_ifup_v4(void)
{
    uint8_t pay[256];
    size_t off = 0;
    struct netagent_eif_ev out;
    uint8_t blk[12] = { 0x1e, 0, 0, 0,
                        10, 48, 73, 101,      /* address */
                        10, 48, 73, 102 };    /* gateway */

    off = put_u32(pay, off, 0x0100u, 901);
    off = put_u8(pay, off, 0x0108u, 0x10);
    off = put_u8(pay, off, 0x0101u, NETAGENT_EIF_IFUP);
    off = put_u32(pay, off, 0x0103u, 0);
    off = put_u8(pay, off, 0x0104u, 1);
    (void)mipc_tlv_put(pay, sizeof pay, off, 0x0105u, blk, sizeof blk, &off);

    CHECK(netagent_parse_eif_ind(pay, off, &out) == 0, "parse IFUP v4");
    CHECK(out.has_v4 == 1 && out.has_v6 == 0, "has v4 only");
    CHECK(out.v4[0] == 10 && out.v4[1] == 48 && out.v4[2] == 73 && out.v4[3] == 101,
          "v4 is the block at +4");
    CHECK(out.v4_gw[3] == 102, "gateway is the block at +8");
    CHECK(out.addr_type == NETAGENT_ADDR_V4, "addr type v4");
}

static void test_eif_mtu_and_ifdown(void)
{
    uint8_t pay[256];
    size_t off = 0;
    struct netagent_eif_ev out;

    off = put_u32(pay, off, 0x0100u, 1303);
    off = put_u8(pay, off, 0x0101u, NETAGENT_EIF_MTU);
    off = put_u32(pay, off, 0x0103u, 1400);
    CHECK(netagent_parse_eif_ind(pay, off, &out) == 0 && out.mtu == 1400 && out.cause == 0,
          "MTU reads 0x0103 as the mtu");

    off = 0;
    off = put_u32(pay, off, 0x0100u, 1303);
    off = put_u8(pay, off, 0x0101u, NETAGENT_EIF_IFDOWN);
    off = put_u32(pay, off, 0x0102u, 7);
    off = put_u32(pay, off, 0x0103u, 1400);
    CHECK(netagent_parse_eif_ind(pay, off, &out) == 0 && out.event == NETAGENT_EIF_IFDOWN &&
          out.cause == 7 && out.mtu == 0,
          "IFDOWN reads 0x0102 as the cause and ignores 0x0103 mtu");

    off = 0;
    off = put_u32(pay, off, 0x0100u, 1303);
    off = put_u8(pay, off, 0x0101u, NETAGENT_EIF_IFCHG);
    CHECK(netagent_parse_eif_ind(pay, off, &out) == 0 && out.event == NETAGENT_EIF_IFCHG,
          "ifchange parses");

    CHECK(netagent_parse_eif_ind(pay, 0, &out) != 0, "empty EIF rejected");
}

static void test_addr_type(void)
{
    CHECK(netagent_addr_type(0, 0) == NETAGENT_ADDR_NONE, "none");
    CHECK(netagent_addr_type(1, 0) == NETAGENT_ADDR_V4, "v4");
    CHECK(netagent_addr_type(0, 1) == NETAGENT_ADDR_V6, "v6");
    CHECK(netagent_addr_type(1, 1) == NETAGENT_ADDR_V4V6, "v4v6");
}

static void test_port_cmd_and_rsp(void)
{
    uint8_t pay[128];
    size_t off = 0;
    uint32_t if_id = 2;
    uint8_t action = 1;
    uint8_t proto = 17;
    uint16_t port = 5060;
    struct netagent_port_req req;
    uint8_t rsp[64];
    int rlen;
    const uint8_t *v;
    size_t vlen;

    CHECK(mipc_tlv_put(pay, sizeof pay, off, 0x0100u, &if_id, 4, &off) == 0, "put if_id");
    CHECK(mipc_tlv_put(pay, sizeof pay, off, 0x0101u, &action, 1, &off) == 0, "put action");
    CHECK(mipc_tlv_put(pay, sizeof pay, off, 0x0102u, &proto, 1, &off) == 0, "put proto");
    CHECK(mipc_tlv_put(pay, sizeof pay, off, 0x0105u, &port, 2, &off) == 0, "put port");

    CHECK(netagent_parse_port_cmd(pay, off, &req) == 0, "parse port cmd");
    CHECK(req.if_id == 2 && req.action == 1 && req.proto == 17 && req.port == 5060,
          "port cmd fields exact");

    rlen = netagent_encode_port_rsp(2, 1, 1, rsp, sizeof rsp);
    CHECK(rlen == 24, "port rsp 3 TLVs = 24B");
    CHECK(mipc_tlv_get(rsp, (size_t)rlen, 0x0102u, &v, &vlen) == 0 && vlen == 1 && v[0] == 1,
          "port rsp result=1");
}

static void test_confirm_ip32_and_cireg(void)
{
    uint8_t buf[64];
    uint8_t addr[16] = { 0x24, 0x0a };
    uint8_t ip32[32];
    int n;
    const uint8_t *v;
    size_t vlen;
    uint32_t result = 99;

    n = netagent_encode_confirm(2, NETAGENT_CFM_IFUP, NULL, buf, sizeof buf);
    CHECK(n == 16, "confirm IFUP 16B");
    CHECK(mipc_tlv_get(buf, (size_t)n, 0x0100u, &v, &vlen) == 0 && vlen == 4 && v[0] == 2,
          "confirm if_id=2");
    CHECK(mipc_tlv_get(buf, (size_t)n, 0x0101u, &v, &vlen) == 0 && vlen == 4 && v[0] == 0,
          "confirm cmd=IFUP");

    /* The 32-byte block of confirmIpUpdateToMd: u32 length, the address in a
     * 16-byte field, and the caller's extra word at +28. */
    netagent_build_ip32(addr, 16, 0xffffffffu, ip32);
    CHECK(ip32[0] == 16 && ip32[1] == 0 && ip32[4] == 0x24 && ip32[5] == 0x0a,
          "ip32 length then address");
    CHECK(ip32[28] == 0xff && ip32[31] == 0xff, "ip32 extra at +28");
    n = netagent_encode_confirm(2, NETAGENT_CFM_IPUPDATE, ip32, buf, sizeof buf);
    CHECK(n == 56, "confirm IPUPDATE 16+40=56B");
    CHECK(mipc_tlv_get(buf, (size_t)n, 0x0102u, &v, &vlen) == 0 && vlen == 32 && v[28] == 0xff,
          "confirm IPUPDATE 32B TLV readable by its low-15-bit key");

    /* A 0x0314 answer: the result TLV. */
    CHECK(netagent_confirm_result((const uint8_t *)"\x00\x00\x04\x00\x00\x00\x00\x00", 8,
                                  &result) == 0 && result == 0,
          "answer result 0");
    CHECK(netagent_confirm_result((const uint8_t *)"\x00\x00\x04\x00\x02\x00\x00\x00", 8,
                                  &result) == 0 && result == 2,
          "answer result 2");
    CHECK(netagent_confirm_result((const uint8_t *)"", 0, &result) != 0, "no result TLV");

    CHECK(netagent_parse_cireg("+CIREG: 2,1,1\r\nOK\r\n") == 1, "CIREG registered");
    CHECK(netagent_parse_cireg("+CIREG: 2,0,0\r\nOK\r\n") == 0, "CIREG unregistered");
    CHECK(netagent_parse_cireg("ERROR\r\n") == -1, "CIREG error");
}

static void test_ims_pdn_ind(void)
{
    uint8_t pay[128];
    uint8_t buf[200];
    size_t off = 0;
    size_t n;
    struct netagent_ims_pdn_ind out;

    off = put_u8(pay, off, 0x0102u, 1);
    off = put_u32(pay, off, 0x0103u, 2);
    off = put_u32(pay, off, 0x0104u, 1602);
    CHECK(netagent_parse_ims_pdn_ind(pay, off, &out) == 0, "parse 0x4A03 IMS PDN");
    CHECK(out.pdn_state == 1 && out.apn_type == 2 && out.if_id == 1602, "IMS PDN fields exact");
    CHECK(netagent_parse_ims_pdn_ind(pay, 0, &out) != 0, "empty 0x4A03 rejected");

    /* The frame the box raised at the IMS PDN's activation (2026-11-30,
     * exp4 at 5.433 s): zero-length records before the three TLVs, the two
     * P-CSCF addresses after them. */
    n = hex_load(buf, sizeof buf,
                 "07010100020000000001010000000000080100000000000000000000fe7f0200"
                 "0101040001000000020101000100000003010400020000000401040092010000"
                 "fe7f10002409808020000003000000000000000100000000ff7f100024098080"
                 "20000003000000000000000200000000");
    CHECK(n == 112, "the captured frame is 112 bytes");
    CHECK(netagent_parse_ims_pdn_ind(buf, n, &out) == 0 && out.pdn_state == 1 &&
              out.apn_type == 2 && out.if_id == 402,
          "pdn_state 1, apn_type 2, interface 402: the IMS PDN is active");
}

/* The EIF IFUP of the same transaction (exp4 at 5.396 s): a link-local
 * address, TLV 0x0108 = 3 on the IFUP and 2 on the ifchange 35 ms later. */
static void test_eif_captured_ifup(void)
{
    uint8_t buf[128];
    size_t n;
    struct netagent_eif_ev out;

    n = hex_load(buf, sizeof buf,
                 "06010100010000000701180000000000fe8000000000000018eccd0279426e3c"
                 "0000000000000000000104009201000008010100030000000101010000000000"
                 "0301040000000000");
    CHECK(n == 72, "the captured frame is 72 bytes");
    CHECK(netagent_parse_eif_ind(buf, n, &out) == 0, "parse the captured IFUP");
    CHECK(out.if_id == 402 && out.event == NETAGENT_EIF_IFUP, "transaction 402, IFUP");
    CHECK(out.v6_count == 1 && out.has_v6 && !out.has_v4, "one IPv6 address, no IPv4");
    CHECK(out.v6[0] == 0xfe && out.v6[1] == 0x80 && out.v6[15] == 0x3c, "fe80::18ec:...:6e3c");
    CHECK(out.if_index == 3, "TLV 0x0108 is read: 3 here");
    CHECK(out.mtu == 0 && out.cause == 0, "TLV 0x0103 (the MTU) is 0 on this frame");
    CHECK(netagent_ccmni_id(out.if_id, out.if_index) == 2, "and 402 % 100 is ccmni2, not ccmni3");
    CHECK(out.addr_type == NETAGENT_ADDR_V6, "address type v6");
}

int main(void)
{
    test_eif_ifup_v6();
    test_eif_ifup_v4();
    test_eif_mtu_and_ifdown();
    test_addr_type();
    test_port_cmd_and_rsp();
    test_confirm_ip32_and_cireg();
    test_ims_pdn_ind();
    test_eif_captured_ifup();
    printf("test_netagent: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
