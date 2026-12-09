/* Host unit tests for MIPC data-call codec. Original code, MIT. */
#include "mipc_datacall.h"

#include <stdio.h>
#include <string.h>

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

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static struct mipc_datacall_request neutral_request(
    const uint8_t *apn, size_t apn_len,
    const uint8_t *user, size_t user_len,
    const uint8_t *auth_value, size_t auth_value_len)
{
    struct mipc_datacall_request r;
    memset(&r, 0, sizeof r);
    r.apn = apn;
    r.apn_len = apn_len;
    r.apn_type = 0x11223344u;
    r.ip_type = MIPC_DATACALL_IP_TYPE_V4V6;
    r.roaming_type = 2;
    r.auth_type = 3;
    r.username = user;
    r.username_len = user_len;
    r.auth_value = auth_value;
    r.auth_value_len = auth_value_len;
    r.ipv4v6_fallback = 1;
    r.bearer_bitmask = 0xa5a55a5au;
    return r;
}

static void test_request_layout(void)
{
    static const uint8_t value[] = { 0x41, 0x42, 0x43 }; /* neutral bytes, generated in memory */
    struct mipc_datacall_request r = neutral_request(value, sizeof value,
                                                     value, 1, value, 2);
    uint8_t payload[256];
    size_t len = 0;
    /* Order follows the accepted vendor request captured on 2026-11-11. */
    static const uint16_t tags[] = {
        0x8106, 0x8107, 0x0108, 0x0101, 0x0109,
        0x0102, 0x0103, 0x0104, 0x0105
    };
    size_t off = 0;
    ok(mipc_datacall_request_build(&r, payload, sizeof payload, &len) == MIPC_DATACALL_OK,
       "neutral request builds");
    ok((len % 8) == 0 && len == 8 * 9, "nine padded request records");
    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++) {
        size_t rec = mipc_tlv_size(le16(payload + off + 2));
        ok(off < len && le16(payload + off) == tags[i], "request TLV tag/order");
        off += rec;
    }
    ok(off == len, "request TLV stream ends exactly");
    ok(le16(payload + 0) == 0x8106 && le16(payload + 2) == 1 &&
       payload[4] == value[0], "username TLV first");
    ok(le16(payload + 8) == 0x8107 && le16(payload + 10) == 2 &&
       payload[12] == value[0], "auth_value TLV second");
    ok(le16(payload + 16) == 0x0108 && payload[20] == 1, "fallback TLV");
    ok(le16(payload + 24) == 0x0101 && le16(payload + 26) == 3 &&
       memcmp(payload + 28, value, 3) == 0, "APN value is copied with exact length");
    ok(le16(payload + 32) == 0x0109 && le32(payload + 36) == r.bearer_bitmask,
       "bearer bitmask u32 little endian");
    ok(le16(payload + 40) == 0x0102 && le16(payload + 42) == 4 &&
       le32(payload + 44) == r.apn_type, "apn_type u32 little endian");
    ok(le16(payload + 48) == 0x0103 && payload[52] == 3, "ip_type u8");
}

static void test_request_rejections(void)
{
    uint8_t value[101];
    uint8_t payload[512];
    size_t len = 0;
    struct mipc_datacall_request r;
    memset(value, 0x58, sizeof value);
    r = neutral_request(value, 1, NULL, 0, NULL, 0);
    r.apn = NULL;
    ok(mipc_datacall_request_build(&r, payload, sizeof payload, &len) ==
       MIPC_DATACALL_ERR_MISSING_APN, "missing APN rejected");
    r = neutral_request(value, 0, NULL, 0, NULL, 0);
    ok(mipc_datacall_request_build(&r, payload, sizeof payload, &len) ==
       MIPC_DATACALL_ERR_MISSING_APN, "empty APN rejected");
    r = neutral_request(value, 101, NULL, 0, NULL, 0);
    ok(mipc_datacall_request_build(&r, payload, sizeof payload, &len) ==
       MIPC_DATACALL_ERR_APN_TOO_LONG, "oversized APN rejected");
    r = neutral_request(value, 1, value, 65, NULL, 0);
    ok(mipc_datacall_request_build(&r, payload, sizeof payload, &len) ==
       MIPC_DATACALL_ERR_USERNAME_TOO_LONG, "oversized username rejected");
    r = neutral_request(value, 1, NULL, 0, value, 65);
    ok(mipc_datacall_request_build(&r, payload, sizeof payload, &len) ==
       MIPC_DATACALL_ERR_AUTH_VALUE_TOO_LONG, "oversized auth_value rejected");
    r = neutral_request(value, 1, NULL, 0, NULL, 0);
    r.ip_type = 4;
    ok(mipc_datacall_request_build(&r, payload, sizeof payload, &len) ==
       MIPC_DATACALL_ERR_IP_TYPE, "unknown IP type rejected");
    r = neutral_request(value, 1, NULL, 0, NULL, 0);
    ok(mipc_datacall_request_build(&r, payload, 8, &len) ==
       MIPC_DATACALL_ERR_BUFFER_TOO_SMALL, "small output buffer rejected");
    ok(mipc_datacall_request_build(NULL, payload, sizeof payload, &len) ==
       MIPC_DATACALL_ERR_NULL, "null request rejected");
}

static void test_request_frame(void)
{
    uint8_t value[4] = { 0x01, 0x02, 0x03, 0x04 };
    struct mipc_datacall_request r = neutral_request(value, sizeof value, NULL, 0, NULL, 0);
    uint8_t frame[MIPC_MAX_FRAME];
    size_t len = 0;
    struct mipc_frame f;
    ok(mipc_datacall_request_frame(&r, 7, frame, sizeof frame, &len) == MIPC_DATACALL_OK,
       "request frame builds");
    ok(mipc_frame_decode(frame, len, &f) == (int)len, "request frame decodes");
    ok(f.hdr.msgid == MIPC_DATACALL_REQ_MSGID && f.hdr.txid == 7 &&
       f.hdr.type == MIPC_TYPE_DEFAULT, "request frame header fields");
    ok(mipc_rsp_msgid(MIPC_DATACALL_REQ_MSGID) == MIPC_DATACALL_RSP_MSGID,
       "response msgid follows +1 convention");
}

static void put_tlv(uint8_t *p, size_t cap, size_t *off, uint16_t tag,
                    const void *v, size_t len)
{
    size_t next = 0;
    if (mipc_tlv_put(p, cap, *off, tag, v, len, &next) != 0) {
        printf("FAIL test vector TLV append\n");
        failures++;
    }
    *off = next;
}

static void test_response_safe_fields(void)
{
    uint8_t payload[128];
    uint8_t frame[MIPC_MAX_FRAME];
    size_t off = 0;
    size_t frame_len = 0;
    uint8_t one = 0;
    uint8_t cid = 9;
    uint8_t ifid[4] = { 12, 0, 0, 0 };
    uint8_t opaque[5] = { 1, 2, 3, 4, 5 };
    struct mipc_datacall_response out;
    put_tlv(payload, sizeof payload, &off, 0x0100, &one, 1);
    put_tlv(payload, sizeof payload, &off, 0x0102, &cid, 1);
    put_tlv(payload, sizeof payload, &off, 0x0125, ifid, sizeof ifid);
    put_tlv(payload, sizeof payload, &off, 0x8104, opaque, sizeof opaque);
    ok(mipc_datacall_response_parse_payload(payload, off, &out) == MIPC_DATACALL_OK,
       "synthetic response payload parses");
    ok(out.result_present == 1 && out.result == 0, "data-call result tag 0x0100");
    ok(out.cid_or_identifier_present == 1 && out.cid_or_identifier == 9,
       "conservative cid_or_identifier tag 0x0102");
    ok(out.interface_id_present == 1 && out.interface_id == 12 &&
       out.ifname_present == 1 && strcmp(out.ifname, "ccmni12") == 0,
       "interface id derives ccmni name");
    ok(out.address_fields_unknown == 1 && out.tlv_count == 4,
       "address fields stay unknown and all TLVs are visible");
    ok(out.tlvs[3].tag == 0x8104 && out.tlvs[3].len == 5,
       "generic TLV observation has no invented field mapping");
    frame_len = 0;
    ok(mipc_frame_encode(MIPC_DATACALL_RSP_MSGID, 7, MIPC_TYPE_DEFAULT,
                         payload, off, frame, sizeof frame) == (int)(16 + off),
       "response test frame encoded");
    frame_len = (size_t)(16 + off);
    memset(&out, 0, sizeof out);
    ok(mipc_datacall_response_parse_frame(frame, frame_len, &out) == MIPC_DATACALL_OK,
       "response frame parses");
    ok(out.result_present == 1 && strcmp(out.ifname, "ccmni12") == 0,
       "response frame exposes same safe fields");
}

static void test_response_failures(void)
{
    uint8_t payload[128];
    uint8_t frame[MIPC_MAX_FRAME];
    struct mipc_datacall_response out;
    size_t off = 0;
    uint8_t one = 0;
    uint8_t four[4] = { 0xff, 0, 0, 0 };
    put_tlv(payload, sizeof payload, &off, 0x0100, &one, 1);
    put_tlv(payload, sizeof payload, &off, 0x0125, four, sizeof four);
    ok(mipc_datacall_response_parse_payload(payload, off, &out) == MIPC_DATACALL_OK &&
       out.ifname_present == 0, "0xff interface sentinel leaves ifname unset");
    ok(mipc_datacall_response_parse_payload(payload, off - 1, &out) ==
       MIPC_DATACALL_ERR_MALFORMED_TLV, "truncated record rejected");
    off = 0;
    put_tlv(payload, sizeof payload, &off, 0x0102, &one, 1);
    ok(mipc_datacall_response_parse_payload(payload, off, &out) ==
       MIPC_DATACALL_ERR_MISSING_RESULT, "missing data-call result rejected");
    off = 0;
    put_tlv(payload, sizeof payload, &off, 0x0100, four, sizeof four);
    ok(mipc_datacall_response_parse_payload(payload, off, &out) ==
       MIPC_DATACALL_ERR_VALUE_LENGTH, "wrong result width rejected");
    off = 0;
    put_tlv(payload, sizeof payload, &off, 0x0100, &one, 1);
    put_tlv(payload, sizeof payload, &off, 0x0100, &one, 1);
    ok(mipc_datacall_response_parse_payload(payload, off, &out) ==
       MIPC_DATACALL_ERR_DUPLICATE_TAG, "duplicate result rejected");
    off = 0;
    put_tlv(payload, sizeof payload, &off, 0x0100, &one, 1);
    payload[7] = 1;
    ok(mipc_datacall_response_parse_payload(payload, off, &out) ==
       MIPC_DATACALL_ERR_MALFORMED_TLV, "nonzero padding rejected");
    off = 0;
    put_tlv(payload, sizeof payload, &off, 0x0100, &one, 1);
    ok(mipc_frame_encode(0x0203, 1, MIPC_TYPE_DEFAULT, payload, off,
                         frame, sizeof frame) == (int)(16 + off),
       "wrong-msgid test frame encoded");
    ok(mipc_datacall_response_parse_frame(frame, (size_t)(16 + off), &out) ==
       MIPC_DATACALL_ERR_MSGID, "unexpected response msgid rejected");
    ok(mipc_datacall_response_parse_frame(frame, 8, &out) ==
       MIPC_DATACALL_ERR_FRAME_HEADER, "short frame rejected");
}

static void test_generic_iter(void)
{
    uint8_t payload[16];
    struct mipc_datacall_tlv_view view;
    size_t off = 0;
    uint8_t one = 7;
    put_tlv(payload, sizeof payload, &off, 0x0100, &one, 1);
    off = 0;
    ok(mipc_datacall_tlv_iter(payload, 8, &off, &view) == MIPC_DATACALL_TLV_RECORD,
       "strict iterator returns one record");
    ok(view.tag == 0x0100 && view.len == 1 && view.value[0] == 7 &&
       view.record_size == 8 && off == 8, "strict iterator record fields");
    ok(mipc_datacall_tlv_iter(payload, 8, &off, &view) == MIPC_DATACALL_TLV_END,
       "strict iterator reports end");
}


/* The 0x0202 context tags, as measured on hardware on 2026-11-12. Values here
 * are synthetic; no device data is copied into the repository. */
static void test_context_parse(void)
{
    uint8_t payload[256];
    size_t off = 0;
    struct mipc_datacall_context ctx;
    uint8_t one = 1;
    uint8_t pdp = 3;
    uint8_t prefix[4] = { 28, 0, 0, 0 };
    uint8_t mtu[4] = { 0, 0, 0, 0 };
    uint8_t ifid[4] = { 3, 0, 0, 0 };
    uint8_t addr[4] = { 192, 168, 1, 5 };
    uint8_t alt[4] = { 192, 168, 1, 1 };
    uint8_t dns1[4] = { 10, 20, 30, 40 };
    uint8_t dns2[4] = { 10, 20, 30, 41 };
    uint8_t v6[16] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
    /* Synthetic APN, as the modem would echo it in tag 0x0101 after an auto
     * dial; no device value is copied into this file. */
    const char *ans_apn = "picked.ctx.apn";

    put_tlv(payload, sizeof payload, &off, 0x0126, &one, 1);
    put_tlv(payload, sizeof payload, &off, 0x0101, ans_apn, strlen(ans_apn));
    put_tlv(payload, sizeof payload, &off, 0x810e, dns1, sizeof dns1);
    put_tlv(payload, sizeof payload, &off, 0x810f, dns2, sizeof dns2);
    put_tlv(payload, sizeof payload, &off, 0x0128, prefix, sizeof prefix);
    put_tlv(payload, sizeof payload, &off, 0x8104, addr, sizeof addr);
    put_tlv(payload, sizeof payload, &off, 0x8121, alt, sizeof alt);
    put_tlv(payload, sizeof payload, &off, 0x0123, mtu, sizeof mtu);
    put_tlv(payload, sizeof payload, &off, 0x0125, ifid, sizeof ifid);
    put_tlv(payload, sizeof payload, &off, 0x0102, &pdp, 1);
    put_tlv(payload, sizeof payload, &off, 0x8109, v6, sizeof v6);

    ok(mipc_datacall_parse_context(payload, off, &ctx) == MIPC_DATACALL_OK,
       "context parses");
    ok(ctx.present == 1, "context present");
    ok(ctx.v4_addr == 0xc0a80105u, "v4 address keeps wire order");
    ok(ctx.v4_prefix == 28, "v4 prefix from tag 0x0128");
    ok(ctx.v4_gw == 0xc0a80106u, "gateway is address + 1");
    ok(ctx.v4_alt == 0xc0a80101u, "subnet-side address from tag 0x8121");
    ok(ctx.v4_dns1 == 0x0a141e28u && ctx.v4_dns2 == 0x0a141e29u, "v4 DNS pair");
    ok(ctx.interface_id == 3, "interface id");
    ok(ctx.pdp_type == 3, "pdp type");
    ok(strcmp(ctx.apn, "picked.ctx.apn") == 0, "answer APN from tag 0x0101");
    ok(ctx.v6_addr_present == 1 && ctx.v6_addr[0] == 0xfe, "v6 address");
    ok(ctx.mtu == 0, "zero MTU stays unspecified");
}

/* The auto dial's request: the APN TLV is the all-zero 100-byte field in the
 * same vendor shape (a short APN padded with zeros), so the modem is left to
 * pick the default bearer APN itself. The daemon builds this from an empty
 * --apn; the codec must accept zero content as long as the field is there. */
static void test_auto_apn_request(void)
{
    static uint8_t zeros[MIPC_DATACALL_APN_MAX];
    struct mipc_datacall_request r = neutral_request(zeros, sizeof zeros,
                                                     NULL, 0, NULL, 0);
    uint8_t payload[512];
    size_t len = 0;
    size_t off = 0;
    int all_zero = 1;

    ok(mipc_datacall_request_build(&r, payload, sizeof payload, &len) ==
       MIPC_DATACALL_OK, "auto (all-zero) APN request builds");
    /* Three 8-byte records (0x8106, 0x8107, 0x0108) sit before the APN. */
    off = 24;
    ok(le16(payload + off) == 0x0101 &&
       le16(payload + off + 2) == MIPC_DATACALL_APN_MAX,
       "auto APN TLV is the padded 100-byte field");
    for (size_t i = 0; i < MIPC_DATACALL_APN_MAX; i++) {
        if (payload[off + 4 + i] != 0) {
            all_zero = 0;
            break;
        }
    }
    ok(all_zero, "auto APN field content is all zero");
}

static void test_context_failures(void)
{
    uint8_t payload[64];
    size_t off = 0;
    struct mipc_datacall_context ctx;
    uint8_t bad[2] = { 1, 2 };

    ok(mipc_datacall_parse_context(NULL, 8, &ctx) == MIPC_DATACALL_ERR_NULL,
       "null payload rejected");
    put_tlv(payload, sizeof payload, &off, 0x8104, bad, sizeof bad);
    ok(mipc_datacall_parse_context(payload, off, &ctx) == MIPC_DATACALL_ERR_VALUE_LENGTH,
       "short v4 address rejected");
    off = 0;
    {
        uint8_t ifid[4] = { 3, 0, 0, 0 };
        put_tlv(payload, sizeof payload, &off, 0x0125, ifid, sizeof ifid);
    }
    ok(mipc_datacall_parse_context(payload, off, &ctx) == MIPC_DATACALL_ERR_MISSING_CONTEXT,
       "interface id alone is not a context");
}

int main(void)
{
    test_request_layout();
    test_request_rejections();
    test_request_frame();
    test_response_safe_fields();
    test_response_failures();
    test_generic_iter();
    test_context_parse();
    test_auto_apn_request();
    test_context_failures();
    printf("mipc_datacall host tests: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
