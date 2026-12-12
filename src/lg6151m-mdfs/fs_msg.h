/* V5-owned CCCI file-service message framing.
 *
 * Original code, MIT. Independent implementation: the port and its extra
 * header word come from V5's own kernel (port_cfg.c:63-65 declares ccci_fs
 * with PORT_F_USER_HEADER; port_proxy.c:217-218 and :612-613 reserve one extra
 * 32-bit word in the header region). The op numbering is measured, not
 * assumed: the table below is filled from a captured session and every id in
 * it cites the capture in docs/investigations/ccci-rpcd-fsd.md.
 *
 * A file-service message is one CCCI frame:
 *   [ccci_header 16 B][u32 slot][u32 op_id][u8 data[]]
 *
 * "slot" is the word the driver reserves for this port; the vendor daemon logs
 * it as fs_buf_idx and echoes it back on the reply.
 */
#ifndef LG_MDFS_FS_MSG_H
#define LG_MDFS_FS_MSG_H

#include <stddef.h>
#include <stdint.h>

#include "lg_ccci.h"

#ifdef __cplusplus
extern "C" {
#endif

/* On the wire the op id follows the 16-byte CCCI header directly: the extra
 * word the driver reserves for this port (port_proxy.c:217) is not present in
 * the frames the modem sends or in the replies the vendor writes, measured on
 * device 2026-11-13. FS_MSG_HDR is therefore the plain CCCI header. */
#define FS_MSG_HDR CCCI_HDR_LEN

struct fs_msg_view {
    uint32_t slot;      /* the port's extra header word */
    uint32_t op_id;
    const uint8_t *data;
    size_t data_len;
    uint32_t channel;
    uint32_t frame_len;
    uint32_t reserved;  /* header word 12: the modem's own tag, echoed back */
};

/* Parse one frame read from /dev/ccci_fs. Returns 0, or -1 when the buffer is
 * shorter than the header region plus the op id. */
int fs_msg_parse(const uint8_t *buf, size_t len, struct fs_msg_view *out);

/* Build a reply: slot echoed, then op_id, then n bytes of data. Returns the
 * frame length, or 0 on error. */
size_t fs_msg_build_reply(uint8_t *buf, size_t cap, uint32_t slot,
                          uint32_t op_id, const uint8_t *data, size_t n);

/* The reply's header word 8 acknowledges the request's, and the vendor writes
 * the request's own word + 1 there: 0x8023000e -> 0x8023000f, 0x8024000e ->
 * 0x8024000f, 0x8023000e -> 0x8023000f, all three read out of the daemon's own
 * write() bytes in the capture (.../a18-dev5-vendor-fsd.log), so the kernel
 * does not supply this word. Both reply builders stamp it from the request
 * noted here; a build or test that never notes one stamps 1. */
void fs_msg_note_request(uint32_t hdr_word8, uint32_t hdr_word12);
uint32_t fs_msg_reply_ack(void);

/* Header word 12 is the modem's own tag, and the vendor echoes it verbatim.
 * The modem sets it on a few requests only - 1 on the wildcard directory
 * question 0x1012 (T:\misc_data\cacerts\tls\*.*, asked four times in one
 * healthy vendor boot), 2 on the one 0x101c it asks - and leaves it zero on
 * every other request measured, which is why a daemon that always writes zero
 * looked right for nineteen rounds: 4,700 of 4,705 replies in one vendor boot
 * carry zero there. Byte for byte on the wire, 2026-11-15:
 * _local/evidence/2026-11-15-fsd-reply-diff/vendor.trace frame 223 is the
 * vendor's 0x1012 answer with 01 00 00 00 at offset 12 where this daemon wrote
 * 00 00 00 00, and the modem had asked with 01 00 00 00 at the same offset
 * (mdfs.rx raw of the same request). Both builders and the stream writer take
 * the word from here. */
uint32_t fs_msg_reply_resv(void);

/* One reply packet. */
struct fs_packet {
    uint32_t len;
    const uint8_t *data;
};

/* Build a reply from a packet list, the shape every measured reply uses:
 *   [ccci 16][op_id | 0xffff0000][count][(u32 len, bytes padded to 4)...]
 * The slot word is echoed. Returns the frame length, or 0 when it does not
 * fit or a packet is malformed. */
size_t fs_reply_packets(uint8_t *buf, size_t cap, uint32_t slot, uint32_t op_id,
                        const struct fs_packet *pkt, uint32_t count);

/* Name of an op id, or "unknown". The table is empty until a captured session
 * numbers the ops; an empty table is a statement, not a placeholder. */
const char *fs_op_name(uint32_t op_id);

/* Number of op ids the table knows. */
size_t fs_op_count(void);

/* Resolve a modem path onto one of the vendor's nine roots. The table is the
 * vendor's own, index for index (Z X Y W V U T S R -> nvdata/md, protect_f/md,
 * protect_s/md, /vendor/firmware, nvdata/md_cmn, mdlpm, mdota2, /mnt/vendor,
 * /vendor/etc/md); a drive outside it returns -1 so a caller fails closed
 * instead of writing to a guessed directory. Both separators are accepted.
 * Returns 0 on success, -1 for an unknown drive or a path that does not fit. */
int fs_path_resolve(const char *modem, char *out, size_t cap);

/* Resolve a path whose drive letter is not in the measured table: try every one
 * of the nine roots and take the first where the path exists. Returns 0 and the
 * index of the root used, or -1. */
int fs_path_resolve_any(const char *modem, char *out, size_t cap, int *root_idx);

/* Put every FsRootDir under one directory. A recorded trace can then be
 * replayed against a fixture tree instead of the device's real NVRAM, which
 * is the only way to check a refusal for a path we must not touch. Unset in
 * production: the roots below stay the only place a modem path can land. */
void fs_path_set_prefix(const char *prefix);
const char *fs_path_prefix(void);

/* The root at one index of the vendor's table, or NULL; and the drive letter
 * that names it ('\0' past the end). Index order is the vendor's, which is what
 * 0x1007's CreateDir walk relies on. */
const char *fs_root_at(size_t idx);
char fs_root_drive(size_t idx);
size_t fs_root_count(void);

#ifdef __cplusplus
}
#endif

#endif /* LG_MDFS_FS_MSG_H */
