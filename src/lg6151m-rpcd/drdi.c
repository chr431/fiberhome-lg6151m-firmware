/* V5-owned AMMS v3 DRDI responder. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L

#include "drdi.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include "lg_ccci.h"

static uint32_t rd32(const uint8_t *p)
{
    return lg_ccci_rd32(p);
}

int drdi_parse(const uint8_t *body, size_t len, uint32_t image_size,
               uint32_t slots, struct drdi_plan *out)
{
    uint32_t i;
    size_t need;

    if (body == NULL || out == NULL)
        return -1;
    if (len < 12u)
        return -1;
    memset(out, 0, sizeof *out);
    out->cmd = body[4];
    out->seq = body[5];
    out->version = body[8];
    if (out->cmd == 1u) {
        out->count = body[9];
        if (out->version != 3u)
            return -1;
        if (out->count > DRDI_MAX_ENTRIES)
            return -1;
        need = 12u + (size_t)out->count * 8u;
        if (len < need)
            return -1;
        for (i = 0; i < out->count; i++) {
            out->ent[i].src = rd32(body + 12u + i * 8u);
            out->ent[i].len = rd32(body + 16u + i * 8u);
            if (image_size != 0 &&
                (out->ent[i].src > image_size ||
                 out->ent[i].len > image_size - out->ent[i].src))
                return -2;
        }
        return 0;
    }
    if (out->cmd != 2u)
        return -1;
    /* the copy command has no count of its own: the modem fills one 12-byte
     * slot per region of the init list, so a responder that never saw an init
     * has nothing to execute */
    if (slots > DRDI_MAX_ENTRIES)
        return -1;
    need = 12u + (size_t)slots * 12u;
    if (len < need)
        return -1;
    for (i = 0; i < slots; i++) {
        struct drdi_copy *req = &out->copy[i];

        req->src = rd32(body + 12u + i * 12u);
        req->dst = rd32(body + 16u + i * 12u);
        req->len = rd32(body + 20u + i * 12u);
        if (req->len == 0)
            continue;
        /* the vendor refuses the whole list before copying any of it */
        if (req->len > DRDI_WINDOW_LEN)
            return -2;
        if (image_size != 0 &&
            (req->src > image_size || req->len > image_size - req->src))
            return -2;
        if (req->dst > DRDI_WINDOW_LEN ||
            req->len > DRDI_WINDOW_LEN - req->dst)
            return -2;
    }
    out->ncopy = slots;
    return 0;
}

int drdi_locate(int fd, uint64_t *base, uint32_t *size)
{
    const size_t buf_sz = 1u << 20;
    const size_t name_off = 8;
    uint8_t *buf;
    uint64_t off = 0;
    ssize_t n;
    int rc = -1;

    if (base == NULL || size == NULL)
        return -1;
    buf = malloc(buf_sz);
    if (buf == NULL)
        return -1;
    while ((n = pread(fd, buf, buf_sz, (off_t)off)) > 0) {
        size_t i;

        for (i = 0; i + DRDI_IMAGE_HDR <= (size_t)n; i += 4) {
            if (rd32(buf + i) != DRDI_IMAGE_MAGIC)
                continue;
            if (memcmp(buf + i + name_off, DRDI_IMAGE_NAME,
                       sizeof DRDI_IMAGE_NAME - 1) != 0)
                continue;
            *base = off + i + DRDI_IMAGE_HDR;
            *size = rd32(buf + i + 4);
            rc = 0;
            goto out;
        }
        if ((size_t)n < buf_sz)
            break;
        /* step back far enough that a header straddling the boundary is seen */
        off += (uint64_t)n - DRDI_IMAGE_HDR;
    }
out:
    free(buf);
    return rc;
}

int drdi_copy_run(int img_fd, uint64_t img_base, uint8_t *window,
                  const struct drdi_copy *req)
{
    ssize_t got;

    if (window == NULL || req == NULL)
        return -1;
    if (req->len == 0)
        return 0;
    if (req->dst > DRDI_WINDOW_LEN || req->len > DRDI_WINDOW_LEN - req->dst)
        return -1;
    got = pread(img_fd, window + req->dst, req->len,
                (off_t)(img_base + req->src));
    if (got < 0 || (uint32_t)got != req->len)
        return -1;
    return 0;
}
