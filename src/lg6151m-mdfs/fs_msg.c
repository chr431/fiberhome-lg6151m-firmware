/* V5-owned CCCI file-service message framing. Original code, MIT. */
#include "fs_msg.h"

#include <string.h>
#include <unistd.h>

/* Op numbers are filled from a captured session; see fs_msg.h. */
struct fs_op_ent {
    uint32_t id;
    const char *name;
};

/* Measured on a cold boot at the vendor daemon's own debug level: the ids and
 * the handler that served each one (docs/investigations/ccci-rpcd-fsd.md). */
static const struct fs_op_ent fs_ops[] = {
    { 0x1001, "open" },
    { 0x1002, "seek" },
    { 0x1003, "read" },
    { 0x1011, "open-echo" },
    { 0x1004, "write" },
    { 0x1005, "close" },
    { 0x1007, "createdir" },
    { 0x1008, "removedir" },
    { 0x1009, "getfilesize" },
    { 0x100c, "move-delete" },
    { 0x1022, "cmpt-read" },
    { 0x1024, "cmpt-write" },
    { 0x1016, "wakeup" },
    { 0x1017, "shutdown" },
    { 0x1021, "restore" },
    /* Measured 2026-11-15 (round fifty-nine): a healthy vendor boot asks
     * 0x1010 27 times, 0x1012 four, 0x1025 once. 0x1012 was logged here as
     * "setattr" until 2026-11-30: in the vendor's dispatch it is FindFirst
     * (0x1013 FindNext, 0x1014 FindClose), the directory listing the modem
     * asks for its certificate stores - see fs_serve.c for the five path
     * queries as the vendor serves them. */
    { 0x1010, "getattr" },
    { 0x1012, "findfirst" },
    { 0x1013, "findnext" },
    { 0x1014, "findclose" },
    { 0x1025, "filedetail" },
};

int fs_msg_parse(const uint8_t *buf, size_t len, struct fs_msg_view *out)
{
    struct ccci_port_frame f;

    if (out == NULL)
        return -1;
    if (ccci_frame_split(buf, len, CCCI_HDR_LEN, &f) != 0)
        return -1;
    if (f.payload_len < sizeof(uint32_t))
        return -1;
    out->slot = 0;
    out->op_id = lg_ccci_rd32(f.payload);
    out->data = f.payload + 4;
    out->data_len = f.payload_len - 4;
    out->channel = f.channel;
    out->frame_len = f.data1;
    /* Header word 12: the modem's tag. It is not the driver's - the frame the
     * modem sends reaches user space with it intact, and the vendor's replies
     * carry the request's value back (see fs_msg.h). */
    out->reserved = (len >= CCCI_HDR_LEN) ? lg_ccci_rd32(buf + 12) : 0u;
    return 0;
}

/* Four-byte padding without wrapping a 32-bit length to zero. */
static int pad4(uint32_t n, size_t *out)
{
    uint64_t padded = ((uint64_t)n + 3u) & ~(uint64_t)3u;

    if (padded > (uint64_t)SIZE_MAX)
        return -1;
    *out = (size_t)padded;
    return 0;
}

/* Request word 8 + 1, stamped into the header of every reply. The daemon is
 * single-threaded and answers one request at a time, so one word is enough. */
static uint32_t reply_ack = 1u;

/* Header word 12 of the request, written back unchanged on every reply frame.
 * Zero for almost every op - but not for all of them, and a served op whose
 * reply differs from the vendor's in a header word is a contract gap whether or
 * not this board's modem happens to complain (fs_msg.h has the measurement). */
static uint32_t reply_resv = 0u;

void fs_msg_note_request(uint32_t hdr_word8, uint32_t hdr_word12)
{
    reply_ack = hdr_word8 + 1u;
    reply_resv = hdr_word12;
}

uint32_t fs_msg_reply_ack(void)
{
    return reply_ack;
}

uint32_t fs_msg_reply_resv(void)
{
    return reply_resv;
}

/* Word 4 of the port header is the frame's own length. The vendor fills it on
 * every frame it writes - 114 of 114 in
 * _local/evidence/2026-11-13-ccci-daemons/a18-dev{5,7}-vendor-fsd.log, and the
 * modem fills the same word on its requests (a 72-byte open arrives with `48 00
 * 00 00` there) - and the splitter below writes it too, because that one was
 * copied from a vendor stream. Only these two single-frame builders left it
 * zero, which is the one field of a reply no capture ever compared: the replay
 * checks a frame's op, count, lengths and elements, not its header. Measured
 * 2026-11-15, round forty-three. */
size_t fs_msg_build_reply(uint8_t *buf, size_t cap, uint32_t slot,
                          uint32_t op_id, const uint8_t *data, size_t n)
{
    uint8_t body[CCCI_PORT_MAX];
    size_t total = 4 + n;

    if (buf == NULL)
        return 0;
    if (total > sizeof body)
        return 0;
    if (n != 0 && data == NULL)
        return 0;
    lg_ccci_wr32(body, op_id);
    if (n != 0)
        memcpy(body + 4, data, n);
    if (cap < FS_MSG_HDR + total)
        return 0;
    (void)slot; /* no slot word on the wire; kept for call-site symmetry */
    memset(buf, 0, FS_MSG_HDR);
    lg_ccci_wr32(buf + 8, reply_ack);
    lg_ccci_wr32(buf + 12, reply_resv);
    lg_ccci_wr32(buf + 4, (uint32_t)(FS_MSG_HDR + total));
    memcpy(buf + FS_MSG_HDR, body, total);
    return FS_MSG_HDR + total;
}

/* The vendor's own root table, read out of ccci_fsd rather than inferred.
 *
 * Two arrays of nine entries, index for index, at file offsets 0xf554 (the wire
 * prefixes, "Z:" .. "R:") and 0x20018 (the host directories, 36 bytes a row);
 * the pointer array that joins them is at 0xf600. FUN_00406218 (0x1007,
 * CreateDir) and FUN_00408554 (0x1001, open) both walk it the same way: match
 * the converted modem path against prefix[i], take the rest from
 * prefix[i] + strlen(prefix[i]), and join it onto root[i].
 *
 * Only Z, X, Y and T had been measured before 2026-11-14; the other five rows
 * were in the table all along and were wrong here as "unknown drive" - an open
 * on V: (md_cmn), W: or R: (firmware) or U: (mdlpm) failed closed with -19.
 * The old ninth row also read "/vendor/" where the vendor says "/vendor/etc/md".
 * The modem does ask for S: on every boot: 0x1007 "S:\\mdota", twice per boot in
 * each of nine captured boots. */
static const struct {
    char drive;
    const char *root;
} fs_roots[] = {
    { 'Z', "/mnt/vendor/nvdata/md" },
    { 'X', "/mnt/vendor/protect_f/md" },
    { 'Y', "/mnt/vendor/protect_s/md" },
    { 'W', "/vendor/firmware" },
    { 'V', "/mnt/vendor/nvdata/md_cmn" },
    { 'U', "/mnt/vendor/mdlpm" },
    { 'T', "/mnt/vendor/mdota2" },
    { 'S', "/mnt/vendor" },
    { 'R', "/vendor/etc/md" },
};

const char *fs_root_at(size_t idx)
{
    return idx < sizeof fs_roots / sizeof fs_roots[0] ? fs_roots[idx].root : NULL;
}

char fs_root_drive(size_t idx)
{
    return idx < sizeof fs_roots / sizeof fs_roots[0] ? fs_roots[idx].drive : '\0';
}

size_t fs_root_count(void)
{
    return sizeof fs_roots / sizeof fs_roots[0];
}

static const char *fs_root_prefix = "";

void fs_path_set_prefix(const char *prefix)
{
    fs_root_prefix = (prefix == NULL) ? "" : prefix;
}

const char *fs_path_prefix(void)
{
    return fs_root_prefix;
}

/* prefix + root into out at n. Returns the new length, or 0 when it does not
 * fit - never a valid answer, because a root is never empty. The join is a
 * plain concatenation: --roots /tmp/bench puts Z: in
 * /tmp/bench/mnt/vendor/nvdata/md, and nothing here guesses about
 * separators. */
static size_t put_root(const char *root, char *out, size_t n, size_t cap)
{
    const char *p;

    for (p = fs_root_prefix; *p != '\0'; p++) {
        if (n + 1 >= cap)
            return 0;
        out[n++] = *p;
    }
    for (p = root; *p != '\0'; p++) {
        if (n + 1 >= cap)
            return 0;
        out[n++] = *p;
    }
    return n;
}

/* A modem path is a drive prefix and components beneath one of our roots.
 * A component named `.` or `..` escapes that root when the host later calls
 * open(2), so it is refused here before any syscall sees the joined path.
 * Backslash is the modem's separator. `nv..` is an ordinary name, not `..`. */
static int path_rest(const char *modem, const char **rest)
{
    const char *p;

    if (modem == NULL || modem[0] == '\0' || modem[1] != ':')
        return -1;
    p = modem + 2;
    if (*p != '\0' && *p != '/' && *p != '\\')
        return -1;
    while (*p != '\0') {
        const char *start;
        size_t len;

        while (*p == '/' || *p == '\\')
            p++;
        start = p;
        while (*p != '\0' && *p != '/' && *p != '\\')
            p++;
        len = (size_t)(p - start);
        if ((len == 1u && start[0] == '.') ||
            (len == 2u && start[0] == '.' && start[1] == '.'))
            return -1;
    }
    *rest = modem + 2;
    return 0;
}

int fs_path_resolve_any(const char *modem, char *out, size_t cap, int *root_idx)
{
    size_t i;
    const char *rest;

    if (out == NULL || cap == 0 || path_rest(modem, &rest) != 0)
        return -1;
    for (i = 0; i < fs_root_count(); i++) {
        size_t n;
        const char *p;

        n = put_root(fs_root_at(i), out, 0, cap);
        if (n == 0)
            return -1;
        for (p = rest; *p != '\0'; p++) {
            char ch = (*p == '\\') ? '/' : *p;

            if (ch == '/' && n != 0 && out[n - 1] == '/')
                continue;
            if (n + 1 >= cap)
                return -1;
            out[n++] = ch;
        }
        out[n] = '\0';
        if (access(out, F_OK) == 0) {
            if (root_idx != NULL)
                *root_idx = (int)i;
            return 0;
        }
    }
    return -1;
}

int fs_path_resolve(const char *modem, char *out, size_t cap)
{
    size_t i;
    size_t n = 0;
    const char *rest;

    if (out == NULL || cap == 0 || path_rest(modem, &rest) != 0)
        return -1;
    for (i = 0; i < sizeof fs_roots / sizeof fs_roots[0]; i++) {
        if (fs_roots[i].drive != modem[0])
            continue;
        n = put_root(fs_roots[i].root, out, 0, cap);
        if (n == 0)
            return -1;
        /* the remainder is the modem path after "X:" */
        for (; *rest != '\0'; rest++) {
            char ch = *rest;

            if (ch == '\\')
                ch = '/';
            /* collapse a duplicate separator after the root */
            if (ch == '/' && n != 0 && out[n - 1] == '/')
                continue;
            if (n + 1 >= cap)
                return -1;
            out[n++] = ch;
        }
        out[n] = '\0';
        return 0;
    }
    return -1;
}

/* A packet list is one frame (the streamed ones go through fs_stream_packets),
 * so its word 4 is the whole frame's length like every other reply's - see the
 * note on fs_msg_build_reply. */
size_t fs_reply_packets(uint8_t *buf, size_t cap, uint32_t slot, uint32_t op_id,
                        const struct fs_packet *pkt, uint32_t count)
{
    size_t off = 8;
    uint32_t i;

    if (buf == NULL || cap < FS_MSG_HDR)
        return 0;
    if (count != 0 && pkt == NULL)
        return 0;
    for (i = 0; i < count; i++) {
        if (pkt[i].len != 0 && pkt[i].data == NULL)
            return 0;
        {
            size_t padded;

            if (pad4(pkt[i].len, &padded) != 0 || padded > SIZE_MAX - 4u ||
                off > SIZE_MAX - 4u - padded)
                return 0;
            off += 4u + padded;
        }
    }
    if (cap < FS_MSG_HDR + off)
        return 0;
    (void)slot; /* no slot word on the wire */
    memset(buf, 0, FS_MSG_HDR);
    lg_ccci_wr32(buf + 8, reply_ack);
    lg_ccci_wr32(buf + 12, reply_resv);
    lg_ccci_wr32(buf + FS_MSG_HDR, op_id | 0xFFFF0000u);
    lg_ccci_wr32(buf + FS_MSG_HDR + 4, count);
    lg_ccci_wr32(buf + 4, (uint32_t)(FS_MSG_HDR + off));
    off = 8;
    for (i = 0; i < count; i++) {
        size_t padded = 0;
        uint8_t *dst = buf + FS_MSG_HDR + off;

        (void)pad4(pkt[i].len, &padded);
        lg_ccci_wr32(dst, pkt[i].len);
        if (pkt[i].len != 0)
            memcpy(dst + 4, pkt[i].data, pkt[i].len);
        memset(dst + 4 + pkt[i].len, 0, padded - pkt[i].len);
        off += 4u + padded;
    }
    return FS_MSG_HDR + off;
}

size_t fs_op_count(void)
{
    return sizeof fs_ops / sizeof fs_ops[0];
}

const char *fs_op_name(uint32_t op_id)
{
    size_t i;

    for (i = 0; i < fs_op_count(); i++) {
        if (fs_ops[i].id == op_id)
            return fs_ops[i].name;
    }
    return "unknown";
}
