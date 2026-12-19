/* Host unit tests for the CCCI file-service framing. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L
#include "fs_binregion.h"
#include "fs_msg.h"
#include "fs_serve.h"
#include "port_write.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

/* A venue of this test's own. The daemon resolves its nine roots under a
 * prefix (--roots on the daemon, fs_path_set_prefix here), and the Z: root is
 * <prefix>/mnt/vendor/nvdata/md, so a test that names a Z: path needs that
 * chain and nothing else. Two tests used the host's /mnt/vendor instead: one
 * created it when it was missing and skipped where it could not, the other
 * read whatever the host had there - which is how this suite came to run 22
 * checks fewer under CI than on the workstation and still report one failure
 * for a reason that lived in the host, not in the daemon. */
static int mdfs_test_mkdirs(const char *prefix)
{
    static const char *const parts[] = {
        "/mnt",
        "/mnt/vendor",
        "/mnt/vendor/nvdata",
        "/mnt/vendor/nvdata/md",
        "/mnt/vendor/nvdata/md/NVRAM",
        "/mnt/vendor/nvdata/md/NVRAM/NVD_DATA",
    };
    char path[600];
    size_t i;

    for (i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        snprintf(path, sizeof path, "%s%s", prefix, parts[i]);
        if (mkdir(path, 0755) != 0 && errno != EEXIST)
            return -1;
    }
    return 0;
}

static void mdfs_test_rmdirs(const char *prefix)
{
    static const char *const parts[] = {
        "/mnt/vendor/nvdata/md/NVRAM/NVD_DATA",
        "/mnt/vendor/nvdata/md/NVRAM",
        "/mnt/vendor/nvdata/md",
        "/mnt/vendor/nvdata",
        "/mnt/vendor",
        "/mnt",
    };
    char path[600];
    size_t i;

    for (i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        snprintf(path, sizeof path, "%s%s", prefix, parts[i]);
        (void)rmdir(path);
    }
    (void)rmdir(prefix);
}

static void test_parse(void)
{
    uint8_t buf[64];
    struct fs_msg_view v;

    memset(buf, 0, sizeof buf);
    lg_ccci_wr32(buf + 4, 24);            /* data[1]: declared length */
    lg_ccci_wr32(buf + 8, 0x20000180u);   /* channel */
    lg_ccci_wr32(buf + 16, 0x1234);       /* op id, right after the header */
    lg_ccci_wr32(buf + 20, 1);            /* packet count */
    buf[24] = 0xAA;
    buf[25] = 0xBB;

    ok(fs_msg_parse(buf, 26, &v) == 0, "parse ok");
    ok(v.slot == 0, "no slot word on the wire");
    ok(v.op_id == 0x1234, "op id");
    ok(v.data_len == 6 && v.data[4] == 0xAA && v.data[5] == 0xBB,
       "payload after the op id and the packet count");
    ok(v.frame_len == 24, "declared length captured");

    ok(fs_msg_parse(buf, 19, &v) == -1, "op-less frame rejected");
    ok(fs_msg_parse(buf, 16, &v) == -1, "header-only frame rejected");
    ok(fs_msg_parse(NULL, 26, &v) == -1, "null buffer rejected");
    ok(fs_msg_parse(buf, 26, NULL) == -1, "null out rejected");

    ok(fs_msg_parse(buf, 20, &v) == 0 && v.op_id == 0x1234 && v.data_len == 0,
       "op id with no packet list is valid");
}

static void test_reply(void)
{
    uint8_t buf[64];
    struct fs_msg_view v;
    size_t len;
    uint8_t payload[4] = { 1, 2, 3, 4 };

    len = fs_msg_build_reply(buf, sizeof buf, 7, 0x2001, payload, sizeof payload);
    ok(len == FS_MSG_HDR + 4 + 4, "reply length");
    /* Word 4 is the frame's own length: the vendor writes it on every frame
     * it sends (114 of 114 in the two captured vendor boots) and the modem
     * writes it on every request, so a zero there is a frame no capture ever
     * carried. Words 0 and 12 are the flags and the request's tag: nothing
     * noted yet, so both are zero. */
    ok(buf[0] == 0 && lg_ccci_rd32(buf + 4) == (uint32_t)len,
       "word 4 is the frame's own length");
    ok(buf[12] == 0 && buf[13] == 0, "no request noted, so the tag is zero");
    ok(buf[16] == 0x01 && buf[17] == 0x20, "op id echoed little endian");
    ok(buf[20] == 1 && buf[23] == 4, "payload copied");

    ok(fs_msg_parse(buf, len, &v) == 0, "reply round trips");
    ok(v.op_id == 0x2001 && v.data_len == 4, "reply fields");

    /* The header's word 8 acknowledges the request's and the vendor writes the
     * request's word + 1: 0x8023000e -> 0x8023000f, 0x8024000e -> 0x8024000f.
     * Those bytes were logged from the daemon's own write() in
     * _local/evidence/2026-11-13-ccci-daemons/a18-dev5-vendor-fsd.log, so the
     * kernel does not supply this word and a reply that leaves it zero differs
     * from every captured one. */
    fs_msg_note_request(0x8023000Eu, 0u);
    len = fs_msg_build_reply(buf, sizeof buf, 7, 0x2001, payload, sizeof payload);
    ok(len != 0 && lg_ccci_rd32(buf + 8) == 0x8023000Fu,
       "the reply acknowledges the request's sequence word");
    fs_msg_note_request(0, 0);

    ok(fs_msg_build_reply(buf, 19, 7, 1, NULL, 0) == 0,
       "buffer without room for the op refused");
    ok(fs_msg_build_reply(buf, sizeof buf, 7, 1, NULL, 4) == 0,
       "null payload with a length refused");
}

static void test_packet_reply(void)
{
    uint8_t buf[128];
    uint8_t zero[4] = { 0, 0, 0, 0 };
    uint8_t size[4] = { 0x26, 0xCC, 0x01, 0x00 };
    struct fs_packet pk[2];
    struct fs_msg_view v;
    size_t len;

    /* the measured close reply: one packet of four zero bytes */
    pk[0].len = 4; pk[0].data = zero;
    len = fs_reply_packets(buf, sizeof buf, 0x1005, 0x1005, pk, 1);
    ok(len == FS_MSG_HDR + 4 + 4 + 4 + 4, "close reply length");
    ok(lg_ccci_rd32(buf + 4) == (uint32_t)len,
       "a packet reply carries its own length too");
    ok(fs_msg_parse(buf, len, &v) == 0, "close reply parses");
    ok(v.op_id == (0x1005u | 0xFFFF0000u), "close reply ids");
    ok(buf[FS_MSG_HDR] == 0x05 && buf[FS_MSG_HDR + 1] == 0x10,
       "op id little endian with the reply mark");

    fs_msg_note_request(0x8024000Eu, 0u);
    len = fs_reply_packets(buf, sizeof buf, 0x1005, 0x1005, pk, 1);
    ok(len != 0 && lg_ccci_rd32(buf + 8) == 0x8024000Fu,
       "a packet reply carries the same acknowledgement");
    fs_msg_note_request(0, 0);

    /* the measured get-file-size reply: status then size */
    pk[0].len = 4; pk[0].data = zero;
    pk[1].len = 4; pk[1].data = size;
    len = fs_reply_packets(buf, sizeof buf, 0x1009, 0x1009, pk, 2);
    ok(len == FS_MSG_HDR + 4 + 4 + 8 + 8, "size reply length");
    ok(lg_ccci_rd32(buf + 4) == (uint32_t)len, "the length word follows the count");
    ok(buf[FS_MSG_HDR + 4] == 0x02, "packet count is two");

    ok(fs_reply_packets(buf, 20, 1, 1, pk, 2) == 0, "small buffer refused");
    ok(fs_reply_packets(buf, sizeof buf, 1, 1, NULL, 1) == 0,
       "null packet list refused");
    pk[1].data = NULL;
    ok(fs_reply_packets(buf, sizeof buf, 1, 1, pk, 2) == 0,
       "null packet payload refused");
}

/* Header word 12 is the modem's tag and the vendor writes it back unchanged.
 * The modem sets it on a handful of requests only - 1 on the wildcard
 * directory question 0x1012 (asked four times in one healthy vendor boot), 2 on
 * the single 0x101c it asks - and this daemon answered zero on all of them,
 * which is 4,700 of 4,705 replies right and one served op wrong: byte for byte
 * on a pair of boots, frame 223 of
 * _local/evidence/2026-11-15-fsd-reply-diff/vendor.trace is the vendor's
 * 0x1012 answer with 01 00 00 00 at offset 12 where the cell's same frame has
 * 00 00 00 00, and the modem's own request carried 01 00 00 00. */
static void test_reply_tag(void)
{
    uint8_t buf[128];
    uint8_t frame[64];
    uint8_t zero[4] = { 0, 0, 0, 0 };
    struct fs_packet pt[1];
    struct fs_msg_view v;
    size_t len;

    pt[0].len = 4;
    pt[0].data = zero;

    len = fs_reply_packets(buf, sizeof buf, 0, 0x1005, pt, 1);
    ok(len != 0 && lg_ccci_rd32(buf + 12) == 0u,
       "no request noted: a packet reply carries tag zero");

    fs_msg_note_request(0x80D2000Eu, 1u);
    len = fs_reply_packets(buf, sizeof buf, 0, 0x1012, pt, 1);
    ok(len != 0 && lg_ccci_rd32(buf + 12) == 1u,
       "a packet reply echoes the request's tag");
    ok(lg_ccci_rd32(buf + 8) == 0x80D2000Fu,
       "beside the acknowledgement, which is unchanged");
    len = fs_msg_build_reply(buf, sizeof buf, 0, 0x1016, zero, 4);
    ok(len != 0 && lg_ccci_rd32(buf + 12) == 1u, "and so does a plain reply");

    fs_msg_note_request(0x80D3000Eu, 2u);
    len = fs_reply_packets(buf, sizeof buf, 0, 0x101Cu, pt, 1);
    ok(len != 0 && lg_ccci_rd32(buf + 12) == 2u,
       "the tag is a word, not a boolean: 0x101c asks with 2");

    memset(frame, 0, sizeof frame);
    lg_ccci_wr32(frame + 12, 1u);
    lg_ccci_wr32(frame + 16, 0x1012u);
    ok(fs_msg_parse(frame, 24, &v) == 0 && v.reserved == 1u,
       "the parser hands the request's tag to the dispatcher");

    fs_msg_note_request(0, 0);
}

static void test_resolve(void)
{
    char out[128];

    ok(fs_path_resolve("Z:/NVRAM/NVD_DATA/LD6G_004", out, sizeof out) == 0 &&
           !strcmp(out, "/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/LD6G_004"),
       "Z resolves to the nvdata root");
    ok(fs_path_resolve("X:\\LD40_001", out, sizeof out) == 0 &&
           !strcmp(out, "/mnt/vendor/protect_f/md/LD40_001"),
       "X resolves and backslashes become slashes");
    ok(fs_path_resolve("T:/mtk_default/MTK_NWOTA.mcfnwota", out, sizeof out) == 0 &&
           !strcmp(out, "/mnt/vendor/mdota2/mtk_default/MTK_NWOTA.mcfnwota"),
       "T resolves to mdota2");
    ok(fs_path_resolve("Y:\\MTBT_000", out, sizeof out) == 0 &&
           !strcmp(out, "/mnt/vendor/protect_s/md/MTBT_000"),
       "Y resolves to protect_s, where the move destinations land");
    ok(fs_path_resolve("Q:/x", out, sizeof out) == -1, "unknown drive refused");
    ok(fs_path_resolve("no-drive", out, sizeof out) == -1, "no drive refused");
    ok(fs_path_resolve(NULL, out, sizeof out) == -1, "null path refused");
    ok(fs_path_resolve("Z:/NVRAM", out, 8) == -1, "short buffer refused");

    /* The host sees a resolved path, so a traversal component must die here. */
    ok(fs_path_resolve("Z:/../../outside", out, sizeof out) == -1,
       "parent components cannot climb out of a root");
    ok(fs_path_resolve("Z:\\NVRAM\\..\\..\\outside", out, sizeof out) == -1,
       "backslash parent components are refused too");
    ok(fs_path_resolve("Z:./NVRAM", out, sizeof out) == -1,
       "a drive-relative path is not absolute");
    ok(fs_path_resolve("Z:/NVRAM/./NVD_DATA", out, sizeof out) == -1,
       "a dot component is not normalised into a different path");
    ok(fs_path_resolve("Z:/NVRAM/../NVD_DATA", out, sizeof out) == -1,
       "traversal in the middle is refused as well");
    ok(fs_path_resolve_any("Z:/../../outside", out, sizeof out, NULL) == -1,
       "the fallback root search refuses the same path");
    ok(fs_path_resolve("Z:/NVRAM/nv..", out, sizeof out) == 0,
       "two dots inside a filename are an ordinary name");
    ok(fs_path_resolve("Z:/NVRAM//NVD_DATA", out, sizeof out) == 0 &&
           strcmp(out, "/mnt/vendor/nvdata/md/NVRAM/NVD_DATA") == 0,
       "a repeated separator still resolves inside the root");
}

static void test_hostile_packet_length(void)
{
    uint8_t req[64] = {0};
    uint8_t reply[4096];
    struct fs_server srv;
    struct fs_msg_view v;
    size_t rlen;

    fs_server_init(&srv);
    lg_ccci_wr32(req + 16, 0x1010u);       /* get-attributes, one path packet */
    lg_ccci_wr32(req + 20, 1u);
    lg_ccci_wr32(req + 24, 0xFFFFFFFDu);   /* padding used to wrap to zero */
    rlen = fs_serve(&srv, req, 32u, reply, sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, (size_t)rlen, &v) == 0 &&
           lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 0xFFFFFFEDu,
       "a length whose padding wraps is refused before its bytes are read");
    lg_ccci_wr32(req + 24, 0xFFFFFFFFu);
    rlen = fs_serve(&srv, req, 32u, reply, sizeof reply);
    ok(rlen != 0 && lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 0xFFFFFFEDu,
       "0xffffffff is a refused packet length, not an empty packet");
}

/* Build one request frame: header, op id, packet count, then the packets. */
static size_t req_frame(uint8_t *buf, uint32_t slot, uint32_t op,
                        const uint8_t *const *pkt, const uint32_t *len,
                        uint32_t count)
{
    size_t off = FS_MSG_HDR;
    uint32_t i;
    uint32_t j;

    memset(buf, 0, 4096);
    (void)slot;
    lg_ccci_wr32(buf + FS_MSG_HDR, op);
    lg_ccci_wr32(buf + FS_MSG_HDR + 4, count);
    off = FS_MSG_HDR + 8;
    for (i = 0; i < count; i++) {
        uint32_t padded = (len[i] + 3u) & ~3u;

        lg_ccci_wr32(buf + off, len[i]);
        for (j = 0; j < len[i]; j++)
            buf[off + 4 + j] = pkt[i][j];
        off += 4 + padded;
    }
    return off;
}

static void test_serve_dispatch(void)
{
    uint8_t req[4096];
    uint8_t reply[8192];
    struct fs_server srv;
    struct fs_msg_view v;
    uint8_t name[64];
    uint8_t flags[4];
    uint8_t handle[4];
    const uint8_t *pk[2];
    uint32_t ln[2];
    const char *modem = "Q:/nowhere";
    size_t i;
    size_t rlen;
    int op;

    fs_server_init(&srv);
    for (i = 0; i < strlen(modem); i++) {
        name[2 * i] = (uint8_t)modem[i];
        name[2 * i + 1] = 0;
    }
    lg_ccci_wr32(flags, 0x01010000u);

    /* an unknown drive fails closed: the reply carries handle zero */
    pk[0] = name; ln[0] = (uint32_t)(2 * strlen(modem));
    pk[1] = flags; ln[1] = 4;
    rlen = fs_serve(&srv, req, req_frame(req, 0x1001, 0x1001, pk, ln, 2), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0, "open answered");
    ok(v.op_id == (0x1001u | 0xFFFF0000u), "open reply op id");
    /* -19, not -9: no FsRootDir holds this path, which is the vendor's
     * "Open: [error]file path not find" arm (FUN_00408554) */
    ok(reply[FS_MSG_HDR + 12] == 0xED && reply[FS_MSG_HDR + 15] == 0xFF,
       "a path no root holds answers the vendor's -19");
    ok(srv.served == 1 && srv.failed == 0, "server counts a served request");

    /* close and size on a handle that was never opened stay consistent */
    lg_ccci_wr32(handle, 1);
    pk[0] = handle; ln[0] = 4;
    rlen = fs_serve(&srv, req, req_frame(req, 0x1005, 0x1005, pk, ln, 1), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 && v.op_id == 0xFFFF1005u,
       "close answered");

    rlen = fs_serve(&srv, req, req_frame(req, 0x1009, 0x1009, pk, ln, 1), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0, "size answered");
    ok(reply[FS_MSG_HDR + 4] == 0x02, "size reply carries two packets");
    ok(reply[FS_MSG_HDR + 12] == 0xFF,
       "size on a dead handle reports the failure status");

    /* an unknown op is answered with the failure word, never dropped: silence
     * is what wedges the modem's file client */
    {
        uint32_t failed_before = srv.failed;

        rlen = fs_serve(&srv, req, req_frame(req, 0x1001, 0x7777, pk, ln, 1),
                        reply, sizeof reply);
        ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
               v.op_id == 0xFFFF7777u,
           "unknown op is answered");
        ok(reply[FS_MSG_HDR + 12] == 0xFE,
           "unknown op answers the vendor's -2, not the file-error -9");
        ok(srv.failed == failed_before + 1, "unknown op is counted as failed");
    }

    /* A frame whose count word is not a count is still a short frame, and a
     * short frame is the last part of a record - so it is answered, whatever
     * its payload turns out to be. Round fifty-four found the silence (the 128
     * unanswered frames of one vendor boot), round fifty-five found what it is
     * keyed on: the 128 are exactly the frames that fill the 3,476-byte wire
     * frame, and every shorter one is answered. A daemon that also goes silent
     * for a malformed payload holds the modem's queue open instead, and the
     * modem waits without a timeout - that is the md1:3 of 2026-11-15. */
    {
        uint8_t loose[64];

        memset(loose, 0, sizeof loose);
        lg_ccci_wr32(loose + 16, 0x1004u);
        lg_ccci_wr32(loose + 20, 0x12345678u); /* text where a count belongs */
        memset(loose + 24, 'x', 16);
        rlen = fs_serve(&srv, loose, 40, reply, sizeof reply);
        ok(rlen != 0,
           "a short frame is answered whatever its payload reads as");
    }

    /* a composite read of a path no root holds is answered empty */
    {
        uint8_t par[40];

        memset(par, 0, sizeof par);
        par[0] = 0x11; /* the map word the reply has to echo */
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        pk[1] = par;
        ln[1] = 40;
        rlen = fs_serve(&srv, req, req_frame(req, 0x1022, 0x1022, pk, ln, 2),
                        reply, sizeof reply);
        ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
               v.op_id == 0xFFFF1022u,
           "composite read of an unresolvable path is answered");
        ok(reply[FS_MSG_HDR + 8 + 4] == 0x11, "the map word is echoed back");
    }

    /* every measured op id has a handler: none of them is silently unknown */
    for (op = 0; op < 8; op++) {
        static const uint32_t ops[8] = { 0x1001, 0x1002, 0x1004, 0x1005,
                                         0x1009, 0x100c, 0x1022, 0x1024 };

        ok(strcmp(fs_op_name(ops[op]), "unknown") != 0,
           "op id has a name in the table");
    }
}

/* The split notice exists to tell "the port is idle" apart from "half a frame
 * is in hand and the rest has not arrived", which look identical from outside
 * the read loop. It must fire once, with both counts, and only when short. */
static int frag_calls;
static size_t frag_got;
static uint32_t frag_want;

static void count_frag(size_t got, uint32_t want)
{
    frag_calls++;
    frag_got = got;
    frag_want = want;
}

/* One 3328-byte frame is the size the modem actually sends on ccci_fs (a
 * debug-log write, measured 2026-11-12). The driver copies only as much as the
 * caller asked for and leaves the rest of the skb queued (port_proxy.c:527-552),
 * so the reader has to reassemble by the header's length, never by what one
 * read returned. */
/* 0x1011 is the open carrying a token (FUN_00401af0 case 0x1011): the same
 * helper as 0x1001, then a second reply element of fixed length 8 taken from
 * the request's own third packet. The modem never sent it on any boot we have
 * traced, so the contract here is decompiled, not measured - which is why the
 * shape is asserted instead of assumed: [4-byte result][8-byte echo]. */
static void test_open_echo(void)
{
    struct fs_server srv;
    static uint8_t req[65536];
    static uint8_t reply[65536];
    struct fs_msg_view v;
    uint8_t name[64];
    uint8_t flags[4];
    uint8_t token[8];
    const uint8_t *pk[3];
    uint32_t ln[3];
    const char *modem = "Q:/nowhere";
    size_t i;
    size_t rlen;

    fs_server_init(&srv);
    for (i = 0; i < strlen(modem); i++) {
        name[2 * i] = (uint8_t)modem[i];
        name[2 * i + 1] = 0;
    }
    lg_ccci_wr32(flags, 0);
    for (i = 0; i < 8; i++)
        token[i] = (uint8_t)(0xA0u + i);
    pk[0] = name; ln[0] = (uint32_t)(2 * strlen(modem));
    pk[1] = flags; ln[1] = 4;
    pk[2] = token; ln[2] = 8;

    rlen = fs_serve(&srv, req, req_frame(req, 0x1011, 0x1011, pk, ln, 3),
                    reply, sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0, "open-echo answered");
    ok(v.op_id == (0x1011u | 0xFFFF0000u), "open-echo reply carries its own op id");
    ok(reply[FS_MSG_HDR + 4] == 0x02, "open-echo replies two packets");
    ok(reply[FS_MSG_HDR + 12] == 0xED,
       "a path no root holds answers the vendor's -19, with the echo intact");
    ok(memcmp(reply + FS_MSG_HDR + 20, token, 8) == 0,
       "the token comes back unchanged, after the result");

    /* a short token keeps the shape: eight bytes, zero-filled */
    pk[2] = token; ln[2] = 3;
    rlen = fs_serve(&srv, req, req_frame(req, 0x1011, 0x1011, pk, ln, 3),
                    reply, sizeof reply);
    ok(rlen != 0 && reply[FS_MSG_HDR + 4] == 0x02,
       "a three-byte token is still answered with two packets");
    ok(reply[FS_MSG_HDR + 20] == 0xA0 && reply[FS_MSG_HDR + 23] == 0 &&
       reply[FS_MSG_HDR + 27] == 0,
       "and the element is eight bytes with the tail zero-filled");
}

/* --roots puts every FsRootDir under one directory, so a recorded trace can be
 * replayed against a fixture tree. The default must stay the device's real
 * roots: a bench hook that is not cleared is a daemon writing into /tmp on the
 * device. */
static void test_root_prefix(void)
{
    char out[256];

    fs_path_set_prefix(NULL);
    ok(fs_path_resolve("Z:\\NVRAM", out, sizeof out) == 0 &&
           strcmp(out, "/mnt/vendor/nvdata/md/NVRAM") == 0,
       "by default a Z: path lands in the vendor's first root");
    fs_path_set_prefix("/tmp/bench");
    ok(fs_path_resolve("Z:\\NVRAM", out, sizeof out) == 0 &&
           strcmp(out, "/tmp/bench/mnt/vendor/nvdata/md/NVRAM") == 0,
       "and under --roots it lands in the bench instead");
    fs_path_set_prefix(NULL);
    ok(fs_path_resolve("Z:\\NVRAM", out, sizeof out) == 0 &&
           strcmp(out, "/mnt/vendor/nvdata/md/NVRAM") == 0,
       "clearing the prefix restores the real roots");
}

/* 0x1007 CreateDir. The drive table is the vendor's own, in its index order:
 * Z X Y W V U T S R, nine rows, 0xf554 and 0x20018 in ccci_fsd. Before this
 * round only Z X Y T existed here, so an open on V: (md_cmn), W:/R: (firmware)
 * or U: (mdlpm) failed closed - and the op itself answered -2, which on this
 * board meant the modem's "S:\mdota" got a refusal twice every boot. */
static void test_create_dir(void)
{
    uint8_t req[4096];
    uint8_t reply[8192];
    struct fs_server srv;
    struct fs_msg_view v;
    uint8_t name[128];
    const uint8_t *pk[1];
    uint32_t ln[1];
    struct stat st;
    size_t rlen;
    size_t i;

    ok(fs_root_count() == 9, "the root table has nine rows, as the vendor's does");
    ok(fs_root_drive(0) == 'Z' && fs_root_drive(1) == 'X' &&
           fs_root_drive(2) == 'Y' && fs_root_drive(3) == 'W' &&
           fs_root_drive(4) == 'V' && fs_root_drive(5) == 'U' &&
           fs_root_drive(6) == 'T' && fs_root_drive(7) == 'S' &&
           fs_root_drive(8) == 'R',
       "the drives are Z X Y W V U T S R, in the vendor's index order");
    ok(strcmp(fs_root_at(3), "/vendor/firmware") == 0, "W: is /vendor/firmware");
    ok(strcmp(fs_root_at(7), "/mnt/vendor") == 0, "S: is /mnt/vendor");
    ok(strcmp(fs_root_at(8), "/vendor/etc/md") == 0,
       "R: is /vendor/etc/md, not the /vendor/ this table used to claim");
    ok(fs_root_at(9) == NULL && fs_root_drive(9) == '\0',
       "past the last row there is no root");

    fs_server_init(&srv);
    fs_path_set_prefix("/tmp/lg6151m-mdfs-cd");
    (void)mkdir("/tmp/lg6151m-mdfs-cd", 0770);
    (void)mkdir("/tmp/lg6151m-mdfs-cd/mnt", 0770);
    (void)mkdir("/tmp/lg6151m-mdfs-cd/mnt/vendor", 0770);
    (void)mkdir("/tmp/lg6151m-mdfs-cd/mnt/vendor/nvdata", 0770);
    (void)mkdir("/tmp/lg6151m-mdfs-cd/mnt/vendor/nvdata/md", 0770);

    /* "S:\mdota" - what the modem asks for twice a boot */
    {
        const char *modem = "S:\\mdota";

        for (i = 0; i < strlen(modem); i++) {
            name[2 * i] = (uint8_t)modem[i];
            name[2 * i + 1] = 0;
        }
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1007, pk, ln, 1), reply,
                        sizeof reply);
        ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
               v.op_id == 0xFFFF1007u,
           "createdir is answered, not refused");
        ok(reply[FS_MSG_HDR + 4] == 1, "createdir answers one packet");
        ok(reply[FS_MSG_HDR + 12] == 0 && reply[FS_MSG_HDR + 15] == 0,
           "createdir answers 0 when the directory is made");
        ok(stat("/tmp/lg6151m-mdfs-cd/mnt/vendor/mdota", &st) == 0 && S_ISDIR(st.st_mode),
           "S:\\mdota made /mnt/vendor/mdota");

        rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1007, pk, ln, 1), reply,
                        sizeof reply);
        ok(rlen != 0 && reply[FS_MSG_HDR + 12] == 0xEE &&
               reply[FS_MSG_HDR + 15] == 0xFF,
           "a directory that is already there answers the errno table's -18");
    }

    /* a ".." pair ends the name where it starts, the vendor's converter arm */
    {
        const char *modem = "Z:\\nv..x";

        for (i = 0; i < strlen(modem); i++) {
            name[2 * i] = (uint8_t)modem[i];
            name[2 * i + 1] = 0;
        }
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1007, pk, ln, 1), reply,
                        sizeof reply);
        ok(rlen != 0 && reply[FS_MSG_HDR + 12] == 0,
           "a relative path is cut, not refused");
        ok(stat("/tmp/lg6151m-mdfs-cd/mnt/vendor/nvdata/md/nv..", &st) == 0,
           "and the directory made is the cut name");
    }

    /* U: is /mnt/vendor/mdlpm, and the vendor makes that row first */
    {
        const char *modem = "U:\\sub";

        for (i = 0; i < strlen(modem); i++) {
            name[2 * i] = (uint8_t)modem[i];
            name[2 * i + 1] = 0;
        }
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1007, pk, ln, 1), reply,
                        sizeof reply);
        ok(rlen != 0 && reply[FS_MSG_HDR + 12] == 0, "U:\\sub answers 0");
        ok(stat("/tmp/lg6151m-mdfs-cd/mnt/vendor/mdlpm", &st) == 0 && S_ISDIR(st.st_mode),
           "U: brings its own root into being first");
        ok(stat("/tmp/lg6151m-mdfs-cd/mnt/vendor/mdlpm/sub", &st) == 0,
           "and then the directory under it");
    }

    /* 0x1008 RemoveDir: the sibling, and the asymmetry the vendor has - it
     * checks the converter, so a ".." pair answers -16 here where CreateDir
     * carried on with the cut name. */
    {
        const char *modem = "S:\\mdota";

        for (i = 0; i < strlen(modem); i++) {
            name[2 * i] = (uint8_t)modem[i];
            name[2 * i + 1] = 0;
        }
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1008, pk, ln, 1), reply,
                        sizeof reply);
        ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
               v.op_id == 0xFFFF1008u,
           "removedir is answered");
        ok(reply[FS_MSG_HDR + 12] == 0,
           "removedir answers 0 and removes what createdir made");
        ok(stat("/tmp/lg6151m-mdfs-cd/mnt/vendor/mdota", &st) != 0,
           "and the directory is gone");

        rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1008, pk, ln, 1), reply,
                        sizeof reply);
        ok(rlen != 0 && reply[FS_MSG_HDR + 12] == 0xF7 &&
               reply[FS_MSG_HDR + 15] == 0xFF,
           "removing it twice answers the errno table's -9 (ENOENT)");

        modem = "Z:\\back..up";
        for (i = 0; i < strlen(modem); i++) {
            name[2 * i] = (uint8_t)modem[i];
            name[2 * i + 1] = 0;
        }
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1008, pk, ln, 1), reply,
                        sizeof reply);
        ok(rlen != 0 && reply[FS_MSG_HDR + 12] == 0xF0 &&
               reply[FS_MSG_HDR + 15] == 0xFF,
           "a relative path answers -16 here, not the cut name");
    }

    /* a drive no row holds: -19, the vendor's "file path not find" */
    {
        const char *modem = "Q:\\nowhere";

        for (i = 0; i < strlen(modem); i++) {
            name[2 * i] = (uint8_t)modem[i];
            name[2 * i + 1] = 0;
        }
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1007, pk, ln, 1), reply,
                        sizeof reply);
        ok(rlen != 0 && reply[FS_MSG_HDR + 12] == 0xED &&
               reply[FS_MSG_HDR + 15] == 0xFF,
           "a path no row holds answers -19, as open does");
    }

    fs_path_set_prefix(NULL);
    (void)rmdir("/tmp/lg6151m-mdfs-cd/mnt/vendor/mdlpm/sub");
    (void)rmdir("/tmp/lg6151m-mdfs-cd/mnt/vendor/mdlpm");
    (void)rmdir("/tmp/lg6151m-mdfs-cd/mnt/vendor/mdota");
    (void)rmdir("/tmp/lg6151m-mdfs-cd/mnt/vendor/nvdata/md/nv..");
    (void)rmdir("/tmp/lg6151m-mdfs-cd/mnt/vendor/nvdata/md");
    (void)rmdir("/tmp/lg6151m-mdfs-cd/mnt/vendor/nvdata");
    (void)rmdir("/tmp/lg6151m-mdfs-cd/mnt/vendor");
    (void)rmdir("/tmp/lg6151m-mdfs-cd/mnt");
    (void)rmdir("/tmp/lg6151m-mdfs-cd");
}

/* The wakeup/init op is served, so its answer is a contract, not a detail:
 * the vendor's case 0x1016 sets its one reply word to 1. This daemon sent 0
 * until 2026-11-14 and nothing in the suite noticed. */
static void test_wakeup_answer(void)
{
    struct fs_server srv;
    static uint8_t req[4096];
    static uint8_t reply[4096];
    struct fs_msg_view v;
    size_t rlen;

    fs_server_init(&srv);
    rlen = fs_serve(&srv, req, req_frame(req, 0x1016, 0x1016, NULL, NULL, 0),
                    reply, sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           v.op_id == 0xFFFF1016u,
       "the wakeup is answered");
    ok(reply[FS_MSG_HDR + 12] == 0x01 && reply[FS_MSG_HDR + 13] == 0x00,
       "with the vendor's word: 1");
}

static void test_frame_read(void)
{
    uint8_t frame[3328];
    uint8_t out[3328];
    int p[2];
    ssize_t n;

    memset(frame, 0, sizeof frame);
    lg_ccci_wr32(frame + 4, (uint32_t)sizeof frame); /* data[1]: frame length */
    lg_ccci_wr32(frame + 8, 0x8026000eu);
    lg_ccci_wr32(frame + 16, 0x1004u);
    frame[sizeof frame - 1] = 0x5A;

    frag_calls = 0;
    ccci_frame_frag_hook = count_frag;
    ok(pipe(p) == 0, "pipe");
    ok(write(p[1], frame, sizeof frame) == (ssize_t)sizeof frame, "frame queued");
    close(p[1]);
    n = ccci_frame_read(p[0], out, sizeof out);
    ok(n == (ssize_t)sizeof frame, "whole frame returned");
    ok(frag_calls == 0, "a whole frame raises no split notice");
    ok(lg_ccci_rd32(out + 16) == 0x1004u && out[sizeof out - 1] == 0x5A,
       "frame bytes intact");
    close(p[0]);

    ok(pipe(p) == 0, "pipe");
    ok(write(p[1], frame, sizeof frame) == (ssize_t)sizeof frame, "frame queued");
    close(p[1]);
    ok(ccci_frame_read(p[0], out, 2048) == -1, "a frame larger than cap is refused");
    close(p[0]);

    ok(pipe(p) == 0, "pipe");
    ok(write(p[1], frame, 2048) == 2048, "head of a frame queued");
    close(p[1]);
    frag_calls = 0;
    ok(ccci_frame_read(p[0], out, sizeof out) == 2048,
       "a port that closes mid-frame reports the head, not a whole frame");
    ok(frag_calls == 1, "a split frame raises one notice");
    ok(frag_got == 2048 && frag_want == 3328u,
       "the notice carries the bytes in hand and the bytes asked for");
    ccci_frame_frag_hook = NULL;
    close(p[0]);

    ok(pipe(p) == 0, "pipe");
    close(p[1]);
    ok(ccci_frame_read(p[0], out, sizeof out) == 0, "empty port is end of file");
    close(p[0]);

    ok(ccci_frame_read(-1, NULL, 0) == -1, "null buffer refused");
}

/* The two NVRAM views are separate mounts, so the modem's move is EXDEV and
 * the daemon has to move the bytes itself. Measured: X:\MC00_007 ->
 * Y:\MC00_007 answered 0 from the vendor and 0xFF from a rename-only daemon,
 * and the modem then died in nvram_lid_access. */
/* The block the modem actually sends for a composite read of Z:\BITMAP: flag
 * at word 3, offset at word 5, whence at word 6 and the record length at word 8.
 * Reading the length one word early made a 1,932-byte record answer 640 bytes,
 * and the modem's own trace flagged it: "CMPT_R 25:25,read len(exp/r):640:1932".
 */
/* The bulk read is a split stream, not one frame per part: the packet list is
 * one logical buffer cut into 3,456-byte chunks, every frame carrying
 * data0 = op|0xffff0000 with bit 31 while more follows, data1 = chunk + 20, the
 * op word again at +16 and the chunk at +20. Those numbers come from the vendor
 * daemon (FS_PreparePktEx 0x40ae3c and its chunk loop 0x40af78) and from its own
 * wire capture: 3,476 x4 then 2,604 for a 16,384-byte read. */
/* A 0x1004 continuation: [header][op][raw bytes]. There is no count word - the
 * first four data bytes only read as a length by accident, and skipping them
 * (or a "reserved word" before them) cut the head off every trace line this
 * daemon wrote (measured 2026-11-14, see fs_serve.c). A short frame is the
 * last part of a record, so it is answered (round fifty-five: of the vendor's
 * 137 0x1004 frames the 67 full ones are silent and all 70 shorter ones are
 * answered); what a frame that fills the wire does is
 * test_part_filling_the_wire_is_held. */
/* A hand-planted slot has to carry its path: the daemon verifies a descriptor
 * against the path recorded for it (fd_names_path), so a slot without one is
 * stale by construction and its handle is dropped. */
static void plant_slot(struct fs_server *s, int fd, uint32_t h, const char *path)
{
    s->fd[0] = fd;
    s->hval[0] = h;
    snprintf(s->path[0], sizeof s->path[0], "%s", path);
}

static void test_write_continuation(void)
{
    static uint8_t req[64];
    static uint8_t reply[1024];
    struct fs_server s;
    char buf[64];
    int fd;
    ssize_t n;

    memset(buf, 0, sizeof buf);
    fd = open("/tmp/lg6151m-mdfs-cont.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "temp file for the continuation");
    fs_server_init(&s);
    plant_slot(&s, fd, 7u, "/tmp/lg6151m-mdfs-cont.bin");
    s.last_handle = 7u;   /* a continuation carries no handle of its own */
    snprintf(s.path[0], sizeof s.path[0], "%s", "/tmp/lg6151m-mdfs-cont.bin");

    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 16, 0x1004u);
    memset(req + 20, 0x41, 44);      /* 44 bytes of payload: no count word */
    ok(fs_serve_emit(&s, req, 64u, reply, sizeof reply, NULL, NULL) != 0,
       "a continuation that ends short of the wire is answered");
    n = lseek(fd, 0, SEEK_CUR);
    ok(n == 44, "every payload byte after the op word is written");
    ok(lseek(fd, 0, SEEK_SET) == 0 && read(fd, buf, 4) == 4 &&
       buf[0] == 'A' && buf[3] == 'A',
       "the first byte written is the first payload byte");
    close(fd);
    s.fd[0] = -1;
    unlink("/tmp/lg6151m-mdfs-cont.bin");
}

/* A 0x1004 write whose data does not fit one frame: the first part is
 * [count 3][len 4][handle][len 4][offset][len declared][data ...] with the data
 * clipped by the frame edge, and the rest follows as a continuation. Measured
 * on 2026-11-14 in every trace append of 3,724 bytes: the three-packet shape
 * was read as [data][declared length], the declared length came out 0, and both
 * parts were dropped while the reply said "0 written" - 32 of those a boot, the
 * modem's own trace losing whole lines. */
static void test_write_first_part_clipped(void)
{
    static uint8_t req[FS_WIRE_CHUNK + 20u];
    static uint8_t reply[1024];
    struct fs_server s;
    int fd;
    ssize_t n;

    fd = open("/tmp/lg6151m-mdfs-clip.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "temp file for a clipped first part");
    fs_server_init(&s);
    plant_slot(&s, fd, 7u, "/tmp/lg6151m-mdfs-clip.bin");
    snprintf(s.path[0], sizeof s.path[0], "%s", "/tmp/lg6151m-mdfs-clip.bin");

    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 8, 0x8000200eu);  /* this part's sequence word */
    lg_ccci_wr32(req + 16, 0x1004u);
    lg_ccci_wr32(req + 20, 3u);      /* one frame of a longer write */
    lg_ccci_wr32(req + 24, 4u);
    lg_ccci_wr32(req + 28, 7u);      /* the handle this part continues */
    lg_ccci_wr32(req + 32, 3660u);   /* the record's declared length */
    memset(req + 36, 'B', sizeof req - 36u); /* every byte the frame can carry */
    memset(reply, 0, sizeof reply);
    /* Not answered: the part fills the wire frame, and the vendor leaves every
     * part that does - all 67 of its 3,476-byte 0x1004 frames (round
     * fifty-five). Answering it as well puts one extra frame in the modem's
     * reply queue per record that spans frames, and the modem reads answers in
     * request order, so every later answer lands on the request before it -
     * which is the branch this daemon searched for from round forty-four. */
    ok(fs_serve_emit(&s, req, sizeof req, reply, sizeof reply, NULL, NULL) == 0,
       "a part that fills the wire frame is not answered");
    n = lseek(fd, 0, SEEK_CUR);
    ok(n == (ssize_t)(FS_WIRE_CHUNK - 16u),
       "the bytes that fit the frame are written");

    /* the rest of the same write: [op][raw bytes], no handle, no count word,
     * and a sequence word of its own */
    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 8, 0x80002010u);
    lg_ccci_wr32(req + 16, 0x1004u);
    memset(req + 20, 'C', 44);
    ok(fs_serve_emit(&s, req, 64u, reply, sizeof reply, NULL, NULL) != 0,
       "and its continuation, which completes the record, is answered");
    /* One answer per record, and it is the last part's: the sequence word it
     * acknowledges is the continuation's, not the first part's. That is why the
     * number it carries is the record's total - by the time it is sent the
     * record really is complete (measured 2026-11-15, E57). */
    ok(lg_ccci_rd32(reply + 8) == 0x80002011u,
       "the answer acknowledges the last part's sequence word");
    ok(lg_ccci_rd32(reply + 16) == 0xFFFF1004u &&
       lg_ccci_rd32(reply + 36) == 3660u,
       "and it counts the record's declared length");
    n = lseek(fd, 0, SEEK_END);
    ok(n == (ssize_t)(FS_WIRE_CHUNK - 16u + 44u),
       "and every byte that arrived is on disk");
    {
        char head4[4] = { 0, 0, 0, 0 };

        ok(lseek(fd, 0, SEEK_SET) == 0 && read(fd, head4, 4) == 4 &&
           head4[0] == 'B',
           "and its first byte is still the first byte delivered");
    }

    close(fd);
    s.fd[0] = -1;
    unlink("/tmp/lg6151m-mdfs-clip.bin");
}

/* A record that spans frames is answered once - on its last part, which is the
 * part that does not fill the wire - and a part that fills the wire is answered
 * by nothing. Measured twice (rounds fifty-four and fifty-five): over one whole
 * vendor boot (_local/evidence/2026-11-15-fsd-ack-census) of the file service's
 * 2,596 request frames 128 get no answer, and they are exactly the frames that
 * are a full 3,476-byte frame - 67 of the 137 0x1004 ones and 61 of the 160
 * 0x1024 ones - while all 70 and all 99 shorter ones are answered, with no
 * exception in either direction (an_fsack7.py). Both ops follow it, and a
 * 0x1004 record is the one a trace append takes. */
static void test_part_filling_the_wire_is_held(void)
{
    static uint8_t req[FS_WIRE_CHUNK + 20u];
    static uint8_t reply[1024];
    struct fs_server s;
    ssize_t n;
    int fd;

    fd = open("/tmp/lg6151m-mdfs-once.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "temp file for the once-answered record");
    fs_server_init(&s);
    plant_slot(&s, fd, 7u, "/tmp/lg6151m-mdfs-once.bin");
    s.last_handle = 7u;
    snprintf(s.path[0], sizeof s.path[0], "%s", "/tmp/lg6151m-mdfs-once.bin");

    /* 0x1004: a full frame of a record that declares 3,660 bytes */
    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 8, 0x8000300eu);
    lg_ccci_wr32(req + 16, 0x1004u);
    lg_ccci_wr32(req + 20, 3u);
    lg_ccci_wr32(req + 24, 4u);
    lg_ccci_wr32(req + 28, 7u);
    lg_ccci_wr32(req + 32, 3660u);
    memset(req + 36, 'D', sizeof req - 36u);
    memset(reply, 0, sizeof reply);
    ok(fs_serve_emit(&s, req, sizeof req, reply, sizeof reply, NULL, NULL) == 0,
       "a 0x1004 part that fills the wire frame is not answered");

    /* the short part that ends the record: its ack belongs here */
    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 8, 0x80003010u);
    lg_ccci_wr32(req + 16, 0x1004u);
    memset(req + 20, 'E', 44);
    ok(fs_serve_emit(&s, req, 64u, reply, sizeof reply, NULL, NULL) != 0,
       "the short part that ends the 0x1004 record is answered");
    ok(lg_ccci_rd32(reply + 8) == 0x80003011u,
       "with its own sequence word, not the full frame's");
    ok(lg_ccci_rd32(reply + 36) == 3660u,
       "and the length of the whole record");
    n = lseek(fd, 0, SEEK_END);
    ok(n == (ssize_t)(FS_WIRE_CHUNK - 16u + 44u),
       "the record is every byte that arrived");

    close(fd);
    s.fd[0] = -1;
    unlink("/tmp/lg6151m-mdfs-once.bin");

    /* 0x1024 follows the same rule. Here the parts after the head carry no
     * parameters at all, which is how the 16,384-byte records of the capture
     * arrive after their first part. */
    fd = open("/tmp/lg6151m-mdfs-once2.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "temp file for the once-answered composite record");
    fs_server_init(&s);
    plant_slot(&s, fd, 7u, "/tmp/lg6151m-mdfs-once2.bin");
    s.last_handle = 7u;
    snprintf(s.path[0], sizeof s.path[0], "%s", "/tmp/lg6151m-mdfs-once2.bin");

    /* [count 3][name len 0][params len 44][params][data length][the data] */
    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 8, 0x8000400eu);
    lg_ccci_wr32(req + 16, 0x1024u);
    lg_ccci_wr32(req + 20, 3u);
    lg_ccci_wr32(req + 24, 0u);                /* no name: write to the handle */
    lg_ccci_wr32(req + 28, 44u);               /* the write block's length */
    lg_ccci_wr32(req + 32, 0x20u);             /* write data, no seek */
    lg_ccci_wr32(req + 32 + 28, 3660u);        /* the record's declared length */
    lg_ccci_wr32(req + 32 + 32, 0xFFFFFFFFu);  /* the handle it names */
    /* the data packet declares the record's length, which is more than the
     * frame carries - that clip is what makes it a part of a record and sends
     * it down the loose path instead of the single-frame one */
    lg_ccci_wr32(req + 32 + 44, 3660u);
    memset(req + 32 + 48, 'G', FS_WIRE_CHUNK - 60u);
    memset(reply, 0, sizeof reply);
    ok(fs_serve_emit(&s, req, sizeof req, reply, sizeof reply, NULL, NULL) == 0,
       "a 0x1024 part that fills the wire frame is not answered");

    /* [op][a zero word][the bytes that end the record] */
    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 8, 0x80004010u);
    lg_ccci_wr32(req + 16, 0x1024u);
    memset(req + 20, 0, 8);
    memset(req + 28, 'H', 32);
    ok(fs_serve_emit(&s, req, 60u, reply, sizeof reply, NULL, NULL) != 0,
       "the short part that ends the 0x1024 record is answered");
    ok(lg_ccci_rd32(reply + 8) == 0x80004011u,
       "with its own sequence word");
    /* the ack echoes the record's declared length, not the bytes that arrived:
     * the vendor answers 16,384 to a 16,384-byte record that arrives as 16,356
     * (an_fsack7.py, six such records in one boot) */
    ok(lg_ccci_rd32(reply + 48) == 3660u,
       "and it echoes the record's declared length");
    /* the closing part contributes its two framing words and its 32 bytes: a
     * record's declared length counts them, eight per continuation (16,384 =
     * 16,352 + four of them, and MC04_010's 43,968 = 43,880 + eleven) */
    n = lseek(fd, 0, SEEK_END);
    ok(n == (ssize_t)(FS_WIRE_CHUNK - 60u + 40u),
       "the composite record is every byte that arrived, words included");

    /* a short part after the record is complete is another record's last part,
     * so it is answered too: the rule is the frame's size, not a flag the
     * record leaves behind (the census holds no such frame, so this is the rule
     * applied rather than a measured case) */
    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 8, 0x80004012u);
    lg_ccci_wr32(req + 16, 0x1024u);
    memset(req + 20, 0, 8);
    memset(req + 28, 'I', 32);
    memset(reply, 0, sizeof reply);
    ok(fs_serve_emit(&s, req, 60u, reply, sizeof reply, NULL, NULL) != 0,
       "a short 0x1024 part after the record is answered as a last part");

    close(fd);
    s.fd[0] = -1;
    unlink("/tmp/lg6151m-mdfs-once2.bin");
}

/* A 0x1024 continuation whose head word reads 0xffffffff: the record's own
 * four bytes, not a count (measured 2026-11-16 at offset 3,340 of
 * Z:/NVRAM/NVD_DATA/NL0V_000, where the vendor's copy of the file holds
 * exactly those bytes). Two defects met here. The packet walk used to take the
 * word as a length, wrap `(0xffffffff + 3) & ~3` to 0, advance four bytes, read
 * the fill as a parameter block and honour offset 0xffffffff - a 2,660-byte
 * write at 4 GiB that left a 4.3 GB sparse record, answered a record length of
 * 4 GiB, filled the 56 MB NVRAM partition with holes and asserted the modem.
 * And because any count of three or more was "a packet list", this frame was
 * walked, failed, and dropped, so the record lost every byte after its first
 * part. A list is three to eight packets and nothing else; anything wider is a
 * continuation, and a continuation's payload is the record's. The walk still
 * refuses a packet length it cannot honour, so no frame can seek to 4 GiB. It
 * is answered because it is a short frame and a short frame is a record's last
 * part (round fifty-five; silence is reserved for the parts that fill the
 * wire, and this one carries 44 bytes). */
static void test_continuation_without_zero_word(void)
{
    static uint8_t req[64];
    static uint8_t reply[1024];
    struct fs_server s;
    size_t i;
    int magic = 0;
    int fd;

    fd = open("/tmp/lg6151m-mdfs-ff.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "temp file for the lost-zero continuation");
    fs_server_init(&s);
    plant_slot(&s, fd, 7u, "/tmp/lg6151m-mdfs-ff.bin");
    s.last_handle = 7u;

    memset(req, 0xFF, sizeof req);
    memset(req, 0, 16);
    lg_ccci_wr32(req + 16, 0x1024u);
    memset(reply, 0, sizeof reply);
    ok(fs_serve_emit(&s, req, 64u, reply, sizeof reply, NULL, NULL) != 0,
       "a short continuation is answered even with its zero word lost");
    ok(lseek(fd, 0, SEEK_END) == (ssize_t)(sizeof req - 20u),
       "its payload is written where the record ends, not at 4 GiB");
    for (i = 0; i + 4u <= sizeof reply; i += 4u) {
        if (lg_ccci_rd32(reply + i) == 0xFFFFFFFFu)
            magic = 1;
    }
    ok(!magic, "the reply carries no 4 GiB record length");
    close(fd);
    s.fd[0] = -1;
    unlink("/tmp/lg6151m-mdfs-ff.bin");
}


/* A composite record's continuation is [count=0][zero word][record bytes] and
 * the whole of it is the record's: a head declares 16,384 where its five parts
 * carry 16,352, and MC04_010 declares 43,968 where its fourteen parts carry
 * 43,880 - eight bytes per continuation, which is exactly the two framing words
 * a part leads with. Skipping them (the rule until 2026-11-15) ended the record
 * 88 bytes early and put its trailer where the modem's read-back does not look
 * for it, so the record was rejected with its own read-data failure. */
static void test_cmpt_continuation_writes_its_framing_words(void)
{
    static uint8_t req[64];
    static uint8_t reply[1024];
    struct fs_server s;
    uint8_t got[64];
    ssize_t n;
    int fd;

    fd = open("/tmp/lg6151m-mdfs-cmpt-cont.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "temp file for the composite continuation");
    fs_server_init(&s);
    plant_slot(&s, fd, 7u, "/tmp/lg6151m-mdfs-cmpt-cont.bin");
    s.last_handle = 7u;

    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 4, (uint32_t)sizeof req);
    lg_ccci_wr32(req + 16, 0x1024u); /* op, then count 0 and the zero word */
    memset(req + 28, 0xA5, 36);
    memset(reply, 0, sizeof reply);
    (void)fs_serve_emit(&s, req, sizeof req, reply, sizeof reply, NULL, NULL);
    ok(lseek(fd, 0, SEEK_SET) == 0, "rewind the record file");
    n = read(fd, got, sizeof got);
    ok(n == 44, "the part writes its two framing words and its 36 bytes");
    ok(n >= 4 && got[0] == 0u && got[1] == 0u && got[2] == 0u && got[3] == 0u,
       "the count word leads the part and is written with it");
    ok(n >= 8 && got[7] == 0u, "the zero word is written with it");
    ok(n >= 44 && got[8] == 0xA5u && got[43] == 0xA5u,
       "the record bytes follow at their own offset");
    close(fd);
    s.fd[0] = -1;
    unlink("/tmp/lg6151m-mdfs-cmpt-cont.bin");
}

/* A composite continuation whose head word is not zero carries the record's
 * own bytes from the op word on: measured 2026-11-16 on Z:/NVRAM/NVD_DATA/
 * NL0V_000, whose second part begins 0xffffffff - the four bytes the vendor's
 * copy holds at offset 3,340, exactly where the first part ended. The rule
 * before this wrote only the parts whose head word happened to be zero, so a
 * record lost every byte after its first part and the modem's checksum failed
 * ([ID:0xE04A]) on every boot. */
static void test_cont_head_word_is_payload(void)
{
    static uint8_t req[60];
    static uint8_t reply[1024];
    struct fs_server s;
    uint8_t got[64];
    ssize_t n;
    int fd;

    fd = open("/tmp/lg6151m-mdfs-cont-head.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "temp file for a continuation's head word");
    fs_server_init(&s);
    plant_slot(&s, fd, 7u, "/tmp/lg6151m-mdfs-cont-head.bin");
    s.last_handle = 7u;

    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 4, (uint32_t)sizeof req);
    lg_ccci_wr32(req + 16, 0x1024u);
    lg_ccci_wr32(req + 20, 0xffffffffu);
    memset(req + 24, 0x5A, 36);
    memset(reply, 0, sizeof reply);
    (void)fs_serve_emit(&s, req, sizeof req, reply, sizeof reply, NULL, NULL);
    ok(lseek(fd, 0, SEEK_SET) == 0, "rewind the head-word record");
    n = read(fd, got, sizeof got);
    ok(n == 40, "the part writes its head word and its 36 bytes");
    ok(n >= 4 && got[0] == 0xffu && got[3] == 0xffu,
       "the head word is the record's own byte, not framing");
    ok(n >= 40 && got[4] == 0x5Au && got[39] == 0x5Au,
       "and the payload follows it");
    close(fd);
    s.fd[0] = -1;
    unlink("/tmp/lg6151m-mdfs-cont-head.bin");
}

struct stream_capture {
    size_t frames;
    size_t size[20];
    uint8_t first[64];
};

static int capture_frame(void *ctx, const uint8_t *buf, size_t len)
{
    struct stream_capture *c = (struct stream_capture *)ctx;

    if (c->frames < 20u)
        c->size[c->frames] = len;
    if (c->frames == 0u)
        memcpy(c->first, buf, len < sizeof c->first ? len : sizeof c->first);
    c->frames++;
    return 0;
}

static void test_bulk_stream(void)
{
    static uint8_t req[64];
    static uint8_t reply[65536];
    struct fs_server s;
    struct stream_capture cap;
    uint8_t data[16384];
    size_t i;
    int fd;

    memset(&cap, 0, sizeof cap);
    for (i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)i;
    fd = open("/tmp/lg6151m-mdfs-bulk.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "temp file for the bulk read");
    ok(write(fd, data, sizeof data) == (ssize_t)sizeof data, "file filled");
    ok(lseek(fd, 0, SEEK_SET) == 0, "rewound");

    fs_server_init(&s);
    plant_slot(&s, fd, 7u, "/tmp/lg6151m-mdfs-bulk.bin");
    snprintf(s.path[0], sizeof s.path[0], "%s", "/tmp/lg6151m-mdfs-bulk.bin");

    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 16, 0x1003u);   /* op */
    lg_ccci_wr32(req + 20, 2u);        /* two packets */
    lg_ccci_wr32(req + 12, 7u);        /* the request's tag */
    lg_ccci_wr32(req + 24, 4u);
    lg_ccci_wr32(req + 28, 7u);        /* handle */
    lg_ccci_wr32(req + 32, 4u);
    lg_ccci_wr32(req + 36, 16384u);    /* bytes wanted */

    ok(fs_serve_emit(&s, req, 40u, reply, sizeof reply, capture_frame, &cap) == 0,
       "a streamed answer returns no single frame");
    ok(cap.frames == 5u, "16,384 bytes leave in five frames");
    ok(cap.size[0] == 3476u && cap.size[1] == 3476u && cap.size[2] == 3476u &&
       cap.size[3] == 3476u, "full frames are 3,476 bytes");
    ok(cap.size[4] == 2604u, "the last frame is the 2,604 bytes the vendor sends");
    ok(lg_ccci_rd32(cap.first) == 0x80000000u,
       "data0 is only the more-follows marker, as the vendor sends it");
    ok(lg_ccci_rd32(cap.first + 4) == 3476u, "data1 is the frame length");
    ok(lg_ccci_rd32(cap.first + 16) == 0xFFFF1003u, "the op word repeats at +16");
    /* The list's leading word is the packet count, and the modem walks it: a
     * head that says zero packets delivers no data whatever follows. Measured
     * on one vendor boot (2026-11-15): every 0x1003 head declares three. */
    ok(lg_ccci_rd32(cap.first + 20) == 3u,
       "the head declares the three packets it carries, as the vendor's does");
    ok(lg_ccci_rd32(cap.first + 12) == 7u,
       "a streamed frame carries the request's tag on every frame");
    close(fd);
    s.fd[0] = -1;
    unlink("/tmp/lg6151m-mdfs-bulk.bin");
}
/* The step word decides what a composite op does. Measured traffic always sets
 * the bit its step needs - reads arrive as 0x1d, writes as 0x25, 0x31, 0x35 and
 * 0xa5 - so ignoring the word looked harmless. A request that clears one has to
 * be refused with the code the vendor refuses it with, not served anyway; the
 * dispatcher this follows is the vendor \`ccci_fsd\` (sha256 c1b6e095...,
 * FUN_00401af0: the 0x1022 branch at 0x4034f0, the 0x1024 branch at 0x4031f0). */
static void test_composite_steps(void)
{
    uint8_t req[4096];
    uint8_t reply[8192];
    struct fs_server srv;
    struct fs_msg_view v;
    uint8_t name[64];
    uint8_t par[44];
    const uint8_t *pk[3];
    uint32_t ln[3];
    const char *modem = "Z:/NVRAM/NVD_DATA/LD6G_004";
    static char dir[] = "/tmp/lgmdfs-cp-XXXXXX";
    char record[600];
    size_t i;
    size_t rlen;

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the composite venue");
        return;
    }
    ok(mdfs_test_mkdirs(dir) == 0, "the venue's roots exist");
    fs_path_set_prefix(dir);
    snprintf(record, sizeof record,
             "%s/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/LD6G_004", dir);
    fs_server_init(&srv);
    for (i = 0; i < strlen(modem); i++) {
        name[2 * i] = (uint8_t)modem[i];
        name[2 * i + 1] = 0;
    }

    /* a read without its read flag is refused before any file is opened */
    memset(par, 0, sizeof par);
    lg_ccci_wr32(par, 0x18);          /* seek + read data + close, no read flag */
    lg_ccci_wr32(par + 12, 0x700);
    lg_ccci_wr32(par + 16, 0x24336608u);  /* the modem's cached timestamp */
    lg_ccci_wr32(par + 32, 64);
    pk[0] = name; ln[0] = (uint32_t)(2 * strlen(modem));
    pk[1] = par;  ln[1] = 40;   /* a read block, not a write block */
    rlen = fs_serve(&srv, req, req_frame(req, 0x1022, 0x1022, pk, ln, 2), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           v.op_id == 0xFFFF1022u,
       "a read without its flag is still answered");
    ok(reply[FS_MSG_HDR + 12] == 0, "no step ran, so the step map is empty");
    ok(reply[FS_MSG_HDR + 16] == 0xF9 && reply[FS_MSG_HDR + 17] == 0xFF &&
           reply[FS_MSG_HDR + 18] == 0xFF && reply[FS_MSG_HDR + 19] == 0xFF,
       "and the word beside it is the vendor's refusal 0xfffffff9");
    /* The second packet is the request's own timestamp, echoed: measured over
     * all six 0x1022 exchanges of the capture, and 0x24336608 is the value the
     * vendor answered for exactly this failing read of NVRA56C1012.log. */
    ok(lg_ccci_rd32(reply + FS_MSG_HDR + 24) == 0x24336608u,
       "the refusal echoes the request's timestamp");

    /* a write that names a file but clears the open bit is refused too */
    memset(par, 0, sizeof par);
    lg_ccci_wr32(par, 0x20);              /* write data only: no open, no handle */
    lg_ccci_wr32(par + 28, 4);            /* length */
    lg_ccci_wr32(par + 32, 0xFFFFFFFFu);  /* file_handle -1 */
    pk[0] = name; ln[0] = (uint32_t)(2 * strlen(modem));
    pk[1] = par;  ln[1] = sizeof par;
    pk[2] = name; ln[2] = 4;
    rlen = fs_serve(&srv, req, req_frame(req, 0x1024, 0x1024, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           v.op_id == 0xFFFF1024u,
       "a write with no handle and no open bit is answered");
    ok(reply[FS_MSG_HDR + 12] == 0x20, "its step word is echoed");
    ok(reply[FS_MSG_HDR + 16] == 0xFE && reply[FS_MSG_HDR + 19] == 0xFF,
       "and it carries the vendor's 0xfffffffe");
    ok(reply[FS_MSG_HDR + 24] == 0 && reply[FS_MSG_HDR + 32] == 0,
       "with a zero handle and a zero length");

    /* The request-only bit 0x80 is never echoed back. The captured write of
     * 2026-11-13 (`a18-dev5-vendor-fsd.log`, the 44-byte MTBT_000 record)
     * arrives with step word 0xb5 and the vendor answers 0x35 - the same
     * steps, without that one bit. What the bit means is not established;
     * that the vendor clears it is. */
    memset(par, 0, sizeof par);
    lg_ccci_wr32(par, 0xb5);
    lg_ccci_wr32(par + 28, 44);
    lg_ccci_wr32(par + 32, 0xFFFFFFFFu);
    pk[0] = name; ln[0] = (uint32_t)(2 * strlen(modem));
    pk[1] = par;  ln[1] = sizeof par;
    pk[2] = name; ln[2] = 4;
    rlen = fs_serve(&srv, req, req_frame(req, 0x1024, 0x1024, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           v.op_id == 0xFFFF1024u,
       "a write naming 0xb5 as its steps is answered");
    ok(reply[FS_MSG_HDR + 12] == 0x35,
       "and the answer carries 0x35: the vendor clears the 0x80 bit");

    /* The same write steps with a seek far beyond EOF are a hole request.
     * They must not allocate a sparse gigabyte record through this path. */
    {
        const char *hole_name = "Z:/NVRAM/NVD_DATA/LD6G_HOLE";
        uint8_t hname[96];
        uint8_t dat[4] = { 'h', 'o', 'l', 'e' };
        char hpath[600];
        struct stat st;
        size_t j;

        for (j = 0; j < strlen(hole_name); j++) {
            hname[2u * j] = (uint8_t)hole_name[j];
            hname[2u * j + 1u] = 0;
        }
        snprintf(hpath, sizeof hpath,
                 "%s/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/LD6G_HOLE", dir);
        unlink(hpath);
        memset(par, 0, sizeof par);
        lg_ccci_wr32(par, 0x25);             /* open + seek + write */
        lg_ccci_wr32(par + 12, 0x700);
        lg_ccci_wr32(par + 16, 0x40000000u); /* one GiB past a zero-byte file */
        lg_ccci_wr32(par + 20, 0);
        lg_ccci_wr32(par + 28, sizeof dat);
        lg_ccci_wr32(par + 32, 0xFFFFFFFFu);
        pk[0] = hname; ln[0] = (uint32_t)(2 * strlen(hole_name));
        pk[1] = par;   ln[1] = sizeof par;
        pk[2] = dat;   ln[2] = sizeof dat;
        rlen = fs_serve(&srv, req, req_frame(req, 0x1024, 0x1024, pk, ln, 3),
                        reply, sizeof reply);
        ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
               v.op_id == 0xFFFF1024u,
           "a composite write past EOF is refused, not left unanswered");
        ok(stat(hpath, &st) == 0 && st.st_size == 0,
           "the composite path leaves no sparse hole in NVRAM");
        ok(lg_ccci_rd32(reply + FS_MSG_HDR + 16) == 0xFFFFFFFDu,
           "the hole refusal is the seek code, with a zero written count");
        unlink(hpath);
    }

    /* The write above is the measured one: the record exists, so the request's
     * own open step runs and the daemon answers the steps that ran. Where no
     * root holds the path the same request is refused instead, and the refusal
     * builder echoes the map it was handed - bit 0x80 included. No capture
     * covers that case, so it is recorded as an open question in the
     * investigation rather than changed here. */
    unlink(record);
    fs_path_set_prefix(NULL);
    mdfs_test_rmdirs(dir);
}

/* A composite read of a record larger than one frame. The vendor answers
 * 43,808 bytes for MC04_010 inside one composite request - its own log of
 * 2026-11-13 shows `dev_fs_read() [length:43808]` straight after the
 * CMPTREAD - and that cannot fit a frame, since the port refuses more than
 * 3,476 bytes. A single-frame answer is a truncated record, and a truncated
 * record is what the modem's own length check kills the boot over, so the
 * composite answer has to stream exactly like the bulk one. */
static void test_cmpt_stream(void)
{
    static uint8_t req[8192];
    static uint8_t reply[65536];
    struct stream_capture cap;
    struct fs_server srv;
    const char *modem = "Z:\\NVRAM\\NVD_DATA\\MC04_010";
    static char dir[] = "/tmp/lgmdfs-cs-XXXXXX";
    char path[600];
    uint8_t name[64];
    uint8_t par[44];
    uint8_t buf[4096];
    const uint8_t *pk[2];
    uint32_t ln[2];
    size_t written = 0;
    size_t i;
    size_t rlen;
    int fd;

    /* The venue is this test's own: the daemon resolves its nine roots under a
     * prefix, so nothing here needs a host path, and the suite measures the
     * same thing on a workstation that has /mnt/vendor and on one that does
     * not. Before this the test created /mnt/vendor itself and skipped where
     * it could not - which is how CI came to run 22 checks fewer than the
     * workstation, with no failure to show for it. */
    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the composite venue");
        return;
    }
    snprintf(path, sizeof path, "%s/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/MC04_010",
             dir);
    ok(mdfs_test_mkdirs(dir) == 0, "the venue's roots exist");
    fs_path_set_prefix(dir);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "a 43,808-byte record on disk");
    if (fd < 0)
        return;
    memset(buf, 0x5a, sizeof buf);
    for (i = 0; i < 43808u; i += sizeof buf) {
        size_t n = sizeof buf < 43808u - i ? sizeof buf : 43808u - i;

        written += (size_t)write(fd, buf, n);
    }
    close(fd);
    ok(written == 43808u, "the record is 43,808 bytes");

    fs_server_init(&srv);
    memset(&cap, 0, sizeof cap);
    for (i = 0; i < strlen(modem); i++) {
        name[2 * i] = (uint8_t)modem[i];
        name[2 * i + 1] = 0;
    }
    memset(par, 0, sizeof par);
    lg_ccci_wr32(par, 0x1d);        /* read flag + size + seek + read + close */
    lg_ccci_wr32(par + 12, 0x700);  /* the open flags the modem sends */
    lg_ccci_wr32(par + 32, 43808u); /* the length it reads with */
    pk[0] = name;
    ln[0] = (uint32_t)(2 * strlen(modem));
    pk[1] = par;
    ln[1] = 40;
    rlen = fs_serve_emit(&srv, req, req_frame(req, 0x1022, 0x1022, pk, ln, 2),
                         reply, sizeof reply, capture_frame, &cap);
    ok(rlen == 0, "a streamed composite answer returns no single frame");
    ok(cap.frames == 13u, "43,808 bytes leave in thirteen frames");
    ok(cap.size[0] == 3476u, "every full frame is 3,476 bytes");
    ok(cap.size[11] == 3476u, "twelve full frames");
    ok(cap.size[12] == 2392u, "and the last one carries the tail");
    ok(lg_ccci_rd32(cap.first) == 0x80000000u,
       "data0 is only the more-follows marker");
    ok(lg_ccci_rd32(cap.first + 20) == 4u,
       "a composite head declares its four packets");
    ok(lg_ccci_rd32(cap.first + 4) == 3476u, "data1 is the frame length");
    ok(lg_ccci_rd32(cap.first + 16) == 0xFFFF1022u, "the op word is 0x1022");
    unlink(path);
    fs_path_set_prefix(NULL);
    mdfs_test_rmdirs(dir);
}

/* A composite read of a file that is not there is a *failed* read, and its
 * shape is captured rather than inferred: the vendor's answer to exactly this
 * request is in tests/data/fsd-trace-dev{5,7}.tsv as
 * `0xffff1022:4:8,4,4,0:-,607348232,0,-` - four packets, an opaque eight-byte
 * head whose second word the modem prints as `hd:-9][ret:-9`, a zero byte
 * count and NO payload. Only the mtime-shaped word cannot be reproduced (it is
 * the vendor's uninitialised stat slot), which is why the replay records that
 * row as explained. */
static void test_cmpt_missing(void)
{
    static uint8_t req[8192];
    static uint8_t reply[4096];
    struct fs_server srv;
    const char *modem = "Z:\\NVRAM\\NVD_DATA\\MC04_010";
    static char dir[] = "/tmp/lgmdfs-cm-XXXXXX";
    char record[600];
    uint8_t name[64];
    uint8_t par[44];
    const uint8_t *pk[2];
    uint32_t ln[2];
    size_t i;
    size_t rlen;

    /* Same venue rule as the two composite tests above: the roots come from the
     * prefix, so the host's /mnt/vendor is neither needed nor touched. */
    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the missing-file venue");
        return;
    }
    ok(mdfs_test_mkdirs(dir) == 0, "the venue's roots exist");
    fs_path_set_prefix(dir);
    snprintf(record, sizeof record,
             "%s/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/MC04_010", dir);
    unlink(record);

    fs_server_init(&srv);
    for (i = 0; i < strlen(modem); i++) {
        name[2 * i] = (uint8_t)modem[i];
        name[2 * i + 1] = 0;
    }
    memset(par, 0, sizeof par);
    lg_ccci_wr32(par, 0x1d);
    lg_ccci_wr32(par + 12, 0x700);
    lg_ccci_wr32(par + 32, 2u);   /* the two bytes the modem asked for */
    pk[0] = name;
    ln[0] = (uint32_t)(2 * strlen(modem));
    pk[1] = par;
    ln[1] = 40;
    rlen = fs_serve_emit(&srv, req, req_frame(req, 0x1022, 0x1022, pk, ln, 2),
                         reply, sizeof reply, NULL, NULL);
    ok(rlen > 0, "a read of a missing file is answered");
    ok(lg_ccci_rd32(reply + 16) == 0xFFFF1022u, "answered 0x1022");
    ok(lg_ccci_rd32(reply + 20) == 4u, "with four packets");
    ok(lg_ccci_rd32(reply + 24) == 8u && lg_ccci_rd32(reply + 28) == 0u,
       "the head's first word is zero: the read failed before any step ran, so "
       "the map of steps that ran is empty (the vendor's own bytes: "
       "8: 00 00 00 00 f7 ff ff ff)");
    ok(lg_ccci_rd32(reply + 32) == 0xfffffff7u,
       "and the second word is the errno, not a generic code");
    ok(lg_ccci_rd32(reply + 36) == 4u && lg_ccci_rd32(reply + 40) == 0u,
       "packet1 is the stat slot, zero because nothing was stat'ed");
    ok(lg_ccci_rd32(reply + 44) == 4u && lg_ccci_rd32(reply + 48) == 0u,
       "packet2 is the byte count and a failure reads nothing");
    ok(lg_ccci_rd32(reply + 52) == 0u, "and no payload follows");
    fs_path_set_prefix(NULL);
    mdfs_test_rmdirs(dir);
}

static void test_params(void)
{
    static const uint32_t words[10] = { 0x19u, 0u, 0u, 0x700u, 0x24336598u,
                                        0u, 0u, 0x2789642cu, 0x78cu,
                                        0x2433659cu };
    uint8_t block[48];
    struct fs_params p;
    size_t i;

    for (i = 0; i < 10; i++)
        lg_ccci_wr32(block + i * 4, words[i]);
    ok(fs_params_parse(block, 40, &p) == 0, "read block parses");
    ok(p.map == 0x19u, "map word");
    ok(p.flag == 0x700u, "flag is the fourth word");
    ok(p.offset == 0u && p.whence == 0u, "offset and whence");
    ok(p.length == 0x78cu, "length is the ninth word (1932 bytes)");
    ok(p.handle == 0u, "a 40-byte block carries no handle");
    ok(p.timestamp == 0x24336598u,
       "word five is the modem's cached timestamp, which the reply echoes");

    /* A write block is 44 bytes and is not the read block plus a tail: the
     * record length sits one word earlier and the handle takes the place the
     * read block keeps its length in (the vendor daemon prints the same frame
     * as "Length:16384 file_handle:2" and answers 16,384 in its reply). */
    lg_ccci_wr32(block + 16, 160u);   /* the offset the vendor's decode prints */
    lg_ccci_wr32(block + 20, 0u);     /* whence */
    lg_ccci_wr32(block + 28, 16384u);
    lg_ccci_wr32(block + 32, 7u);
    lg_ccci_wr32(block + 40, 0x243365e8u);  /* the write block's timestamp */
    ok(fs_params_parse(block, 44, &p) == 0, "a 44-byte block parses");
    ok(p.offset == 160u, "the write block's offset is its fifth word");
    ok(p.whence == 0u, "the write block's whence is its sixth word");
    ok(p.length == 16384u, "the write block's length is word eight");
    ok(p.handle == 7u, "the write block's handle is word nine");
    ok(p.timestamp == 0x243365e8u,
       "the write block's timestamp is word eleven, one word later");
    ok(fs_params_parse(block, 39, &p) == -1, "a short block is refused");
}

static void test_copy_path(void)
{
    const char *src = "/tmp/lg6151m-mdfs-copy-src";
    const char *dst = "/tmp/lg6151m-mdfs-copy-dst";
    uint8_t buf[32];
    int fd;
    ssize_t n;
    size_t i;

    fd = open(src, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    ok(fd >= 0, "source created");
    if (fd >= 0) {
        for (i = 0; i < sizeof buf; i++)
            buf[i] = (uint8_t)(i * 7u + 3u);
        ok(write(fd, buf, sizeof buf) == (ssize_t)sizeof buf, "source written");
        close(fd);
    }
    ok(fs_copy_path(src, dst) == 0, "copy succeeds");
    fd = open(dst, O_RDONLY);
    ok(fd >= 0, "destination exists");
    if (fd >= 0) {
        n = read(fd, buf, sizeof buf);
        ok(n == (ssize_t)sizeof buf && buf[0] == 3 && buf[31] == (uint8_t)(31 * 7 + 3),
           "destination holds the same bytes");
        close(fd);
    }
    ok(fs_copy_path("/tmp/lg6151m-mdfs-copy-missing", "/tmp/lg6151m-mdfs-copy-dst2") == -1,
       "a missing source fails");
    ok(fs_copy_path(src, "/tmp/nowhere/x") == -1, "an unwritable destination fails");
    unlink(dst);
    unlink(src);
}

/* The reply path must never block on a port that stopped draining. The
 * measured failure is real: a wrong data0 made the modem refuse a stream and
 * the daemon sat in write() for about 58 s while the modem asserted. A file
 * service that is not reading is not answering, so every write is bounded. */
static void test_port_write_bounded(void)
{
    int sv[2];
    uint8_t buf[4096];
    size_t sent = 0;
    long t0;
    long t1;

    memset(buf, 0x41, sizeof buf);
    ok(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "a socketpair stands in for the port");
    ok(port_write_bounded(sv[0], buf, 1000u, 50) == 1000u,
       "a port with room takes every byte");
    ok(port_write_bounded(-1, buf, 4u, 10) == 0u, "a bad descriptor writes nothing");

    /* fill it, non-blocking, until it refuses */
    ok(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0, "the fill runs non-blocking");
    for (;;) {
        ssize_t n = write(sv[0], buf, sizeof buf);

        if (n <= 0)
            break;
        sent += (size_t)n;
        if (sent > (4u << 20))
            break;
    }
    ok(sent > 0u, "the port filled up");

    t0 = (long)clock();
    ok(port_write_bounded(sv[0], buf, 4096u, 30) == 0u,
       "a full port takes nothing and says so");
    t1 = (long)clock();
    ok(((double)(t1 - t0) * 1000.0 / (double)CLOCKS_PER_SEC) < 2000.0,
       "and it returns at its deadline instead of blocking");
    close(sv[0]);
    close(sv[1]);
}

/* The bin region is what 0x1021 reads, and 0x1021 is on every cold boot's
 * critical path (libnvram's NVM_CheckData_OneFile / NVM_RestoreFromFiles_OneFile,
 * read out of the vendor library - see fs_binregion.h). The map's own checksum
 * is the gate the vendor uses, so a corrupted AllFile has to be refused rather
 * than copied. */
struct br_rec {
    const char *path;
    uint32_t len;
    uint8_t fill;
};

static int br_put(const char *path, const void *buf, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    size_t put = 0;

    if (fd < 0)
        return -1;
    while (put < len) {
        ssize_t n = write(fd, (const uint8_t *)buf + put, len - put);

        if (n <= 0) {
            close(fd);
            return -1;
        }
        put += (size_t)n;
    }
    return close(fd);
}

static void br_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Build a region the shape the vendor writes: 40-byte header, one 140-byte
 * entry per record, AllFile the concatenation in entry order. */
static int br_make(const char *dir, const struct br_rec *rec, size_t n)
{
    static uint8_t map[FS_BINREGION_HDR + 8 * FS_BINREGION_ENTRY];
    static uint8_t data[65536];
    char map_path[512];
    char file_path[512];
    uint32_t off = 0;
    uint32_t cs = 0;
    uint32_t okk = 0;
    off_t end = 0;
    size_t i;
    int fd;

    if (n > 8)
        return -1;
    for (i = 0; i < n; i++) {
        memset(data + off, rec[i].fill, rec[i].len);
        off += rec[i].len;
    }
    snprintf(map_path, sizeof map_path, "%s/AllMap", dir);
    snprintf(file_path, sizeof file_path, "%s/AllFile", dir);
    if (br_put(file_path, data, off) != 0)
        return -1;
    fd = open(file_path, O_RDONLY);
    if (fd < 0)
        return -1;
    cs = fs_binregion_checksum(fd, &okk);
    (void)close(fd);
    if (!okk)
        return -1;
    memset(map, 0, sizeof map);
    br_wr32(map, cs ^ (uint32_t)off);
    br_wr32(map + 4, 0x31u);          /* the vendor's own header words */
    br_wr32(map + 8, 0x16u);
    br_wr32(map + 12, 0x10000u);
    br_wr32(map + 16, 0x840006u);
    br_wr32(map + 32, 0x1976u);
    for (i = 0; i < n; i++) {
        uint8_t *e = map + FS_BINREGION_HDR + i * FS_BINREGION_ENTRY;

        br_wr32(e, 7u);               /* the NVRAM record type */
        br_wr32(e + 4, (uint32_t)end);
        br_wr32(e + 8, rec[i].len);
        snprintf((char *)e + 12, FS_BINREGION_PATH, "%s", rec[i].path);
        end += rec[i].len;
    }
    return br_put(map_path, map, FS_BINREGION_HDR + n * FS_BINREGION_ENTRY);
}

static void br_read(const char *path, uint8_t *buf, size_t cap, size_t *got)
{
    int fd = open(path, O_RDONLY);

    *got = 0;
    if (fd < 0)
        return;
    *got = (size_t)read(fd, buf, cap);
    (void)close(fd);
}

static void test_binregion(void)
{
    char dir[] = "/tmp/lgmdfs-br-XXXXXX";
    /* The lookup compares the map's absolute path against what the daemon
     * resolves, so the record lives under the Z: root, with the bench prefix
     * in front of it (fs_path_resolve with --roots). */
    char deep[] = "/mnt/vendor/nvdata/md/nvr/rec";
    char target[512];
    char link_path[600];
    struct br_rec rec[3];
    uint8_t buf[512];
    size_t got = 0;
    int wrote = -1;
    char why[128];
    uint32_t okk = 0;
    uint8_t six[6] = { 1, 2, 0, 0, 5, 6 };
    char f1[600];

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the bin region");
        return;
    }
    /* The checksum is the vendor's own: first word xored, next added, the
     * trailing partial word added. Two words of {0x0201, 0x0605} -> 0x0806. */
    snprintf(f1, sizeof f1, "%s/AllFile", dir);
    ok(br_put(f1, six, sizeof six) == 0, "wrote the checksum probe");
    {
        int fd = open(f1, O_RDONLY);

        ok(fd >= 0 && fs_binregion_checksum(fd, &okk) == 0x0806u &&
               okk == 1u,
           "the checksum is xor then add, with the tail zero-extended");
        if (fd >= 0)
            (void)close(fd);
    }

    snprintf(target, sizeof target, "%s%s", dir, deep);
    snprintf(link_path, sizeof link_path, "%s/sub", dir);
    /* the record's directory has to exist, exactly as the vendor's
     * open_file_with_dirs makes it */
    {
        static const char *const parts[] = { "/mnt", "/vendor", "/nvdata",
                                             "/md", "/nvr" };
        char sub[600];
        size_t k;

        snprintf(sub, sizeof sub, "%s", dir);
        for (k = 0; k < sizeof parts / sizeof parts[0]; k++) {
            size_t n = strlen(sub);

            snprintf(sub + n, sizeof sub - n, "%s", parts[k]);
            (void)mkdir(sub, 0755);
        }
    }
    rec[0].path = link_path;
    rec[0].len = 32;
    rec[0].fill = 0x11;
    rec[1].path = target;
    rec[1].len = 224;              /* what NV01_000 is on this board */
    rec[1].fill = 0x5a;
    rec[2].path = link_path;
    rec[2].len = 7;
    rec[2].fill = 0x22;
    ok(br_make(dir, rec, 3) == 0, "built a bin region");

    fs_binregion_set_dir(dir);
    ok(strcmp(fs_binregion_dir(), dir) == 0, "the region directory is settable");

    /* a record the map names, which does not exist yet */
    wrote = -1;
    ok(fs_binregion_restore(target, why, sizeof why, &wrote) == 0,
       "a named record is restored");
    ok(wrote == 1, "and the first restore writes");
    br_read(target, buf, sizeof buf, &got);
    ok(got == 224u && buf[0] == 0x5a && buf[223] == 0x5a,
       "the record holds the region's bytes");
    ok(strstr(why, "restored") != NULL, "and says how many bytes");

    /* again: the vendor rewrites the file on every restore, so this daemon
     * writes too - the bytes are idempotent, the write is not skipped */
    wrote = -1;
    ok(fs_binregion_restore(target, why, sizeof why, &wrote) == 0 && wrote == 1,
       "a record that already holds the bytes is still rewritten");
    br_read(target, buf, sizeof buf, &got);
    ok(got == 224u && buf[0] == 0x5a, "and still holds them");

    /* a partial file is repaired, not skipped */
    ok(br_put(target, "short", 5) == 0, "truncated the record");
    wrote = -1;
    ok(fs_binregion_restore(target, why, sizeof why, &wrote) == 0 && wrote == 1,
       "a record with the wrong length is rewritten");
    br_read(target, buf, sizeof buf, &got);
    ok(got == 224u, "back to the region's length");

    /* a path the map does not name */
    wrote = -1;
    ok(fs_binregion_restore("/tmp/lgmdfs-br-not-in-the-map", why, sizeof why,
                            &wrote) == -2,
       "a path the region does not name is refused");
    ok(wrote == 0, "and nothing is written");

    /* a corrupted AllFile must fail the vendor's self-checksum, not get copied */
    ok(br_put(f1, "garbage", 7) == 0, "corrupted AllFile");
    ok(fs_binregion_restore(target, why, sizeof why, &wrote) == -1,
       "a region whose checksum does not hold is refused");
    ok(strstr(why, "checksum") != NULL, "and names the checksum");
    ok(br_make(dir, rec, 3) == 0, "rebuilt the region");

    /* an entry that points outside AllFile is refused: the map's checksum
     * covers AllFile, so the bounds are this daemon's own gate */
    {
        uint8_t size_word[4];
        int fd;

        char map_path[512];

        br_wr32(size_word, 0x40000000u);
        snprintf(map_path, sizeof map_path, "%s/AllMap", dir);
        fd = open(map_path, O_RDWR);
        ok(fd >= 0, "opened the map to bend one entry");
        if (fd >= 0) {
            ok(pwrite(fd, size_word, 4,
                      (off_t)(FS_BINREGION_HDR + FS_BINREGION_ENTRY + 8)) == 4,
               "bent the second entry's size");
            (void)close(fd);
        }
        ok(fs_binregion_restore(target, why, sizeof why, &wrote) == -2,
           "an entry outside AllFile is refused");
        ok(strstr(why, "outside") != NULL, "and says where");
        ok(br_make(dir, rec, 3) == 0, "rebuilt the region again");
    }

    /* a map that is not 40 + n*140 bytes is not a map */
    {
        char map_path[512];
        uint8_t junk[FS_BINREGION_HDR + 7];

        snprintf(map_path, sizeof map_path, "%s/AllMap", dir);
        memset(junk, 0, sizeof junk);
        ok(br_put(map_path, junk, sizeof junk) == 0, "wrote a short map");
        ok(fs_binregion_restore(target, why, sizeof why, &wrote) == -1,
           "a malformed map is refused");
        ok(br_make(dir, rec, 3) == 0, "rebuilt the region a last time");
    }

    /* and the op itself: 0x1021 over the wire answers 0 for a restore that
     * happened, -18 for one that did not, -19 for a path no root holds */
    {
        uint8_t req[4096];
        uint8_t reply[8192];
        struct fs_server srv;
        struct fs_msg_view v;
        uint8_t name[256];
        const uint8_t *pk[1];
        uint32_t ln[1];
        const char *modem = "Z:\\nvr\\rec";
        size_t i;
        size_t rlen;

        fs_server_init(&srv);
        fs_path_set_prefix(dir);
        for (i = 0; i < strlen(modem); i++) {
            name[2 * i] = (uint8_t)modem[i];
            name[2 * i + 1] = 0;
        }
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        rlen = fs_serve(&srv, req, req_frame(req, 0x1021, 0x1021, pk, ln, 1),
                        reply, sizeof reply);
        ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
               v.op_id == (0x1021u | 0xFFFF0000u),
           "restore answered");
        ok(reply[FS_MSG_HDR + 4] == 1 && reply[FS_MSG_HDR + 12] == 0 &&
               reply[FS_MSG_HDR + 15] == 0,
           "a restore that happened answers the vendor's 0");

        /* the same request with no bin region under that root */
        fs_binregion_set_dir("/tmp/lgmdfs-br-no-such-region");
        rlen = fs_serve(&srv, req, req_frame(req, 0x1021, 0x1021, pk, ln, 1),
                        reply, sizeof reply);
        ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
               reply[FS_MSG_HDR + 12] == 0xEE && reply[FS_MSG_HDR + 15] == 0xFF,
           "a restore that did not happen answers the vendor's -18");

        /* a path no FsRootDir holds stays -19 */
        {
            uint8_t bad[256];
            const char *nopath = "Q:\\nowhere";

            for (i = 0; i < strlen(nopath); i++) {
                bad[2 * i] = (uint8_t)nopath[i];
                bad[2 * i + 1] = 0;
            }
            pk[0] = bad;
            ln[0] = (uint32_t)(2 * strlen(nopath));
            rlen = fs_serve(&srv, req,
                            req_frame(req, 0x1021, 0x1021, pk, ln, 1), reply,
                            sizeof reply);
            ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
                   reply[FS_MSG_HDR + 12] == 0xED &&
                   reply[FS_MSG_HDR + 15] == 0xFF,
               "a path no root holds answers the vendor's -19");
        }
        fs_path_set_prefix(NULL);
        fs_binregion_set_dir(NULL);
        ok(strcmp(fs_binregion_dir(), "/mnt/vendor/nvdata") == 0,
           "the default region is the device's own directory");
    }

    {
        char map_path[512];
        char file_path[512];

        snprintf(map_path, sizeof map_path, "%s/AllMap", dir);
        snprintf(file_path, sizeof file_path, "%s/AllFile", dir);
        char sub[600];
        size_t base;

        (void)unlink(map_path);
        (void)unlink(file_path);
        (void)unlink(target);
        (void)unlink(link_path);
        (void)unlink(f1);
        /* remove the chain this test dug, then the region itself */
        snprintf(sub, sizeof sub, "%s/mnt/vendor/nvdata/md/nvr", dir);
        base = strlen(dir);
        for (;;) {
            char *slash;

            (void)rmdir(sub);
            slash = strrchr(sub, '/');
            if (slash == NULL || (size_t)(slash - sub) <= base)
                break;
            *slash = '\0';
        }
        (void)rmdir(dir);
    }
}

/* 0x100c's flag word decides whether the source survives. Measured on a cold
 * cell: every move carries 0x10001 (copy, keep the source, the destination may
 * exist), and the vendor boot reads the source again afterwards. A daemon that
 * unlinked the source on every cross-mount copy put the modem in a
 * read/move/read loop that never ended (round thirty-nine). */
static void mv_name(uint8_t *out, const char *modem)
{
    size_t i;

    for (i = 0; i < strlen(modem); i++) {
        out[2 * i] = (uint8_t)modem[i];
        out[2 * i + 1] = 0;
    }
}

static void mv_dir_chain(const char *dir, const char *leaf)
{
    static const char *const parts[] = { "/mnt", "/vendor", "/md" };
    char sub[600];
    size_t k;

    snprintf(sub, sizeof sub, "%s", dir);
    for (k = 0; k < 2; k++) {          /* /mnt/vendor */
        size_t n = strlen(sub);

        snprintf(sub + n, sizeof sub - n, "%s", parts[k]);
        (void)mkdir(sub, 0755);
    }
    {
        size_t n = strlen(sub);

        snprintf(sub + n, sizeof sub - n, "/%s", leaf);
        (void)mkdir(sub, 0755);
    }
    {
        size_t n = strlen(sub);

        snprintf(sub + n, sizeof sub - n, "%s", parts[2]);
        (void)mkdir(sub, 0755);
    }
}

static void mv_dirs(const char *dir)
{
    mv_dir_chain(dir, "protect_f");
    mv_dir_chain(dir, "protect_s");
}

static void test_move_flags(void)
{
    char dir[] = "/tmp/lgmdfs-mv-XXXXXX";
    static uint8_t req[4096];
    static uint8_t reply[8192];
    struct fs_server srv;
    struct fs_msg_view v;
    uint8_t src[128];
    uint8_t dst[128];
    uint8_t flag[4];
    const uint8_t *pk[3];
    uint32_t ln[3];
    char from[600];
    char to[600];
    char buf[16];
    size_t got;
    size_t rlen;

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the move venue");
        return;
    }
    mv_dirs(dir);
    snprintf(from, sizeof from, "%s/mnt/vendor/protect_f/md/A", dir);
    snprintf(to, sizeof to, "%s/mnt/vendor/protect_s/md/A", dir);
    ok(br_put(from, "hello", 5) == 0, "wrote the move source");
    fs_path_set_prefix(dir);
    fs_server_init(&srv);
    mv_name(src, "X:\\A");
    mv_name(dst, "Y:\\A");
    pk[0] = src;
    ln[0] = (uint32_t)(2 * strlen("X:\\A"));
    pk[1] = dst;
    ln[1] = (uint32_t)(2 * strlen("Y:\\A"));
    pk[2] = flag;
    ln[2] = 4;

    /* 0x10001: copy, keep the source, the destination may exist */
    lg_ccci_wr32(flag, 0x10001u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x100c, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           v.op_id == 0xFFFF100Cu,
       "move answered");
    ok(reply[FS_MSG_HDR + 4] == 1 && reply[FS_MSG_HDR + 12] == 0,
       "a copy that kept the source answers 0");
    br_read(to, (uint8_t *)buf, sizeof buf, &got);
    ok(got == 5u && memcmp(buf, "hello", 5) == 0, "the copy holds the bytes");
    br_read(from, (uint8_t *)buf, sizeof buf, &got);
    ok(got == 5u, "and the source is still there");

    /* 0x2: delete the source, copy nothing */
    ok(br_put(to, "world", 5) == 0, "reset the destination");
    lg_ccci_wr32(flag, 2u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x100c, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           reply[FS_MSG_HDR + 12] == 0,
       "a delete-source move answers 0");
    br_read(from, (uint8_t *)buf, sizeof buf, &got);
    ok(got == 0u, "the source is gone");
    br_read(to, (uint8_t *)buf, sizeof buf, &got);
    ok(got == 5u && memcmp(buf, "world", 5) == 0,
       "and the destination was not touched");

    /* 0x3: copy and then delete the source */
    ok(br_put(from, "again", 5) == 0, "wrote the source again");
    lg_ccci_wr32(flag, 3u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x100c, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           reply[FS_MSG_HDR + 12] == 0,
       "a move that deletes its source answers 0");
    br_read(to, (uint8_t *)buf, sizeof buf, &got);
    ok(got == 5u && memcmp(buf, "again", 5) == 0, "the copy is the new content");
    br_read(from, (uint8_t *)buf, sizeof buf, &got);
    ok(got == 0u, "and the source is gone");

    /* a flag with a bit the vendor does not have is -2, and touches nothing */
    ok(br_put(from, "keep", 4) == 0, "wrote the source for the bad flag");
    lg_ccci_wr32(flag, 0x4u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x100c, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           reply[FS_MSG_HDR + 12] == 0xFE && reply[FS_MSG_HDR + 15] == 0xFF,
       "an unknown flag bit answers the vendor's -2");
    br_read(from, (uint8_t *)buf, sizeof buf, &got);
    ok(got == 4u, "and the source survives it");

    /* a flag of zero is the same refusal */
    lg_ccci_wr32(flag, 0u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x100c, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           reply[FS_MSG_HDR + 12] == 0xFE,
       "a zero flag answers -2");

    fs_path_set_prefix(NULL);
    (void)unlink(from);
    (void)unlink(to);
}

/* A handle is a number the modem keeps in a table of its own, so what the
 * daemon answers is part of the contract even when the file behind it is the
 * same. Two rules are measured and this keeps both honest: the vendor's - a
 * slot's number, one-based, handed out again as soon as the modem closes it -
 * which is what the daemon ships, and this daemon's own counter, a number per
 * boot that is never reused, which stays as the instrument. */
static uint32_t hn_open(struct fs_server *srv, const char *path, uint8_t *req,
                        uint8_t *reply)
    {
    uint8_t name[128];
    uint8_t flags[4];
    const uint8_t *pk[2];
    uint32_t ln[2];
    size_t i;
    size_t rlen;

    for (i = 0; i < strlen(path); i++) {
        name[2 * i] = (uint8_t)path[i];
        name[2 * i + 1] = 0;
    }
    lg_ccci_wr32(flags, 0x00010000u);       /* read */
    pk[0] = name;
    ln[0] = (uint32_t)(2 * strlen(path));
    pk[1] = flags;
    ln[1] = 4;
    rlen = fs_serve(srv, req, req_frame(req, 0, 0x1001, pk, ln, 2), reply,
                    8192);
    if (rlen == 0)
        return 0;
    return lg_ccci_rd32(reply + FS_MSG_HDR + 12);
}

static int hn_close(struct fs_server *srv, uint32_t handle, uint8_t *req,
                    uint8_t *reply)
    {
    uint8_t word[4];
    const uint8_t *pk[1];
    uint32_t ln[1];
    size_t rlen;
    struct fs_msg_view v;

    lg_ccci_wr32(word, handle);
    pk[0] = word;
    ln[0] = 4;
    rlen = fs_serve(srv, req, req_frame(req, 0, 0x1005, pk, ln, 1), reply,
                    8192);
    return rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           reply[FS_MSG_HDR + 12] == 0;
}

static void test_handle_numbering(void)
    {
    char dir[] = "/tmp/lgmdfs-hn-XXXXXX";
    static uint8_t req[4096];
    static uint8_t reply[8192];
    struct fs_server srv;
    char ha[600];
    char hb[600];
    char hc[600];
    char hd[600];
    char he[600];
    const char *base = "/mnt/vendor/protect_f/md/";

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the handle venue");
        return;
    }
    mv_dir_chain(dir, "protect_f");
    snprintf(ha, sizeof ha, "%s%sHA", dir, base);
    snprintf(hb, sizeof hb, "%s%sHB", dir, base);
    snprintf(hc, sizeof hc, "%s%sHC", dir, base);
    snprintf(hd, sizeof hd, "%s%sHD", dir, base);
    snprintf(he, sizeof he, "%s%sHE", dir, base);
    ok(br_put(ha, "a", 1) == 0 && br_put(hb, "b", 1) == 0 &&
           br_put(hc, "c", 1) == 0 && br_put(hd, "d", 1) == 0 &&
           br_put(he, "e", 1) == 0,
       "wrote the handle venue's five files");
    fs_path_set_prefix(dir);

    /* The shipped rule, read out of the captured boot: the number is the
     * slot's, so the close frees it and the next open takes it back. Asked for
     * without setting anything, so a change to the default is a failure here. */
    fs_reset_reuse_handles();
    fs_server_init(&srv);
    ok(hn_open(&srv, "X:\\HA", req, reply) == 1u,
       "the shipped rule numbers the first open 1");
    ok(hn_open(&srv, "X:\\HB", req, reply) == 2u, "and the second 2");
    ok(hn_close(&srv, 1u, req, reply), "the modem closes 1");
    ok(hn_open(&srv, "X:\\HC", req, reply) == 1u,
       "a closed number is handed back out - the vendor's reuse");
    ok(hn_open(&srv, "X:\\HD", req, reply) == 3u,
       "and a number that is still open is never handed out");
    ok(hn_close(&srv, 2u, req, reply), "the modem closes 2");
    ok(hn_open(&srv, "X:\\HE", req, reply) == 2u,
       "the lowest free number is the one that comes back");

    /* The other rule, kept as the instrument it is: a number is issued once and
     * closing one does not put it back in play. */
    fs_set_reuse_handles(0);
    fs_server_init(&srv);
    ok(hn_open(&srv, "X:\\HA", req, reply) == 1u,
       "the counter starts at 1 as well");
    ok(hn_open(&srv, "X:\\HB", req, reply) == 2u, "and counts up");
    ok(hn_close(&srv, 1u, req, reply), "the modem closes 1");
    ok(hn_open(&srv, "X:\\HC", req, reply) == 3u,
       "and the next open is numbered 3, not 1 again");

    fs_reset_reuse_handles();
    fs_path_set_prefix(NULL);
    (void)unlink(ha);
    (void)unlink(hb);
    (void)unlink(hc);
    (void)unlink(hd);
    (void)unlink(he);
}

/* Thirty-two handle slots, and the modem never closes a record it wrote by
 * path, so one boot fills the table: measured on 2026-11-16, the shipped
 * alpha.21 image held seventeen slots mid-boot and was still growing. Before
 * this, the write that needed slot thirty-three was refused with "open fail",
 * which the modem reads as a failed record - its own checksum verification of
 * the record then fails (NV_ASSERT [ID:0xE04A], the CCCI assert para0 0x228d /
 * para1 0xe04a) and it asserted on every boot after that. A write that names
 * its file must land whatever the table holds. */
static void test_table_full_keeps_writing(void)
{
    char dir[] = "/tmp/lgmdfs-tf-XXXXXX";
    static uint8_t req[4096];
    static uint8_t reply[8192];
    struct fs_server srv;
    uint8_t name[128];
    uint8_t par[44];
    uint8_t data[16];
    const uint8_t *pk[3];
    uint32_t ln[3];
    char modem[64];
    char shown[600];
    char got[32];
    size_t i;
    size_t rlen = 0;
    ssize_t n;
    int fd;

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the full-table venue");
        return;
    }
    ok(mdfs_test_mkdirs(dir) == 0, "the full-table venue's roots exist");
    fs_path_set_prefix(dir);
    fs_server_init(&srv);
    memset(data, 'Q', sizeof data);

    for (i = 0; i < 40; i++) {
        size_t j;

        snprintf(modem, sizeof modem, "Z:/NVRAM/NVD_DATA/TF%02u_TST",
                 (unsigned)i);
        for (j = 0; j < strlen(modem); j++) {
            name[2 * j] = (uint8_t)modem[j];
            name[2 * j + 1] = 0;
        }
        memset(par, 0, sizeof par);
        /* open + seek + write data, and no close: the shape of a record the
         * modem writes by path and leaves on its handle */
        lg_ccci_wr32(par, 0x25);
        lg_ccci_wr32(par + 12, 0x700);
        lg_ccci_wr32(par + 28, (uint32_t)sizeof data);
        lg_ccci_wr32(par + 32, 0xFFFFFFFFu);
        pk[0] = name;
        ln[0] = (uint32_t)(2 * strlen(modem));
        pk[1] = par;
        ln[1] = sizeof par;
        pk[2] = data;
        ln[2] = sizeof data;
        rlen = fs_serve(&srv, req,
                        req_frame(req, 0x1024, 0x1024, pk, ln, 3), reply,
                        sizeof reply);
    }
    ok(rlen != 0, "a write past the last free slot is still answered");
    ok(lg_ccci_rd32(reply + FS_MSG_HDR + 16) == 0,
       "and it is not refused: the table makes room instead");

    snprintf(shown, sizeof shown,
             "%s/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/TF39_TST", dir);
    fd = open(shown, O_RDONLY);
    ok(fd >= 0, "the file the last write named exists");
    if (fd >= 0) {
        n = read(fd, got, sizeof got);
        (void)close(fd);
        ok(n == (ssize_t)sizeof data && memcmp(got, data, sizeof data) == 0,
           "and holds its own bytes, not another file's");
    }
    fs_path_set_prefix(NULL);
    mdfs_test_rmdirs(dir);
}

static void test_names(void)
{
    const char *n = fs_op_name(0x1234);

    ok(n != NULL && n[0] != '\0', "unknown op still has a name");
    ok(fs_op_count() < 4096, "table is a table");
}

/* A narrow string as the modem sends a name: UTF-16LE, with its terminator. */
static size_t u16_of(const char *s, uint8_t *out, size_t cap)
{
    size_t i;
    size_t n = strlen(s);

    if ((n + 1u) * 2u > cap)
        return 0;
    for (i = 0; i < n; i++) {
        out[2u * i] = (uint8_t)s[i];
        out[2u * i + 1u] = 0;
    }
    out[2u * n] = 0;
    out[2u * n + 1u] = 0;
    return (n + 1u) * 2u;
}

/* One request through the daemon: the reply's code word. */
static int32_t ask(struct fs_server *srv, uint32_t op, const uint8_t *const *pk,
                   const uint32_t *ln, uint32_t count, uint8_t *req, uint8_t *reply)
{
    size_t rlen = fs_serve(srv, req, req_frame(req, 0, op, pk, ln, count), reply,
                           8192);

    if (rlen == 0)
        return 1;                         /* silence is no code the vendor sends */
    return (int32_t)lg_ccci_rd32(reply + FS_MSG_HDR + 12);
}

/* 0x1010, 0x1012 and 0x1025 on paths that are not there. Until 2026-11-30 the
 * three ops were one refusal, -9 on every request - the answer measured on
 * 2026-11-15, captured to vendor.trace, from a boot whose directories were not
 * mounted. They are the vendor's own ops now (fs_serve.c), so the refusal is
 * the vendor's refusal per case, and its frames keep the measured shapes: one
 * word for 0x1010, the word, 52 zero bytes and an empty packet for 0x1012,
 * the word and 24 zero bytes for 0x1025. Answering -2 instead says "an op
 * this service never had", and the modem's next request carried its
 * dead-handle marker. */
static void test_path_queries(void)
{
    static uint8_t req[4096];
    static uint8_t reply[8192];
    struct fs_server s;
    size_t len;
    size_t i;
    int zero;
    uint8_t name[256];
    uint8_t need[4] = { 0, 0, 0, 0 };
    uint8_t mask[4] = { 0, 0, 0, 0 };
    uint8_t max[4];
    const uint8_t *pk[4];
    uint32_t ln[4];

    fs_server_init(&s);

    /* no name at all: no row of the root table holds "" */
    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 16, 0x1010u);
    lg_ccci_wr32(req + 20, 1u);
    lg_ccci_wr32(req + 24, 4u);
    len = fs_serve_emit(&s, req, 32u, reply, sizeof reply, NULL, NULL);
    ok(len == 32u, "0x1010 answers the vendor's 32 bytes");
    ok(lg_ccci_rd32(reply + 16) == 0xFFFF1010u, "0x1010 op word");
    ok(lg_ccci_rd32(reply + 20) == 1u, "0x1010 one packet");
    ok(lg_ccci_rd32(reply + 24) == 4u && lg_ccci_rd32(reply + 28) == 0xFFFFFFEDu,
       "0x1010 with no name answers -19: no root holds it");

    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 16, 0x1012u);
    lg_ccci_wr32(req + 20, 1u);
    lg_ccci_wr32(req + 24, 4u);
    len = fs_serve_emit(&s, req, 32u, reply, sizeof reply, NULL, NULL);
    ok(len == 92u, "0x1012 answers the vendor's 92 bytes");
    ok(lg_ccci_rd32(reply + 16) == 0xFFFF1012u, "0x1012 op word");
    ok(lg_ccci_rd32(reply + 20) == 3u, "0x1012 three packets");
    ok(lg_ccci_rd32(reply + 24) == 4u && lg_ccci_rd32(reply + 28) == 0xFFFFFFEDu,
       "0x1012 with no name answers -19");
    ok(lg_ccci_rd32(reply + 32) == 52u, "0x1012 then a 52-byte entry");
    zero = 1;
    for (i = 36u; i < 88u; i++)
        if (reply[i] != 0)
            zero = 0;
    ok(zero, "the 52-byte entry is zero on a refusal");
    ok(lg_ccci_rd32(reply + 88) == 0u, "and the empty packet closes the list");

    memset(req, 0, sizeof req);
    lg_ccci_wr32(req + 16, 0x1025u);
    lg_ccci_wr32(req + 20, 1u);
    lg_ccci_wr32(req + 24, 4u);
    len = fs_serve_emit(&s, req, 32u, reply, sizeof reply, NULL, NULL);
    ok(len == 60u, "0x1025 answers the vendor's 60 bytes");
    ok(lg_ccci_rd32(reply + 20) == 2u, "0x1025 two packets");
    ok(lg_ccci_rd32(reply + 24) == 4u && lg_ccci_rd32(reply + 28) == 0xFFFFFFEDu,
       "0x1025 with no name answers -19");
    ok(lg_ccci_rd32(reply + 32) == 24u, "0x1025 then 24 bytes");
    zero = 1;
    for (i = 36u; i < 60u; i++)
        if (reply[i] != 0)
            zero = 0;
    ok(zero, "the 24 bytes are zero on a refusal");

    /* a name under a drive the table holds, that is not on the disk: the errno
     * table's -9 - which is what all three said to everything until now */
    pk[0] = name;
    ln[0] = u16_of("T:\\nope\\file", name, sizeof name);
    ok(ask(&s, 0x1010, pk, ln, 1, req, reply) == -9,
       "0x1010 on a file that is not there answers -9");
    pk[1] = need;
    ln[1] = 4;
    pk[2] = mask;
    ln[2] = 4;
    lg_ccci_wr32(max, 0x80u);
    pk[3] = max;
    ln[3] = 4;
    ln[0] = u16_of("T:\\nope\\*.*", name, sizeof name);
    ok(ask(&s, 0x1012, pk, ln, 4, req, reply) == -9,
       "0x1012 on a directory that is not there answers -9");
    ln[0] = u16_of("T:\\nope", name, sizeof name);
    ok(ask(&s, 0x1025, pk, ln, 1, req, reply) == -9,
       "0x1025 on a file that is not there answers -9");
    /* a drive no row holds is the other refusal */
    ln[0] = u16_of("Q:\\cacerts\\tls", name, sizeof name);
    ok(ask(&s, 0x1010, pk, ln, 1, req, reply) == -19,
       "0x1010 on a drive no row holds answers -19");
    ok(ask(&s, 0x1025, pk, ln, 1, req, reply) == -19,
       "0x1025 likewise");
}

/* The three listing requests as the modem sends them: FindFirst carries the
 * pattern, the attribute byte every entry must have, the byte it must not
 * have and the room for the name; FindNext the handle and the room; FindClose
 * the handle. Each returns the reply's length. */
static size_t find_first(struct fs_server *srv, const char *pattern, uint8_t need_v,
                         uint8_t mask_v, uint32_t room, uint8_t *req, uint8_t *reply)
{
    static uint8_t name[512];
    uint8_t need[4] = { 0, 0, 0, 0 };
    uint8_t mask[4] = { 0, 0, 0, 0 };
    uint8_t max[4];
    const uint8_t *pk[4];
    uint32_t ln[4];

    need[0] = need_v;
    mask[0] = mask_v;
    lg_ccci_wr32(max, room);
    pk[0] = name;
    ln[0] = u16_of(pattern, name, sizeof name);
    pk[1] = need;
    ln[1] = 4;
    pk[2] = mask;
    ln[2] = 4;
    pk[3] = max;
    ln[3] = 4;
    return fs_serve(srv, req, req_frame(req, 0, 0x1012, pk, ln, 4), reply, 8192);
}

static size_t find_next(struct fs_server *srv, uint32_t handle, uint32_t room,
                        uint8_t *req, uint8_t *reply)
{
    uint8_t word[4];
    uint8_t max[4];
    const uint8_t *pk[2];
    uint32_t ln[2];

    lg_ccci_wr32(word, handle);
    lg_ccci_wr32(max, room);
    pk[0] = word;
    ln[0] = 4;
    pk[1] = max;
    ln[1] = 4;
    return fs_serve(srv, req, req_frame(req, 0, 0x1013, pk, ln, 2), reply, 8192);
}

static size_t find_close(struct fs_server *srv, uint32_t handle, uint8_t *req,
                         uint8_t *reply)
{
    uint8_t word[4];
    const uint8_t *pk[1];
    uint32_t ln[1];

    lg_ccci_wr32(word, handle);
    pk[0] = word;
    ln[0] = 4;
    return fs_serve(srv, req, req_frame(req, 0, 0x1014, pk, ln, 1), reply, 8192);
}

/* A listing reply is [code][52-byte entry][name]: the entry starts 20 bytes
 * after the frame header, the name's length word 72, the name 76. */
#define Q_CODE(r) ((int32_t)lg_ccci_rd32((r) + FS_MSG_HDR + 12))
#define Q_ENTRY(r) ((r) + FS_MSG_HDR + 20)
#define Q_NAMELEN(r) lg_ccci_rd32((r) + FS_MSG_HDR + 72)
#define Q_NAME(r) ((r) + FS_MSG_HDR + 76)

/* The entry's name, as the narrow string it was. */
static void q_name(const uint8_t *r, char *out, size_t cap)
{
    const uint8_t *nm = Q_NAME(r);
    uint32_t nl = Q_NAMELEN(r);
    size_t k;

    for (k = 0; k + 1u < nl && k / 2u + 1u < cap; k += 2u)
        out[k / 2u] = (char)nm[k];
    out[k / 2u] = '\0';
}

static char q_pat[300];

static const char *w(const char *suffix)
{
    snprintf(q_pat, sizeof q_pat, "T:\\misc_data\\cacerts\\tls\\%s", suffix);
    return q_pat;
}

/* Walk one whole listing: FindFirst, then FindNext until the code is not 0.
 * Returns the last code; `which` collects the names seen, as bits. */
#define SEEN_A 1
#define SEEN_B 2
#define SEEN_RO 4
#define SEEN_SUB 8
#define SEEN_RODIR 16

static int32_t walk(struct fs_server *srv, const char *pattern, uint8_t need,
                    uint8_t mask, uint32_t room, int *seen, int *entries,
                    uint8_t *req, uint8_t *reply)
{
    char got[64];
    int32_t code;
    uint32_t handle;
    int guard;

    *seen = 0;
    *entries = 0;
    (void)find_first(srv, pattern, need, mask, room, req, reply);
    code = Q_CODE(reply);
    handle = (code > 0) ? (uint32_t)code : 1u;
    for (guard = 0; guard < 8 && code == (guard == 0 ? 1 : 0); guard++) {
        const uint8_t *e = Q_ENTRY(reply);
        uint32_t nl = Q_NAMELEN(reply);

        q_name(reply, got, sizeof got);
        ok((nl & 1u) == 0u && nl >= 2u && Q_NAME(reply)[nl - 2u] == 0 &&
           Q_NAME(reply)[nl - 1u] == 0,
           "the name packet is whole units and ends in a terminator");
        ok(e[12] == (room >= 0x80u ? 1u : 0u),
           "+0x0c says whether the whole name fitted the room");
        if (strcmp(got, "A.crt") == 0) {
            *seen |= SEEN_A;
            ok(e[11] == 0u && lg_ccci_rd32(e + 0x1c) == 1078u,
               "A.crt: attribute 0 and its 1078 bytes");
            /* FUN_00408300's own packing of 2023-11-14T22:13:20Z: the month
             * field holds the day again and the seconds are not halved */
            ok(lg_ccci_rd32(e + 0x0e) == 1473163700u &&
               lg_ccci_rd32(e + 0x16) == 1473163700u,
               "A.crt: the access and modification stamps, as the vendor packs them");
        } else if (strcmp(got, "B.crt") == 0) {
            *seen |= SEEN_B;
            ok(e[11] == 0u && lg_ccci_rd32(e + 0x1c) == 4u,
               "B.crt: attribute 0 and its 4 bytes");
        } else if (strcmp(got, "ro.crt") == 0) {
            *seen |= SEEN_RO;
            ok(e[11] == 1u && lg_ccci_rd32(e + 0x1c) == 2u,
               "ro.crt: attribute 1, the read-only bit, and its 2 bytes");
        } else if (strcmp(got, "sub") == 0) {
            *seen |= SEEN_SUB;
            ok(e[11] == 0x10u, "sub: a 0755 directory carries 0x10");
        } else if (strcmp(got, "ro") == 0) {
            *seen |= SEEN_RODIR;
            ok(e[11] == 0x11u, "ro: a 0444 directory carries 0x11");
        } else {
            ok(0, "an entry that is not in the directory");
        }
        (*entries)++;
        (void)find_next(srv, handle, room, req, reply);
        ok(lg_ccci_rd32(reply + FS_MSG_HDR + 4) == 3u,
           "FindNext answers the same three packets");
        code = Q_CODE(reply);
    }
    (void)find_close(srv, handle, req, reply);
    ok(Q_CODE(reply) == 0, "FindClose after a whole listing answers 0");
    return code;
}

/* The directory listing and the attribute word, against the vendor's own
 * readdir loop - and against the request the modem makes on this box, read out
 * of lg6151m-mdfs.log on 2026-11-30: `T:\misc_data\cacerts\tls\*.*`, need 1, mask 0,
 * room for 0x80 units. */
static void test_find_listing(void)
{
    static const uint8_t body[1078];
    static const char leaf[] = "/mnt/vendor/mdota2/misc_data/cacerts/tls";
    char dir[] = "/tmp/lgmdfs-find-XXXXXX";
    char path[1024];
    static uint8_t req[4096];
    static uint8_t reply[8192];
    struct fs_server s;
    uint8_t name[256];
    const uint8_t *pk[1];
    uint32_t ln[1];
    struct timespec ts[2];
    size_t rlen;
    char got[64];
    int seen;
    int entries;

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the listing venue");
        return;
    }
    snprintf(path, sizeof path, "%s/mnt", dir);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/mnt/vendor", dir);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/mnt/vendor/mdota2", dir);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/mnt/vendor/mdota2/misc_data", dir);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/mnt/vendor/mdota2/misc_data/cacerts", dir);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof path, "%s%s", dir, leaf);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof path, "%s%s/A.crt", dir, leaf);
    ok(br_put(path, body, sizeof body) == 0, "wrote a 1078-byte certificate");
    snprintf(path, sizeof path, "%s%s/B.crt", dir, leaf);
    ok(br_put(path, "root", 4) == 0, "wrote a second one");
    snprintf(path, sizeof path, "%s%s/ro.crt", dir, leaf);
    ok(br_put(path, "ca", 2) == 0, "wrote a read-only one");
    (void)chmod(path, 0444);
    snprintf(path, sizeof path, "%s%s/sub", dir, leaf);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof path, "%s%s/ro", dir, leaf);
    (void)mkdir(path, 0444);
    /* one known stamp on A.crt: the entry's two words and the detail's three
     * are read against it, in UTC as the vendor's rootfs has no zone */
    ts[0].tv_sec = 1700000000;
    ts[0].tv_nsec = 0;
    ts[1] = ts[0];
    snprintf(path, sizeof path, "%s%s/A.crt", dir, leaf);
    (void)utimensat(AT_FDCWD, path, ts, 0);
    fs_path_set_prefix(dir);
    fs_server_init(&s);

    /* the attribute word, the vendor's FUN_004081a0: 1 for a file whose
     * permission bits are read bits and nothing else, 0 for 0644, the
     * directory bit added for a directory */
    pk[0] = name;
    ln[0] = u16_of(w("A.crt"), name, sizeof name);
    ok(ask(&s, 0x1010, pk, ln, 1, req, reply) == 0, "a 0644 file's attribute is 0");
    ln[0] = u16_of(w("ro.crt"), name, sizeof name);
    ok(ask(&s, 0x1010, pk, ln, 1, req, reply) == 1, "a 0444 file's attribute is 1");
    ln[0] = u16_of(w("sub"), name, sizeof name);
    ok(ask(&s, 0x1010, pk, ln, 1, req, reply) == 0x10,
       "a 0755 directory's attribute is 0x10");
    ln[0] = u16_of(w("ro"), name, sizeof name);
    ok(ask(&s, 0x1010, pk, ln, 1, req, reply) == 0x11,
       "a 0444 directory's attribute is 0x11: read bits, no write, no search");

    /* the detail: [0][mtime][atime][ctime] as 64-bit seconds */
    ln[0] = u16_of(w("A.crt"), name, sizeof name);
    rlen = fs_serve(&s, req, req_frame(req, 0, 0x1025, pk, ln, 1), reply, sizeof reply);
    ok(rlen == 60u && lg_ccci_rd32(reply + 20) == 2u && lg_ccci_rd32(reply + 28) == 0u,
       "0x1025 answers 0 and two packets");
    ok(lg_ccci_rd32(reply + 36) == 1700000000u && lg_ccci_rd32(reply + 40) == 0u &&
       lg_ccci_rd32(reply + 44) == 1700000000u && lg_ccci_rd32(reply + 48) == 0u,
       "the first 16 bytes are the modification and the access time");
    ok(lg_ccci_rd32(reply + 52) > 1700000000u && lg_ccci_rd32(reply + 56) == 0u,
       "and the change time is later: the stamp the venue set, not a copy");

    /* the modem's own request, need 1 mask 0: only the read-only entry is
     * listed, and then the vendor's "no more files" - not the -9 this daemon
     * sent to every listing, which names a directory that is not there */
    rlen = find_first(&s, w("*.*"), 1, 0, 0x80u, req, reply);
    ok(rlen != 0 && Q_CODE(reply) == 1u && lg_ccci_rd32(reply + FS_MSG_HDR + 4) == 3u &&
       lg_ccci_rd32(reply + FS_MSG_HDR + 16) == 52u,
       "FindFirst answers [handle][52-byte entry][name] under handle 1");
    ok(Q_NAMELEN(reply) == 14u, "the name packet is the name and a terminator, in units of two");
    q_name(reply, got, sizeof got);
    ok(strcmp(got, "ro.crt") == 0 && Q_ENTRY(reply)[11] == 1u &&
       lg_ccci_rd32(Q_ENTRY(reply) + 0x1c) == 2u,
       "the read-only entry is the one listed, with attribute 1 and its 2 bytes");
    (void)find_next(&s, 1u, 0x80u, req, reply);
    ok(Q_CODE(reply) == -6, "and then -6: the rest are writable");
    ok(find_close(&s, 1u, req, reply) != 0 && Q_CODE(reply) == 0, "FindClose answers 0");
    (void)find_next(&s, 1u, 0x80u, req, reply);
    ok(Q_CODE(reply) == -10, "FindNext on a closed listing answers -10");
    (void)find_close(&s, 1u, req, reply);
    ok(Q_CODE(reply) == -10, "and FindClose again");

    /* need 0 mask 0: every name with a dot, files and the read-only one; the
     * order is the directory's own, so the names are collected, not assumed */
    (void)walk(&s, w("*.*"), 0, 0, 0x80u, &seen, &entries, req, reply);
    ok(seen == (SEEN_A | SEEN_B | SEEN_RO) && entries == 3,
       "`*.*` lists the three files and neither directory");

    /* mask 1: every entry without the read-only bit */
    (void)walk(&s, w("*.*"), 0, 1, 0x80u, &seen, &entries, req, reply);
    ok(seen == (SEEN_A | SEEN_B) && entries == 2, "mask 1 leaves the read-only file out");

    /* `*` lists the directories too, with their own attribute */
    (void)walk(&s, w("*"), 0, 0, 0x80u, &seen, &entries, req, reply);
    ok(seen == (SEEN_A | SEEN_B | SEEN_RO | SEEN_SUB | SEEN_RODIR) && entries == 5,
       "`*` lists the five entries, the directories with 0x10 and 0x11");

    /* two listings at once keep their own streams, and a closed number is the
     * lowest free again */
    (void)find_first(&s, w("A*.*"), 0, 0, 0x80u, req, reply);
    ok(Q_CODE(reply) == 1, "the first listing takes handle 1");
    (void)find_first(&s, w("B*.*"), 0, 0, 0x80u, req, reply);
    ok(Q_CODE(reply) == 2, "the second takes handle 2");
    (void)find_close(&s, 1u, req, reply);
    ok(Q_CODE(reply) == 0, "the first is closed");
    (void)find_first(&s, w("A*.*"), 0, 0, 0x80u, req, reply);
    ok(Q_CODE(reply) == 1, "a closed number is the lowest free again");
    (void)find_next(&s, 2u, 0x80u, req, reply);
    ok(Q_CODE(reply) == -6, "and the other listing is still where it was");
    (void)find_close(&s, 1u, req, reply);
    (void)find_close(&s, 2u, req, reply);
    ok(Q_CODE(reply) == 0, "both closed");

    /* the pattern is the vendor's: `*` and `?`, case-sensitive */
    (void)find_first(&s, w("a.*"), 0, 0, 0x80u, req, reply);
    ok(Q_CODE(reply) == -6, "a lower-case pattern finds nothing");
    (void)find_first(&s, w("A.?rt"), 0, 0, 0x80u, req, reply);
    ok(Q_CODE(reply) == 1, "`A.?rt` finds A.crt and not B.crt");
    (void)find_next(&s, 1u, 0x80u, req, reply);
    ok(Q_CODE(reply) == -6, "and nothing else");
    (void)find_close(&s, 1u, req, reply);

    /* a name longer than the room the modem asked for: the last unit inside
     * the room becomes the terminator and +0x0c says so */
    rlen = find_first(&s, w("A.crt"), 0, 0, 4u, req, reply);
    ok(rlen != 0 && Q_CODE(reply) == 1 && Q_ENTRY(reply)[12] == 0u,
       "a name past the asked length is flagged at +0x0c");
    ok(Q_NAMELEN(reply) == 10u && Q_NAME(reply)[0] == 'A' && Q_NAME(reply)[2] == '.' &&
       Q_NAME(reply)[4] == 'c' && Q_NAME(reply)[6] == 0 && Q_NAME(reply)[8] == 0,
       "and carries the units that fitted, terminated");
    (void)find_close(&s, 1u, req, reply);

    fs_path_set_prefix(NULL);
    snprintf(path, sizeof path, "%s%s/ro", dir, leaf);
    (void)chmod(path, 0755);
    (void)rmdir(path);
    snprintf(path, sizeof path, "%s%s/A.crt", dir, leaf);
    (void)unlink(path);
    snprintf(path, sizeof path, "%s%s/B.crt", dir, leaf);
    (void)unlink(path);
    snprintf(path, sizeof path, "%s%s/ro.crt", dir, leaf);
    (void)unlink(path);
    snprintf(path, sizeof path, "%s%s/sub", dir, leaf);
    (void)rmdir(path);
    snprintf(path, sizeof path, "%s%s", dir, leaf);
    (void)rmdir(path);
    snprintf(path, sizeof path, "%s/mnt/vendor/mdota2/misc_data/cacerts", dir);
    (void)rmdir(path);
    snprintf(path, sizeof path, "%s/mnt/vendor/mdota2/misc_data", dir);
    (void)rmdir(path);
    snprintf(path, sizeof path, "%s/mnt/vendor/mdota2", dir);
    (void)rmdir(path);
    snprintf(path, sizeof path, "%s/mnt/vendor", dir);
    (void)rmdir(path);
    snprintf(path, sizeof path, "%s/mnt", dir);
    (void)rmdir(path);
    (void)rmdir(dir);
}

/* 0x1017 Shutdown. The vendor's branch is eighteen lines: log "Shutdown", call
 * FUN_00405dc8 (its CloseAll: walks the 129-slot table, closes and frees each
 * entry), then answer an EMPTY element list - `uVar17 = 0`, so the list header
 * goes out with count 0. A cold cell asked it 13 times and was refused -2 every
 * time (E39, docs/investigations/ccci-rpcd-fsd.md), so the answer is a
 * contract: the empty list, the handles really closed, and the process still
 * reading after it. A daemon that exited here would leave the modem with
 * nobody to answer. */
static void test_shutdown_op(void)
{
    char dir[] = "/tmp/lgmdfs-sdo-XXXXXX";
    static uint8_t req[4096];
    static uint8_t reply[8192];
    struct fs_server srv;
    struct fs_msg_view v;
    char ha[600];
    char hb[600];
    uint8_t word[4];
    const uint8_t *pk[3];
    uint32_t ln[3];
    size_t rlen;

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the shutdown venue");
        return;
    }
    mv_dir_chain(dir, "protect_f");
    snprintf(ha, sizeof ha, "%s/mnt/vendor/protect_f/md/SA", dir);
    snprintf(hb, sizeof hb, "%s/mnt/vendor/protect_f/md/SB", dir);
    ok(br_put(ha, "a", 1) == 0 && br_put(hb, "b", 1) == 0,
       "wrote the shutdown venue's two files");
    fs_path_set_prefix(dir);
    fs_reset_reuse_handles();
    fs_server_init(&srv);
    ok(hn_open(&srv, "X:\\SA", req, reply) == 1u, "one file is open");
    ok(hn_open(&srv, "X:\\SB", req, reply) == 2u, "and a second");

    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1017, NULL, NULL, 0), reply,
                    sizeof reply);
    ok(rlen == FS_MSG_HDR + 8u,
       "the shutdown reply is a packet list with no elements");
    ok(fs_msg_parse(reply, rlen, &v) == 0 && v.op_id == 0xFFFF1017u,
       "and it carries 0x1017's own id");
    ok(lg_ccci_rd32(reply + FS_MSG_HDR + 4) == 0u,
       "the element count is zero, as the vendor's own reply is");

    /* every handle is gone: a seek on one answers the no-handle arm */
    lg_ccci_wr32(word, 1u);
    pk[0] = word; ln[0] = 4;
    pk[1] = word; ln[1] = 4;
    pk[2] = word; ln[2] = 4;
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1002, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 0xFFFFFFF6u,
       "a handle the shutdown closed is not a handle any more");

    /* and the daemon keeps serving: shutdown closes files, it does not exit */
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1016, NULL, NULL, 0), reply,
                    sizeof reply);
    ok(rlen != 0 && lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 1u,
       "the next request is answered: the process is still reading");

    /* a second shutdown is the same empty list - nothing left to close */
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1017, NULL, NULL, 0), reply,
                    sizeof reply);
    ok(rlen == FS_MSG_HDR + 8u && lg_ccci_rd32(reply + FS_MSG_HDR + 4) == 0u,
       "a second shutdown answers the same empty list");

    fs_path_set_prefix(NULL);
    (void)unlink(ha);
    (void)unlink(hb);
}

/* 0x1002's own arms, read out of the vendor's FUN_00407460: the offset is a
 * signed int, whence above 2 answers -2, a handle that is not open answers -10
 * (its "Invalid handle for %s" arm, not the file-error -9), and a seek the
 * kernel refuses answers the errno code instead of zero. This board's modem
 * seeks -1001 from the end: read as unsigned that is 4 GiB - 1001, which is the
 * whole reason the sign matters. */
static void test_seek_arms(void)
{
    char dir[] = "/tmp/lgmdfs-seek-XXXXXX";
    static uint8_t req[4096];
    static uint8_t reply[8192];
    static uint8_t data[2000];
    struct fs_server srv;
    uint8_t handle[4];
    uint8_t off[4];
    uint8_t whence[4];
    const uint8_t *pk[3];
    uint32_t ln[3];
    char fa[600];
    uint32_t word;
    size_t rlen;
    int fd;

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the seek venue");
        return;
    }
    snprintf(fa, sizeof fa, "%s/record", dir);
    memset(data, 'S', sizeof data);
    fd = open(fa, O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "a 2,000-byte record for the seek arms");
    if (fd < 0)
        return;
    ok(write(fd, data, sizeof data) == (ssize_t)sizeof data, "record filled");
    fs_server_init(&srv);
    plant_slot(&srv, fd, 7u, fa);
    pk[0] = handle; ln[0] = 4;
    pk[1] = off; ln[1] = 4;
    pk[2] = whence; ln[2] = 4;

    /* a handle that is not open: -10, the vendor's own arm */
    lg_ccci_wr32(handle, 0x55u);
    lg_ccci_wr32(off, 0u);
    lg_ccci_wr32(whence, 0u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1002, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 0xFFFFFFF6u,
       "a handle that is not open answers the vendor's -10");

    /* whence above 2 is the op's own refusal, -2 */
    lg_ccci_wr32(handle, 7u);
    lg_ccci_wr32(whence, 3u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1002, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 0xFFFFFFFEu,
       "whence above 2 answers -2, as FUN_00407460 does");

    /* a signed offset a third of a KiB from the end: 2,000 - 1,001 = 999 */
    lg_ccci_wr32(off, (uint32_t)-1001);
    lg_ccci_wr32(whence, 2u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1002, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 999u,
       "a negative offset from the end is signed, not 4 GiB - 1,001");

    /* a seek that works answers where it went */
    lg_ccci_wr32(off, 100u);
    lg_ccci_wr32(whence, 0u);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1002, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0 && lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 100u,
       "a seek that works answers the position it reached");

    /* a seek the kernel refuses answers an error, never a position of zero */
    lg_ccci_wr32(off, (uint32_t)-4096);
    rlen = fs_serve(&srv, req, req_frame(req, 0, 0x1002, pk, ln, 3), reply,
                    sizeof reply);
    ok(rlen != 0, "a seek the kernel refuses is still answered");
    word = lg_ccci_rd32(reply + FS_MSG_HDR + 12);
    ok((int32_t)word < 0, "and it answers the errno code, not zero");

    close(fd);
    srv.fd[0] = -1;
    (void)unlink(fa);
    (void)rmdir(dir);
}

/* A 0x1004 write that fits one frame - [count][handle][data] with a count the
 * packet walk accepts - is one write, and its answer counts the bytes it wrote.
 * The other shape, a write whose data crossed a frame edge, answers the
 * record's declared total instead (serve_write_loose,
 * test_write_first_part_clipped). */
static void test_write_answers_its_own_count(void)
{
    char dir[] = "/tmp/lgmdfs-wrt-XXXXXX";
    static uint8_t req[4096];
    static uint8_t reply[8192];
    struct fs_server srv;
    struct fs_msg_view v;
    uint8_t handle[4];
    uint8_t payload[6];
    uint8_t pad[4];
    const uint8_t *pk[3];
    uint32_t ln[3];
    char fa[600];
    char got[16];
    ssize_t n;
    size_t rlen;
    int fd;

    if (mkdtemp(dir) == NULL) {
        ok(0, "mkdtemp for the single-frame write venue");
        return;
    }
    snprintf(fa, sizeof fa, "%s/record", dir);
    fd = open(fa, O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok(fd >= 0, "a record for the single-frame write");
    if (fd < 0)
        return;
    fs_server_init(&srv);
    plant_slot(&srv, fd, 7u, fa);
    memcpy(payload, "hello!", sizeof payload);
    memset(pad, 0, sizeof pad);
    lg_ccci_wr32(handle, 7u);
    pk[0] = handle; ln[0] = 4;
    pk[1] = payload; ln[1] = sizeof payload;
    pk[2] = pad; ln[2] = sizeof pad;
    memset(reply, 0, sizeof reply);
    rlen = fs_serve(&srv, req,
                    req_frame(req, 0, 0x1004, pk, ln, 3), reply, sizeof reply);
    ok(rlen != 0 && fs_msg_parse(reply, rlen, &v) == 0 &&
           v.op_id == 0xFFFF1004u,
       "a single-frame write is answered");
    ok(lg_ccci_rd32(reply + FS_MSG_HDR + 4) == 2u,
       "with a status and a count, as the vendor does");
    ok(lg_ccci_rd32(reply + FS_MSG_HDR + 20) == (uint32_t)sizeof payload,
       "and the count is the bytes this frame carried");
    ok(lseek(fd, 0, SEEK_SET) == 0 && (n = read(fd, got, sizeof got)) == 6 &&
           memcmp(got, "hello!", 6) == 0,
       "which are the bytes on disk");
    (void)n;
    close(fd);
    srv.fd[0] = -1;
    (void)unlink(fa);
    (void)rmdir(dir);
}

/* The log has to name every op the dispatcher serves. Measured 2026-11-14: 116
 * Shutdowns and 114 Restores were served correctly and the log called all of
 * them "name=unknown", because only the dispatcher knew them - a served op the
 * log calls unknown is a measurement that lies about itself, and the cell's
 * first reading was wrong because of it.
 *
 * The enumeration is behavioural: a frame carrying an op and a zero packet
 * count is answered with the dispatcher's "unknown op" arm (-2, one 4-byte
 * element) exactly when the op is not in its switch, and with something else
 * when it is. Comparing that per-op verdict with fs_op_name's is the join the
 * two tables have to keep - and it catches an op added to one of them only. */
static void test_every_served_op_is_named(void)
{
    uint8_t req[64];
    uint8_t reply[256];
    struct fs_server s;
    unsigned op;
    int served = 0;

    fs_server_init(&s);
    fs_serve_set_talk(0);   /* 256 probes: their log lines are not the point */
    for (op = 0x1000u; op <= 0x10FFu; op++) {
        int on_the_wire;
        int in_the_log;
        size_t rlen;
        char what[96];

        memset(req, 0, sizeof req);
        lg_ccci_wr32(req + 16, op);
        rlen = fs_serve_emit(&s, req, 24u, reply, sizeof reply, NULL, NULL);
        on_the_wire = rlen == FS_MSG_HDR + 16u &&
                      lg_ccci_rd32(reply + FS_MSG_HDR + 4) == 1u &&
                      lg_ccci_rd32(reply + FS_MSG_HDR + 12) == 0xFFFFFFFEu;
        in_the_log = strcmp(fs_op_name(op), "unknown") == 0;
        if (!on_the_wire)
            served++;
        snprintf(what, sizeof what,
                 "op 0x%04x: the log %s it, the wire %s it", op,
                 in_the_log ? "does not name" : "names",
                 on_the_wire ? "calls unknown" : "serves");
        ok(on_the_wire == in_the_log, what);
    }
    ok(served >= 10, "the scan has to find the ops the modem actually asks");
    ok(strcmp(fs_op_name(0x1017), "shutdown") == 0,
       "the log names 0x1017 shutdown, which is the name the cell counted");
    ok(strcmp(fs_op_name(0x1021), "restore") == 0,
       "the log names 0x1021 restore, likewise");
    fs_serve_set_talk(1);
}

int main(void)
{
    test_parse();
    test_reply();
    test_packet_reply();
    test_reply_tag();
    test_resolve();
    test_hostile_packet_length();
    test_serve_dispatch();
    test_open_echo();
    test_wakeup_answer();
    test_root_prefix();
    test_create_dir();
    test_frame_read();
    test_copy_path();
    test_bulk_stream();
    test_write_continuation();
    test_write_first_part_clipped();
    test_part_filling_the_wire_is_held();
    test_continuation_without_zero_word();
 test_cmpt_continuation_writes_its_framing_words();
    test_cont_head_word_is_payload();
    test_composite_steps();
    test_cmpt_stream();
    test_path_queries();
    test_find_listing();
    test_cmpt_missing();
    test_params();
    test_handle_numbering();
    test_table_full_keeps_writing();
    test_port_write_bounded();
    test_binregion();
    test_move_flags();
    test_names();
    test_shutdown_op();
    test_seek_arms();
    test_write_answers_its_own_count();
    test_every_served_op_is_named();
    printf("test_lg6151m_mdfs: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
