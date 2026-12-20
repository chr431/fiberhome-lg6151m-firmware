/* V5 CCCI user-port framing. Original code, MIT. */
#include "lg_ccci.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

void (*ccci_frame_frag_hook)(size_t got, uint32_t want);

uint32_t lg_ccci_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

void lg_ccci_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

int ccci_frame_split(const uint8_t *buf, size_t len, size_t hdr_len,
                     struct ccci_port_frame *out)
{
    if (buf == NULL || out == NULL)
        return -1;
    if (hdr_len != CCCI_HDR_LEN && hdr_len != CCCI_FS_HDR_LEN)
        return -1;
    if (len < hdr_len)
        return -1;
    memset(out, 0, sizeof *out);
    out->data0 = lg_ccci_rd32(buf);
    out->data1 = lg_ccci_rd32(buf + 4);
    out->channel = lg_ccci_rd32(buf + 8);
    out->reserved = lg_ccci_rd32(buf + 12);
    out->hdr_len = hdr_len;
    if (hdr_len == CCCI_FS_HDR_LEN)
        out->extra = lg_ccci_rd32(buf + CCCI_HDR_LEN);
    out->payload = buf + hdr_len;
    out->payload_len = len - hdr_len;
    return 0;
}

ssize_t ccci_frame_read(int fd, uint8_t *buf, size_t cap)
{
    size_t n = 0;
    size_t want;

    if (buf == NULL || cap < CCCI_HDR_LEN) {
        errno = EINVAL;
        return -1;
    }
    while (n < CCCI_HDR_LEN) {
        ssize_t r = read(fd, buf + n, cap - n);

        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0) {
            if (n == 0) {
                return 0;
            }
            errno = EPROTO;
            return -1;
        }
        n += (size_t)r;
    }
    want = lg_ccci_rd32(buf + 4);
    if (want < CCCI_HDR_LEN)
        return (ssize_t)n; /* no length word; leave the decision to parse */
    if (want > cap) {
        errno = EMSGSIZE;
        return -1;
    }
    if (n < want && ccci_frame_frag_hook != NULL)
        ccci_frame_frag_hook(n, want);
    while (n < want) {
        ssize_t r = read(fd, buf + n, want - n);

        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            break; /* the port closed mid-frame; report what arrived */
        n += (size_t)r;
    }
    return (ssize_t)n;
}

size_t ccci_frame_build(uint8_t *buf, size_t cap, size_t hdr_len,
                        const uint8_t *payload, size_t n)
{
    if (buf == NULL)
        return 0;
    if (hdr_len != CCCI_HDR_LEN && hdr_len != CCCI_FS_HDR_LEN)
        return 0;
    if (hdr_len + n > cap)
        return 0;
    memset(buf, 0, hdr_len);
    if (n != 0) {
        if (payload == NULL)
            return 0;
        memcpy(buf + hdr_len, payload, n);
    }
    return hdr_len + n;
}
