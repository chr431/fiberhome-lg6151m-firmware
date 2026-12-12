/* V5-owned CCCI RPC message framing. Original code, MIT. */
#include "rpc_msg.h"

#include <string.h>

int rpc_msg_parse(const uint8_t *buf, size_t len, struct rpc_msg_view *out)
{
    struct ccci_port_frame f;

    if (out == NULL)
        return -1;
    if (ccci_frame_split(buf, len, RPC_MSG_HDR, &f) != 0)
        return -1;
    if (f.payload_len < 2u * sizeof(uint32_t))
        return -1;
    out->op_id = lg_ccci_rd32(f.payload);
    out->packet_count = lg_ccci_rd32(f.payload + 4);
    out->data = f.payload + 8;
    out->data_len = f.payload_len - 8;
    out->channel = f.channel;
    out->frame_len = f.data1;
    return 0;
}

int rpc_reply_add(struct rpc_reply *reply, const void *data, uint32_t len)
{
    struct rpc_packet *p;

    if (reply == NULL || reply->count >= RPC_MAX_PACKETS)
        return -1;
    if (len > RPC_MAX_PACKET_LEN)
        return -1;
    if (len != 0 && data == NULL)
        return -1;
    p = &reply->pkt[reply->count++];
    p->len = len;
    if (len != 0)
        memcpy(p->data, data, len);
    return 0;
}

size_t rpc_msg_build_reply(uint8_t *buf, size_t cap, uint32_t op_id,
                           const struct rpc_reply *reply)
{
    size_t off = 8;
    uint32_t i;

    if (buf == NULL || reply == NULL)
        return 0;
    for (i = 0; i < reply->count; i++)
        off += 4u + ((reply->pkt[i].len + 3u) & ~3u);
    if (cap < RPC_MSG_HDR + off)
        return 0;
    memset(buf, 0, RPC_MSG_HDR);
    /* Word 4 of the port header is the frame's own length. Both vendor
     * daemons fill it on every frame - 114 of 114 in the file service's two
     * captured boots and 135 of 135 in the responder's - and the modem fills
     * it on its own requests, so a zero there is a header no capture carries.
     * Measured 2026-11-15, round forty-three. */
    lg_ccci_wr32(buf + 4, (uint32_t)(RPC_MSG_HDR + off));
    lg_ccci_wr32(buf + RPC_MSG_HDR, op_id | RPC_REPLY_MARK);
    lg_ccci_wr32(buf + RPC_MSG_HDR + 4, reply->count);
    off = 8;
    for (i = 0; i < reply->count; i++) {
        const struct rpc_packet *p = &reply->pkt[i];
        size_t padded = (p->len + 3u) & ~3u;
        uint8_t *dst = buf + RPC_MSG_HDR + off;

        lg_ccci_wr32(dst, p->len);
        if (p->len != 0)
            memcpy(dst + 4, p->data, p->len);
        memset(dst + 4 + p->len, 0, padded - p->len);
        off += 4u + padded;
    }
    return RPC_MSG_HDR + off;
}

const char *rpc_op_name(uint32_t op_id)
{
    switch (op_id) {
    case RPC_OP_QUERY_AP_SYS_PROPERTY: return "ap-sys-property";
    case RPC_OP_SAR_TABLE_IDX_QUERY: return "sar-table-idx";
    case RPC_OP_AMMS_DRDI_CONTROL: return "amms-drdi";
    default: return "unknown";
    }
}
