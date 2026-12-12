/* V5-owned CCCI RPC message framing.
 *
 * Original code, MIT. Independent implementation: the layout comes from V5's
 * own kernel (port_cfg.c:187-191 for the port, port_proxy.c:480-711 for the
 * header) and from a measured session (LD_PRELOAD capture, 2026-11-13), not
 * from vendor headers.
 *
 * A user-space RPC message is one CCCI frame (see common/lg_ccci.h):
 *
 *   request:  [ccci_header 16 B][u32 op_id][u32 packet_count][(u32 len, bytes)*]
 *   reply:    [ccci_header 16 B][u32 op_id | 0xffff0000][u32 packet_count]
 *                              [(u32 len, bytes)*]
 *
 * Each packet is length-prefixed and padded to four bytes. The port is declared
 * PORT_F_USER_HEADER, so the 16-byte header is part of what user space reads
 * and part of what it must write back; the driver fills data[1] and channel
 * (port_proxy.c:661-667), so a reply leaves both zero.
 *
 * The copy-path byte order puts the channel in byte 0 of the header's third
 * word and a transaction counter above it; the driver overwrites that word on
 * write, so a responder must not depend on it.
 */
#ifndef LG_RPCD_RPC_MSG_H
#define LG_RPCD_RPC_MSG_H

#include <stddef.h>
#include <stdint.h>

#include "lg_ccci.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RPC_MSG_HDR CCCI_HDR_LEN
#define RPC_MSG_HEADER RPC_MSG_HDR /* historical name, same value */

/* Op ids the kernel forwards to user space (port_rpc.c:1587-1594). */
#define RPC_OP_QUERY_AP_SYS_PROPERTY 0x400Fu
#define RPC_OP_SAR_TABLE_IDX_QUERY   0x4010u
#define RPC_OP_AMMS_DRDI_CONTROL     0x4014u

/* Replies carry the op id with this word OR-ed in (measured). */
#define RPC_REPLY_MARK 0xFFFF0000u
#define RPC_MAX_PACKETS 4u
#define RPC_MAX_PACKET_LEN 128u

struct rpc_msg_view {
    uint32_t op_id;
    uint32_t packet_count;
    const uint8_t *data;   /* first packet */
    size_t data_len;
    uint32_t channel;
    uint32_t frame_len;
};

struct rpc_packet {
    uint32_t len;
    uint8_t data[RPC_MAX_PACKET_LEN];
};

struct rpc_reply {
    uint32_t count;
    struct rpc_packet pkt[RPC_MAX_PACKETS];
};

/* Parse one frame read from /dev/ccci_rpc. Returns 0, or -1 when the buffer is
 * shorter than a header plus the two message words. */
int rpc_msg_parse(const uint8_t *buf, size_t len, struct rpc_msg_view *out);

/* Build a reply into buf. Returns the frame length, or 0 on error. */
size_t rpc_msg_build_reply(uint8_t *buf, size_t cap, uint32_t op_id,
                           const struct rpc_reply *reply);

/* Append one packet to a reply. Returns 0, or -1 when it does not fit. */
int rpc_reply_add(struct rpc_reply *reply, const void *data, uint32_t len);

const char *rpc_op_name(uint32_t op_id);

#ifdef __cplusplus
}
#endif

#endif /* LG_RPCD_RPC_MSG_H */
