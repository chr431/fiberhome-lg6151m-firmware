/* libmipc frame codec: 16-byte header + 8-byte aligned TLV stream.
 *
 * Original code, MIT. See mipc.h for the layout and the evidence trail.
 */
#include "mipc.h"

#include <string.h>

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int mipc_hdr_encode(const struct mipc_hdr *h, uint8_t out[MIPC_HDR_LEN])
{
    if (h == NULL || out == NULL) {
        return -1;
    }
    put_u32(out + 0, h->magic);
    put_u32(out + 4, h->seq);
    out[8] = h->type;
    out[9] = h->reserved;
    put_u16(out + 10, h->msgid);
    put_u16(out + 12, h->txid);
    put_u16(out + 14, h->len);
    return 0;
}

int mipc_hdr_decode(const uint8_t *buf, size_t len, struct mipc_hdr *h)
{
    if (buf == NULL || h == NULL || len < MIPC_HDR_LEN) {
        return -1;
    }
    h->magic = get_u32(buf + 0);
    h->seq = get_u32(buf + 4);
    h->type = buf[8];
    h->reserved = buf[9];
    h->msgid = get_u16(buf + 10);
    h->txid = get_u16(buf + 12);
    h->len = get_u16(buf + 14);
    return 0;
}

size_t mipc_frame_size(size_t plen)
{
    return MIPC_HDR_LEN + plen;
}

int mipc_frame_encode(uint16_t msgid, uint16_t txid, uint8_t type,
                      const void *payload, size_t plen,
                      uint8_t *out, size_t outsz)
{
    struct mipc_hdr h;
    size_t total;

    if (out == NULL || plen > MIPC_MAX_PAYLOAD) {
        return -1;
    }
    if (payload == NULL && plen > 0) {
        return -1;
    }
    total = mipc_frame_size(plen);
    if (outsz < total) {
        return -1;
    }
    memset(&h, 0, sizeof h);
    h.magic = MIPC_MAGIC;
    h.seq = 0;
    h.type = type;
    h.reserved = 0;
    h.msgid = msgid;
    h.txid = txid;
    h.len = (uint16_t)plen;
    if (mipc_hdr_encode(&h, out) != 0) {
        return -1;
    }
    if (plen > 0) {
        memcpy(out + MIPC_HDR_LEN, payload, plen);
    }
    return (int)total;
}

int mipc_frame_decode(const uint8_t *buf, size_t len, struct mipc_frame *out)
{
    struct mipc_hdr h;
    size_t need;

    if (buf == NULL || out == NULL) {
        return -1;
    }
    if (len < MIPC_HDR_LEN) {
        return -4;
    }
    if (mipc_hdr_decode(buf, len, &h) != 0) {
        return -1;
    }
    if (h.magic != MIPC_MAGIC) {
        return -2;
    }
    if (h.len > MIPC_MAX_PAYLOAD) {
        return -3;
    }
    need = mipc_frame_size((size_t)h.len);
    if (len < need) {
        return -4;
    }
    out->hdr = h;
    out->payload = buf + MIPC_HDR_LEN;
    out->payload_len = (size_t)h.len;
    return (int)need;
}

int mipc_frame_sync(const uint8_t *buf, size_t len)
{
    if (buf == NULL) {
        return -1;
    }
    for (size_t i = 0; i + 4 <= len; i++) {
        if (get_u32(buf + i) == MIPC_MAGIC) {
            return (int)i;
        }
    }
    return -1;
}

uint16_t mipc_rsp_msgid(uint16_t msgid)
{
    return (uint16_t)((msgid + 1u) & 0xffffu);
}

uint16_t mipc_default_txid(uint16_t msgid)
{
    return (msgid & MIPC_MSGID_ASYNC) != 0u ? MIPC_TXID_ASYNC : 0u;
}

/* ---- TLV --------------------------------------------------------------- */

size_t mipc_tlv_size(size_t vlen)
{
    return (vlen + 4u + 7u) & ~(size_t)7u;
}

int mipc_tlv_put(uint8_t *buf, size_t bufsz, size_t off, uint16_t tag,
                 const void *val, size_t len, size_t *next)
{
    size_t rec;
    size_t end;

    if (buf == NULL || next == NULL || (val == NULL && len > 0)) {
        return -1;
    }
    if (len > MIPC_MAX_PAYLOAD) {
        return -1;
    }
    rec = mipc_tlv_size(len);
    if (off > bufsz || rec > bufsz - off) {
        return -1;
    }
    put_u16(buf + off, tag);
    put_u16(buf + off + 2, (uint16_t)len);
    if (len > 0) {
        memcpy(buf + off + 4, val, len);
    }
    end = off + 4u + len;
    while (end < off + rec) {
        buf[end++] = 0;
    }
    *next = off + rec;
    return 0;
}

uint16_t mipc_tlv_key(uint16_t tag)
{
    return (uint16_t)(tag & MIPC_TLV_KEY_MASK);
}

int mipc_tlv_get(const uint8_t *p, size_t n, uint16_t tag,
                 const uint8_t **val, size_t *len)
{
    size_t off = 0;
    uint16_t key = mipc_tlv_key(tag);
    uint16_t t;
    const uint8_t *v;
    size_t l;

    while (mipc_tlv_iter(p, n, &off, &t, &v, &l) == 1) {
        if (mipc_tlv_key(t) == key) {
            if (val != NULL) {
                *val = v;
            }
            if (len != NULL) {
                *len = l;
            }
            return 0;
        }
    }
    return -1;
}

int mipc_tlv_iter(const uint8_t *p, size_t n, size_t *off, uint16_t *tag,
                  const uint8_t **val, size_t *len)
{
    size_t o;
    size_t l;

    if (p == NULL || off == NULL) {
        return -1;
    }
    o = *off;
    if (o + 4u > n) {
        return 0;
    }
    l = get_u16(p + o + 2);
    if (l > 0x1000u || o + 4u + l > n) {
        return -1;
    }
    if (tag != NULL) {
        *tag = get_u16(p + o);
    }
    if (val != NULL) {
        *val = p + o + 4;
    }
    if (len != NULL) {
        *len = l;
    }
    *off = o + mipc_tlv_size(l);
    return 1;
}

int mipc_tlv_result(const uint8_t *p, size_t n, uint32_t *rc)
{
    const uint8_t *v;
    size_t l;

    if (mipc_tlv_get(p, n, 0x0000, &v, &l) != 0 || l < 4) {
        return -1;
    }
    if (rc != NULL) {
        *rc = get_u32(v);
    }
    return 0;
}

/* ---- rx reassembly ----------------------------------------------------- */

void mipc_rx_reset(struct mipc_rx *rx)
{
    if (rx == NULL) {
        return;
    }
    rx->have = 0;
    rx->dropped = 0;
}

int mipc_rx_feed(struct mipc_rx *rx, const uint8_t *data, size_t len)
{
    if (rx == NULL || (data == NULL && len > 0)) {
        return -1;
    }
    if (len > sizeof rx->buf) {
        rx->dropped += len - sizeof rx->buf;
        data += len - sizeof rx->buf;
        len = sizeof rx->buf;
        rx->have = 0;
    }
    if (rx->have + len > sizeof rx->buf) {
        /* Keep the newest bytes: a fresh frame cannot be older than a partial
         * one that never completed. */
        size_t keep = 0;
        if (len < sizeof rx->buf) {
            keep = sizeof rx->buf - len;
        }
        if (keep > rx->have) {
            keep = rx->have;
        }
        rx->dropped += rx->have - keep;
        memmove(rx->buf, rx->buf + (rx->have - keep), keep);
        rx->have = keep;
    }
    memcpy(rx->buf + rx->have, data, len);
    rx->have += len;
    return 0;
}

int mipc_rx_next(struct mipc_rx *rx, struct mipc_frame *out)
{
    int sync;
    int used;

    if (rx == NULL || out == NULL) {
        return -1;
    }
    if (rx->have < MIPC_HDR_LEN) {
        return 0;
    }
    sync = mipc_frame_sync(rx->buf, rx->have);
    if (sync < 0) {
        /* Nothing usable; keep a tail shorter than a header in case the magic
         * straddles the next read. */
        if (rx->have > 3) {
            rx->dropped += rx->have - 3;
            memmove(rx->buf, rx->buf + (rx->have - 3), 3);
            rx->have = 3;
        }
        return -1;
    }
    if (sync > 0) {
        rx->dropped += (unsigned long)sync;
        memmove(rx->buf, rx->buf + sync, rx->have - (size_t)sync);
        rx->have -= (size_t)sync;
    }
    used = mipc_frame_decode(rx->buf, rx->have, out);
    if (used == -4) {
        return 0;
    }
    if (used < 0) {
        /* Bad length: skip the magic and resynchronise. */
        rx->dropped += 1;
        memmove(rx->buf, rx->buf + 1, rx->have - 1);
        rx->have -= 1;
        return -1;
    }
    /* Copy the frame out before consuming it: the consume memmove would
     * otherwise overwrite the payload the caller is about to read. */
    memcpy(rx->frame, rx->buf, (size_t)used);
    out->payload = rx->frame + MIPC_HDR_LEN;
    out->payload_len = (size_t)used - MIPC_HDR_LEN;
    memmove(rx->buf, rx->buf + (size_t)used, rx->have - (size_t)used);
    rx->have -= (size_t)used;
    return 1;
}
