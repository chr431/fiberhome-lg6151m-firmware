/* netagent - pure MIPC netagent wire codec (ADR-0047).
 *
 * Original code, MIT. The wire facts are libnetagent.so's, read on
 * 2026-11-29; netagent.h names the function each constant comes from.
 */
#define _POSIX_C_SOURCE 200809L

#include "netagent.h"

#include "mipc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd_u32(const uint8_t *p, size_t len)
{
    if (len >= 4) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    if (len >= 2) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    }
    if (len >= 1) {
        return (uint32_t)p[0];
    }
    return 0;
}

static void wr_u32(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)(v & 0xffu);
    out[1] = (uint8_t)((v >> 8) & 0xffu);
    out[2] = (uint8_t)((v >> 16) & 0xffu);
    out[3] = (uint8_t)((v >> 24) & 0xffu);
}

static int parse_ip_val(const uint8_t *val, size_t len, int af, uint8_t *dst)
{
    size_t bin_len = (af == AF_INET) ? 4u : 16u;
    char s[64];

    if (len == bin_len) {
        memcpy(dst, val, bin_len);
        return 0;
    }
    if (len > 0 && len < sizeof(s)) {
        memcpy(s, val, len);
        s[len] = '\0';
        if (inet_pton(af, s, dst) == 1) {
            return 0;
        }
    }
    return -1;
}

int netagent_parse_eif_ind(const uint8_t *payload, size_t len,
                           struct netagent_eif_ev *out)
{
    const uint8_t *v;
    size_t vlen;

    if (payload == NULL || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->if_index = -1;
    if (mipc_tlv_get(payload, len, 0x0100u, &v, &vlen) != 0 || vlen < 1) {
        return -1;
    }
    out->if_id = rd_u32(v, vlen);
    if (mipc_tlv_get(payload, len, 0x0101u, &v, &vlen) != 0 || vlen < 1) {
        return -1;
    }
    out->event = rd_u32(v, vlen);
    if (mipc_tlv_get(payload, len, 0x0108u, &v, &vlen) == 0 && vlen >= 1) {
        out->if_index = v[0];
    }

    /* Vendor onEifIndCallback@0x001140e0 reads 0x0102 as cause (all events)
     * and 0x0103 as mtu (non-IFDOWN events). */
    if (mipc_tlv_get(payload, len, 0x0102u, &v, &vlen) == 0) {
        out->cause = rd_u32(v, vlen);
    }
    if (out->event != NETAGENT_EIF_IFDOWN &&
        mipc_tlv_get(payload, len, 0x0103u, &v, &vlen) == 0) {
        out->mtu = rd_u32(v, vlen);
    }
    if (mipc_tlv_get(payload, len, 0x0104u, &v, &vlen) == 0 && vlen >= 1) {
        out->v4_count = v[0];
    }
    if (mipc_tlv_get(payload, len, 0x0106u, &v, &vlen) == 0 && vlen >= 1) {
        out->v6_count = v[0];
    }
    /* The address blocks: a 4-byte head, then the address. MD1 sends them
     * with bit 15 clear (0x0105/0x0107); the key ignores that bit. */
    if (mipc_tlv_get(payload, len, 0x8105u, &v, &vlen) == 0 && vlen >= 8) {
        memcpy(out->v4, v + 4, 4);
        if (vlen >= 12) {
            memcpy(out->v4_gw, v + 8, 4);
        }
        out->has_v4 = 1;
    }
    if (mipc_tlv_get(payload, len, 0x8107u, &v, &vlen) == 0 && vlen >= 20) {
        memcpy(out->v6, v + 4, 16);
        out->has_v6 = 1;
    }
    out->addr_type = netagent_addr_type(out->v4_count, out->v6_count);
    return 0;
}

int netagent_parse_ims_pdn_ind(const uint8_t *payload, size_t len,
                               struct netagent_ims_pdn_ind *out)
{
    const uint8_t *v;
    size_t vlen;
    int seen = 0;

    if (payload == NULL || out == NULL || len == 0) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (mipc_tlv_get(payload, len, 0x0102u, &v, &vlen) == 0 && vlen >= 1) {
        out->pdn_state = rd_u32(v, vlen);
        seen = 1;
    }
    if (mipc_tlv_get(payload, len, 0x0103u, &v, &vlen) == 0 && vlen >= 1) {
        out->apn_type = rd_u32(v, vlen);
        seen = 1;
    }
    if (mipc_tlv_get(payload, len, 0x0104u, &v, &vlen) == 0 && vlen >= 1) {
        out->if_id = rd_u32(v, vlen);
        seen = 1;
    }
    return seen ? 0 : -1;
}

int netagent_addr_type(unsigned v4_count, unsigned v6_count)
{
    int has_v4 = (v4_count & 0xffu) != 0u;
    int has_v6 = (v6_count & 0xffu) != 0u;

    if (has_v4 && has_v6) {
        return NETAGENT_ADDR_V4V6;
    }
    if (has_v4) {
        return NETAGENT_ADDR_V4;
    }
    if (has_v6) {
        return NETAGENT_ADDR_V6;
    }
    return NETAGENT_ADDR_NONE;
}

int netagent_encode_confirm(uint32_t if_id, uint32_t cmd, const uint8_t *ip32,
                            uint8_t *out, size_t out_sz)
{
    uint8_t b_if[4];
    uint8_t b_cmd[4];
    size_t off = 0;

    if (out == NULL) {
        return -1;
    }
    wr_u32(b_if, if_id);
    wr_u32(b_cmd, cmd);
    if (mipc_tlv_put(out, out_sz, off, 0x0100u, b_if, 4, &off) != 0) {
        return -1;
    }
    if (mipc_tlv_put(out, out_sz, off, 0x0101u, b_cmd, 4, &off) != 0) {
        return -1;
    }
    if (ip32 != NULL) {
        if (mipc_tlv_put(out, out_sz, off, 0x8102u, ip32, 32, &off) != 0) {
            return -1;
        }
    }
    return (int)off;
}

void netagent_build_ip32(const uint8_t *addr, uint32_t addr_len, uint32_t extra,
                         uint8_t out[32])
{
    memset(out, 0, 32);
    if (addr == NULL || (addr_len != 4u && addr_len != 16u)) {
        return;
    }
    wr_u32(out, addr_len);
    memcpy(out + 4, addr, addr_len);
    wr_u32(out + 28, extra);
}

int netagent_confirm_result(const uint8_t *payload, size_t len, uint32_t *result)
{
    return mipc_tlv_result(payload, len, result);
}

int netagent_parse_port_cmd(const uint8_t *payload, size_t len,
                            struct netagent_port_req *out)
{
    const uint8_t *v;
    size_t vlen;

    if (payload == NULL || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (mipc_tlv_get(payload, len, 0x0100u, &v, &vlen) != 0 || vlen < 1) {
        return -1;
    }
    out->if_id = rd_u32(v, vlen);
    if (mipc_tlv_get(payload, len, 0x0101u, &v, &vlen) != 0 || vlen < 1) {
        return -1;
    }
    out->action = v[0];
    if (mipc_tlv_get(payload, len, 0x0102u, &v, &vlen) == 0 && vlen >= 1) {
        out->proto = v[0];
    }
    if (mipc_tlv_get(payload, len, 0x8103u, &v, &vlen) == 0 && vlen >= 4) {
        if (parse_ip_val(v, vlen, AF_INET6, out->addr) == 0) {
            out->is_v6 = 1;
        } else if (parse_ip_val(v, vlen, AF_INET, out->addr) == 0) {
            out->is_v6 = 0;
        }
    }
    if (mipc_tlv_get(payload, len, 0x0105u, &v, &vlen) == 0 && vlen >= 2) {
        out->port = (uint16_t)rd_u32(v, vlen);
    } else if (mipc_tlv_get(payload, len, 0x0104u, &v, &vlen) == 0 && vlen >= 2) {
        out->port = (uint16_t)rd_u32(v, vlen);
    }
    return 0;
}

int netagent_parse_data_ind(const uint8_t *payload, size_t len,
                            struct netagent_data_ind *out)
{
    const uint8_t *v;
    size_t vlen;

    if (payload == NULL || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (mipc_tlv_get(payload, len, 0x0100u, &v, &vlen) != 0 || vlen < 1) {
        return -1;
    }
    out->if_id = v[0];
    if (mipc_tlv_get(payload, len, 0x0101u, &v, &vlen) != 0 || vlen < 1) {
        return -1;
    }
    out->pdp_type = v[0];
    return 0;
}

int netagent_encode_port_rsp(uint32_t if_id, uint8_t action, uint8_t result,
                             uint8_t *out, size_t out_sz)
{
    uint8_t b_if[4];
    size_t off = 0;

    if (out == NULL) {
        return -1;
    }
    wr_u32(b_if, if_id);
    if (mipc_tlv_put(out, out_sz, off, 0x0100u, b_if, 4, &off) != 0) {
        return -1;
    }
    if (mipc_tlv_put(out, out_sz, off, 0x0101u, &action, 1, &off) != 0) {
        return -1;
    }
    if (mipc_tlv_put(out, out_sz, off, 0x0102u, &result, 1, &off) != 0) {
        return -1;
    }
    return (int)off;
}

int netagent_parse_cireg(const char *resp)
{
    const char *p;
    const char *comma;

    if (resp == NULL) {
        return -1;
    }
    p = strstr(resp, "+CIREG:");
    if (p == NULL) {
        return -1;
    }
    comma = strchr(p + 7, ',');
    if (comma == NULL) {
        return -1;
    }
    comma++;
    while (*comma == ' ') {
        comma++;
    }
    if (*comma < '0' || *comma > '9') {
        return -1;
    }
    {
        char *end = NULL;
        long v;

        errno = 0;
        v = strtol(comma, &end, 10);
        if (errno != 0 || end == comma || v < 0 || v > INT_MAX) {
            return -1;
        }
        return v != 0 ? 1 : 0;
    }
}
