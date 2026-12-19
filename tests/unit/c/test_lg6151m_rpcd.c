/* Host unit tests for the CCCI RPC framing. Original code, MIT. */
#include "drdi.h"
#include "rpc_msg.h"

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

/* One request frame the way the kernel delivers it: a 16-byte CCCI header, then
 * the op id, the packet count and one three-byte packet (padded to four). */
static size_t request(uint8_t *buf, uint32_t op, uint32_t count,
                      const uint8_t *pkt, uint32_t plen)
{
    size_t off = 16;

    memset(buf, 0, 64);
    buf[8] = 0x20;
    buf[10] = 0x01;
    buf[11] = 0x80;
    lg_ccci_wr32(buf + off, op);
    lg_ccci_wr32(buf + off + 4, count);
    off += 8;
    if (pkt != NULL) {
        lg_ccci_wr32(buf + off, plen);
        memcpy(buf + off + 4, pkt, plen);
        off += 4 + ((plen + 3u) & ~3u);
    }
    lg_ccci_wr32(buf + 4, (uint32_t)off);
    return off;
}

static void test_parse(void)
{
    uint8_t buf[64];
    uint8_t pkt[3] = { 0xAA, 0xBB, 0xCC };
    struct rpc_msg_view v;
    size_t len = request(buf, RPC_OP_QUERY_AP_SYS_PROPERTY, 1, pkt, 3);

    ok(rpc_msg_parse(buf, len, &v) == 0, "parse ok");
    ok(v.op_id == RPC_OP_QUERY_AP_SYS_PROPERTY, "op id");
    ok(v.packet_count == 1, "packet count");
    ok(v.data_len == 8 && v.data[4 + 0] == 0xAA && v.data[4 + 1] == 0xBB,
       "packet payload view");
    ok(v.frame_len == len, "declared length captured");
    ok(v.channel == 0x80010020u, "header channel captured little endian");

    ok(rpc_msg_parse(buf, 16, &v) == -1, "header-only rejected");
    ok(rpc_msg_parse(buf, 23, &v) == -1, "half an op id rejected");
    ok(rpc_msg_parse(buf, 24, &v) == 0 && v.data_len == 0,
       "op id and count only is valid");
    ok(rpc_msg_parse(NULL, len, &v) == -1, "null buffer rejected");
    ok(rpc_msg_parse(buf, len, NULL) == -1, "null out rejected");
}

static void test_reply(void)
{
    uint8_t buf[64];
    struct rpc_msg_view v;
    struct rpc_reply rep;
    uint8_t a[4] = { 0, 0, 0, 0 };
    uint8_t b[8] = { 0x00, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00 };
    size_t len;

    memset(&rep, 0, sizeof rep);
    ok(rpc_reply_add(&rep, a, 4) == 0, "packet 0 accepted");
    ok(rpc_reply_add(&rep, b, 8) == 0, "packet 1 accepted");
    ok(rpc_reply_add(&rep, a, 0) == 0, "empty packet accepted");
    ok(rpc_reply_add(&rep, NULL, 4) == -1, "null payload refused");
    ok(rep.count == 3, "three packets");

    len = rpc_msg_build_reply(buf, sizeof buf, RPC_OP_AMMS_DRDI_CONTROL, &rep);
    ok(len == 16 + 8 + 4 + 4 + 4 + 8 + 4, "reply length");
    /* Word 4 is the frame's own length, as in the file service: the vendor's
     * responder writes it on all 135 frames of its captured boot. */
    ok(buf[0] == 0 && lg_ccci_rd32(buf + 4) == (uint32_t)len && buf[8] == 0,
       "word 4 is the frame's own length, channel left to the driver");
    ok(lg_ccci_rd32(buf + 16) == (RPC_OP_AMMS_DRDI_CONTROL | RPC_REPLY_MARK),
       "op id carries the reply mark");
    ok(lg_ccci_rd32(buf + 20) == 3, "reply packet count");
    ok(rpc_msg_parse(buf, len, &v) == 0, "reply round trips through the parser");
    ok(v.op_id == (RPC_OP_AMMS_DRDI_CONTROL | RPC_REPLY_MARK), "round trip op");
    ok(buf[16 + 8 + 4] == 0x00 && buf[16 + 8 + 8 + 4] == 0x00
       && buf[16 + 8 + 8 + 8] == 0x03, "packet bytes in place");

    memset(&rep, 0, sizeof rep);
    ok(rpc_msg_build_reply(buf, sizeof buf, 1, &rep) == 16 + 8,
       "empty reply is header plus op and count");
    ok(rpc_msg_build_reply(buf, 20, 1, &rep) == 0, "small buffer refused");
    ok(rpc_msg_build_reply(buf, sizeof buf, 1, NULL) == 0, "null reply refused");
}

/* The SAR table id answer (op 0x4010) is two four-byte zero packets; the
 * expected bytes below are the vendor responder's own reply, captured on a
 * hardware boot (after the 16-byte CCCI header):
 *   10 40 ff ff 02 00 00 00 04 00 00 00 00 00 00 00 04 00 00 00 00 00 00 00 */
static void test_sar_shape(void)
{
    static const uint8_t want[24] = {
        0x10, 0x40, 0xff, 0xff, 0x02, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    static const uint8_t zero[4] = { 0, 0, 0, 0 };
    struct rpc_reply rep;
    uint8_t buf[64];
    size_t len;

    memset(&rep, 0, sizeof rep);
    ok(rpc_reply_add(&rep, zero, 4) == 0, "sar packet 0");
    ok(rpc_reply_add(&rep, zero, 4) == 0, "sar packet 1");
    len = rpc_msg_build_reply(buf, sizeof buf, 0x4010, &rep);
    ok(len == 16 + sizeof want, "sar reply is 40 bytes on the wire");
    ok(memcmp(buf + 16, want, sizeof want) == 0,
       "sar reply matches the captured vendor bytes");
}

static void test_limits(void)
{
    struct rpc_reply rep;
    uint8_t big[RPC_MAX_PACKET_LEN + 1];
    uint32_t i;

    memset(&rep, 0, sizeof rep);
    memset(big, 0, sizeof big);
    ok(rpc_reply_add(&rep, big, sizeof big) == -1, "oversized packet refused");
    for (i = 0; i < RPC_MAX_PACKETS; i++)
        ok(rpc_reply_add(&rep, big, 4) == 0, "packet accepted up to the limit");
    ok(rpc_reply_add(&rep, big, 4) == -1, "too many packets refused");
}

static void test_names(void)
{
    ok(!strcmp(rpc_op_name(0x400f), "ap-sys-property"), "name 0x400f");
    ok(!strcmp(rpc_op_name(0x4010), "sar-table-idx"), "name 0x4010");
    ok(!strcmp(rpc_op_name(0x4014), "amms-drdi"), "name 0x4014");
    ok(!strcmp(rpc_op_name(0x9999), "unknown"), "name unknown");
}

static void test_ccci_frame(void)
{
    uint8_t buf[32];
    struct ccci_port_frame f;

    memset(buf, 0, sizeof buf);
    lg_ccci_wr32(buf, 7);
    lg_ccci_wr32(buf + 4, 20);
    lg_ccci_wr32(buf + 8, 0x8000000eu);
    ok(ccci_frame_split(buf, 20, CCCI_HDR_LEN, &f) == 0, "frame splits");
    ok(f.data0 == 7 && f.data1 == 20 && f.channel == 0x8000000eu,
       "frame header fields");
    ok(f.payload_len == 4 && f.extra == 0, "frame payload");
    ok(ccci_frame_split(buf, 20, CCCI_FS_HDR_LEN, &f) == 0 && f.extra == 0,
       "fs header on a twenty byte frame");
    ok(ccci_frame_split(buf, 15, CCCI_HDR_LEN, &f) == -1, "short frame rejected");
    ok(ccci_frame_split(buf, 20, 8, &f) == -1, "unknown header length rejected");
    ok(ccci_frame_build(buf, sizeof buf, CCCI_HDR_LEN, (const uint8_t *)"ab", 2)
           == 18, "frame built");
    ok(buf[0] == 0 && buf[4] == 0 && buf[16] == 'a' && buf[17] == 'b',
       "built frame leaves data[1] and channel to the driver");
    ok(ccci_frame_build(buf, 17, CCCI_HDR_LEN, (const uint8_t *)"ab", 2) == 0,
       "frame build respects capacity");
}


static void test_drdi(void)
{
    uint8_t body[12 + 2 * 12];
    struct drdi_plan plan;
    const uint32_t img = 0x18ece20u;

    memset(body, 0, sizeof body);
    body[4] = 1;   /* init */
    body[5] = 0x2d;
    body[8] = 3;
    body[9] = 2;
    lg_ccci_wr32(body + 12, 0x14eb80u);
    lg_ccci_wr32(body + 16, 0x1e200u);
    lg_ccci_wr32(body + 20, 0x62b900u);
    lg_ccci_wr32(body + 24, 0x83060u);

    ok(drdi_parse(body, sizeof body, img, 0, &plan) == 0, "drdi init parses");
    ok(plan.cmd == 1 && plan.version == 3 && plan.seq == 0x2d, "drdi header");
    ok(plan.count == 2, "drdi count");
    ok(plan.ncopy == 0, "an init command copies nothing");
    ok(plan.ent[0].src == 0x14eb80u && plan.ent[0].len == 0x1e200u,
       "drdi entry 0");
    ok(plan.ent[1].src == 0x62b900u && plan.ent[1].len == 0x83060u,
       "drdi entry 1");

    /* the copy command carries one 12-byte slot per init region */
    body[4] = 2;
    lg_ccci_wr32(body + 12, 0x14eb80u);
    lg_ccci_wr32(body + 16, 0x0u);
    lg_ccci_wr32(body + 20, 0x10000u);
    lg_ccci_wr32(body + 24, 0x15eb80u);
    lg_ccci_wr32(body + 28, 0x0u);
    lg_ccci_wr32(body + 32, 0xe200u);
    ok(drdi_parse(body, sizeof body, img, 2, &plan) == 0 && plan.cmd == 2,
       "drdi copy parses");
    ok(plan.ncopy == 2, "drdi copy carries every slot");
    ok(plan.copy[0].src == 0x14eb80u && plan.copy[0].dst == 0 &&
           plan.copy[0].len == 0x10000u,
       "drdi copy slot 0");
    ok(plan.copy[1].src == 0x15eb80u && plan.copy[1].len == 0xe200u,
       "drdi copy slot 1");
    ok(drdi_parse(body, sizeof body, img, 0, &plan) == 0 && plan.ncopy == 0,
       "a copy before any init executes nothing");

    /* a slot that does not fit the window is refused */
    lg_ccci_wr32(body + 16, 0x10000u);
    ok(drdi_parse(body, sizeof body, img, 2, &plan) == -2,
       "a slot past the window end is refused");
    lg_ccci_wr32(body + 16, 0xffe0u);
    lg_ccci_wr32(body + 20, 0x20u);
    ok(drdi_parse(body, sizeof body, img, 2, &plan) == 0,
       "a slot that ends exactly at the window end is accepted");
    lg_ccci_wr32(body + 16, 0x0u);
    lg_ccci_wr32(body + 20, 0x10001u);
    ok(drdi_parse(body, sizeof body, img, 2, &plan) == -2,
       "a slot longer than one window is refused");
    lg_ccci_wr32(body + 12, 0x18ece20u);
    lg_ccci_wr32(body + 20, 0x100u);
    ok(drdi_parse(body, sizeof body, img, 2, &plan) == -2,
       "a slot past the image is refused");
    lg_ccci_wr32(body + 12, 0x18ecd20u);
    ok(drdi_parse(body, sizeof body, img, 2, &plan) == 0,
       "a slot that ends exactly at the image end is accepted");
    lg_ccci_wr32(body + 12, 0u);
    ok(drdi_parse(body, sizeof body, 0, 2, &plan) == 0,
       "zero image size disables the range check");

    /* the copy command's byte 8 is the latch flag, not a version */
    body[8] = 1;
    ok(drdi_parse(body, sizeof body, img, 2, &plan) == 0 && plan.version == 1,
       "the copy command carries a flag");

    body[4] = 1;
    body[9] = 2;
    body[8] = 2;
    ok(drdi_parse(body, sizeof body, img, 0, &plan) == -1, "wrong version refused");
    body[8] = 3;
    body[4] = 7;
    ok(drdi_parse(body, sizeof body, img, 0, &plan) == -1, "unknown command refused");
    body[4] = 1;
    body[9] = DRDI_MAX_ENTRIES + 1;
    ok(drdi_parse(body, sizeof body, img, 0, &plan) == -1, "too many entries refused");
    body[9] = 2;
    ok(drdi_parse(body, 11, img, 0, &plan) == -1, "short body refused");
    ok(drdi_parse(NULL, sizeof body, img, 0, &plan) == -1, "null body refused");
    ok(drdi_parse(body, 12 + 8, img, 0, &plan) == -1, "truncated entry list refused");
    body[4] = 2;
    ok(drdi_parse(body, 12 + 12, img, 2, &plan) == -1,
       "truncated slot list refused");
    ok(drdi_parse(body, sizeof body, img, DRDI_MAX_ENTRIES + 1, &plan) == -1,
       "more slots than the table holds refused");
}

int main(void)
{
    test_drdi();
    test_parse();
    test_reply();
    test_sar_shape();
    test_limits();
    test_names();
    test_ccci_frame();
    printf("test_lg6151m_rpcd: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
