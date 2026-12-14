/* V5-owned MIPC data-call request/response codec.
 *
 * Original code, MIT. Independent implementation; no vendor code or binaries.
 */
#include "mipc_datacall.h"

#include <stdio.h>
#include <string.h>

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

const char *mipc_datacall_error_name(enum mipc_datacall_error err)
{
    switch (err) {
    case MIPC_DATACALL_OK: return "ok";
    case MIPC_DATACALL_ERR_NULL: return "null_argument";
    case MIPC_DATACALL_ERR_MISSING_APN: return "missing_apn";
    case MIPC_DATACALL_ERR_APN_TOO_LONG: return "apn_too_long";
    case MIPC_DATACALL_ERR_USERNAME_TOO_LONG: return "username_too_long";
    case MIPC_DATACALL_ERR_AUTH_VALUE_TOO_LONG: return "auth_value_too_long";
    case MIPC_DATACALL_ERR_IP_TYPE: return "invalid_ip_type";
    case MIPC_DATACALL_ERR_VALUE_LENGTH: return "invalid_value_length";
    case MIPC_DATACALL_ERR_BUFFER_TOO_SMALL: return "buffer_too_small";
    case MIPC_DATACALL_ERR_MALFORMED_TLV: return "malformed_tlv";
    case MIPC_DATACALL_ERR_DUPLICATE_TAG: return "duplicate_tag";
    case MIPC_DATACALL_ERR_MISSING_RESULT: return "missing_result";
    case MIPC_DATACALL_ERR_FRAME_HEADER: return "invalid_frame_header";
    case MIPC_DATACALL_ERR_MSGID: return "unexpected_msgid";
    case MIPC_DATACALL_ERR_UNKNOWN_MAPPING: return "unknown_field_mapping";
    default: return "unknown";
    }
}

static enum mipc_datacall_error append_tlv(
    uint8_t *payload, size_t payload_cap, size_t *off,
    uint16_t tag, const void *value, size_t len)
{
    size_t next = 0;

    if (mipc_tlv_put(payload, payload_cap, *off, tag, value, len, &next) != 0) {
        return MIPC_DATACALL_ERR_BUFFER_TOO_SMALL;
    }
    *off = next;
    return MIPC_DATACALL_OK;
}

static enum mipc_datacall_error validate_request(
    const struct mipc_datacall_request *req)
{
    if (req == NULL) {
        return MIPC_DATACALL_ERR_NULL;
    }
    if (req->apn == NULL || req->apn_len == 0) {
        return MIPC_DATACALL_ERR_MISSING_APN;
    }
    if (req->apn_len > MIPC_DATACALL_APN_MAX) {
        return MIPC_DATACALL_ERR_APN_TOO_LONG;
    }
    if (req->username_len > MIPC_DATACALL_USERNAME_MAX ||
        (req->username == NULL && req->username_len != 0)) {
        return MIPC_DATACALL_ERR_USERNAME_TOO_LONG;
    }
    if (req->auth_value_len > MIPC_DATACALL_AUTH_VALUE_MAX ||
        (req->auth_value == NULL && req->auth_value_len != 0)) {
        return MIPC_DATACALL_ERR_AUTH_VALUE_TOO_LONG;
    }
    if (req->ip_type < MIPC_DATACALL_IP_TYPE_V4 ||
        req->ip_type > MIPC_DATACALL_IP_TYPE_V4V6) {
        return MIPC_DATACALL_ERR_IP_TYPE;
    }
    return MIPC_DATACALL_OK;
}

enum mipc_datacall_error mipc_datacall_request_build(
    const struct mipc_datacall_request *req,
    uint8_t *payload, size_t payload_cap, size_t *payload_len)
{
    enum mipc_datacall_error err;
    uint8_t u32[4];
    uint8_t u8;
    size_t off = 0;

    if (payload == NULL || payload_len == NULL) {
        return MIPC_DATACALL_ERR_NULL;
    }
    *payload_len = 0;
    err = validate_request(req);
    if (err != MIPC_DATACALL_OK) {
        return err;
    }

    /* Order follows the accepted vendor request captured on 2026-11-11
     * (0x8106, 0x8107, 0x0108, 0x0101, 0x0109, 0x0102, 0x0103, 0x0104,
     * 0x0105). Whether the modem walks TLVs by tag or by position is not yet
     * proven; matching the observed order costs nothing and removes a
     * variable. */
    err = append_tlv(payload, payload_cap, &off,
                     MIPC_DATACALL_TAG_USERNAME,
                     req->username, req->username_len);
    if (err != MIPC_DATACALL_OK) return err;
    err = append_tlv(payload, payload_cap, &off,
                     MIPC_DATACALL_TAG_AUTH_VALUE,
                     req->auth_value, req->auth_value_len);
    if (err != MIPC_DATACALL_OK) return err;
    u8 = (uint8_t)req->ipv4v6_fallback;
    err = append_tlv(payload, payload_cap, &off,
                     (uint16_t)MIPC_DATACALL_TAG_V4V6_FALLBACK, &u8, 1);
    if (err != MIPC_DATACALL_OK) return err;
    err = append_tlv(payload, payload_cap, &off,
                     (uint16_t)MIPC_DATACALL_TAG_APN,
                     req->apn, req->apn_len);
    if (err != MIPC_DATACALL_OK) return err;
    write_le32(u32, req->bearer_bitmask);
    err = append_tlv(payload, payload_cap, &off,
                     (uint16_t)MIPC_DATACALL_TAG_BEARER_BITMASK, u32, sizeof u32);
    if (err != MIPC_DATACALL_OK) return err;
    write_le32(u32, req->apn_type);
    err = append_tlv(payload, payload_cap, &off,
                     (uint16_t)MIPC_DATACALL_TAG_APN_TYPE, u32, sizeof u32);
    if (err != MIPC_DATACALL_OK) return err;
    u8 = (uint8_t)req->ip_type;
    err = append_tlv(payload, payload_cap, &off,
                     (uint16_t)MIPC_DATACALL_TAG_IP_TYPE, &u8, 1);
    if (err != MIPC_DATACALL_OK) return err;
    u8 = (uint8_t)req->roaming_type;
    err = append_tlv(payload, payload_cap, &off,
                     (uint16_t)MIPC_DATACALL_TAG_ROAMING_TYPE, &u8, 1);
    if (err != MIPC_DATACALL_OK) return err;
    u8 = (uint8_t)req->auth_type;
    err = append_tlv(payload, payload_cap, &off,
                     (uint16_t)MIPC_DATACALL_TAG_AUTH_TYPE, &u8, 1);
    if (err != MIPC_DATACALL_OK) return err;
    *payload_len = off;
    return MIPC_DATACALL_OK;
}

enum mipc_datacall_error mipc_datacall_request_frame(
    const struct mipc_datacall_request *req,
    uint16_t txid, uint8_t *frame, size_t frame_cap, size_t *frame_len)
{
    uint8_t payload[MIPC_MAX_PAYLOAD];
    size_t plen = 0;
    enum mipc_datacall_error err;
    int n;

    if (frame == NULL || frame_len == NULL) {
        return MIPC_DATACALL_ERR_NULL;
    }
    *frame_len = 0;
    err = mipc_datacall_request_build(req, payload, sizeof payload, &plen);
    if (err != MIPC_DATACALL_OK) {
        return err;
    }
    n = mipc_frame_encode((uint16_t)MIPC_DATACALL_REQ_MSGID, txid,
                          MIPC_TYPE_DEFAULT, payload, plen, frame, frame_cap);
    if (n < 0) {
        return MIPC_DATACALL_ERR_BUFFER_TOO_SMALL;
    }
    *frame_len = (size_t)n;
    return MIPC_DATACALL_OK;
}

enum mipc_datacall_error mipc_datacall_tlv_iter(
    const uint8_t *payload, size_t payload_len, size_t *offset,
    struct mipc_datacall_tlv_view *view)
{
    size_t off;
    size_t record;
    uint16_t len;

    if (payload == NULL || offset == NULL || view == NULL) {
        return MIPC_DATACALL_ERR_NULL;
    }
    off = *offset;
    if (off == payload_len) {
        return MIPC_DATACALL_TLV_END;
    }
    if (off > payload_len || payload_len - off < 4) {
        return MIPC_DATACALL_ERR_MALFORMED_TLV;
    }
    len = read_le16(payload + off + 2);
    record = mipc_tlv_size((size_t)len);
    if (record < 4 || record > payload_len - off) {
        return MIPC_DATACALL_ERR_MALFORMED_TLV;
    }
    if (record < 4 + (size_t)len) {
        return MIPC_DATACALL_ERR_MALFORMED_TLV;
    }
    {
        size_t i;
        for (i = 4 + (size_t)len; i < record; i++) {
            if (payload[off + i] != 0) {
                return MIPC_DATACALL_ERR_MALFORMED_TLV;
            }
        }
    }
    view->tag = read_le16(payload + off);
    view->len = len;
    view->value = payload + off + 4;
    view->record_size = record;
    *offset = off + record;
    return MIPC_DATACALL_TLV_RECORD;
}

static int have_tag(const struct mipc_datacall_tlv_view *views, size_t count,
                    uint16_t tag)
{
    for (size_t i = 0; i < count; i++) {
        if (views[i].tag == tag) {
            return 1;
        }
    }
    return 0;
}

static const struct mipc_datacall_tlv_view *find_tag(
    const struct mipc_datacall_tlv_view *views, size_t count, uint16_t tag)
{
    for (size_t i = 0; i < count; i++) {
        if (views[i].tag == tag) {
            return &views[i];
        }
    }
    return NULL;
}

enum mipc_datacall_error mipc_datacall_response_parse_payload(
    const uint8_t *payload, size_t payload_len,
    struct mipc_datacall_response *out)
{
    size_t off = 0;
    size_t count = 0;
    const struct mipc_datacall_tlv_view *v;
    enum mipc_datacall_error iter;

    if (payload == NULL || out == NULL) {
        return MIPC_DATACALL_ERR_NULL;
    }
    memset(out, 0, sizeof *out);
    out->address_fields_unknown = 1;
    if (payload_len == 0 || (payload_len % 8u) != 0) {
        return MIPC_DATACALL_ERR_MALFORMED_TLV;
    }
    while (off < payload_len) {
        struct mipc_datacall_tlv_view view;
        iter = mipc_datacall_tlv_iter(payload, payload_len, &off, &view);
        if (iter != MIPC_DATACALL_TLV_RECORD) {
            return iter == MIPC_DATACALL_TLV_END ? MIPC_DATACALL_ERR_MALFORMED_TLV : iter;
        }
        if (have_tag(out->tlvs, count, view.tag)) {
            return MIPC_DATACALL_ERR_DUPLICATE_TAG;
        }
        if (count >= sizeof out->tlvs / sizeof out->tlvs[0]) {
            return MIPC_DATACALL_ERR_BUFFER_TOO_SMALL;
        }
        out->tlvs[count++] = view;
    }
    out->tlv_count = count;
    v = find_tag(out->tlvs, count, MIPC_DATACALL_TAG_RESULT);
    if (v == NULL) {
        return MIPC_DATACALL_ERR_MISSING_RESULT;
    }
    if (v->len != 1) {
        return MIPC_DATACALL_ERR_VALUE_LENGTH;
    }
    out->result = v->value[0];
    out->result_present = 1;

    v = find_tag(out->tlvs, count, MIPC_DATACALL_TAG_CID_OR_ID);
    if (v != NULL) {
        if (v->len != 1) {
            return MIPC_DATACALL_ERR_VALUE_LENGTH;
        }
        out->cid_or_identifier = v->value[0];
        out->cid_or_identifier_present = 1;
    }
    v = find_tag(out->tlvs, count, MIPC_DATACALL_TAG_INTERFACE_ID);
    if (v != NULL) {
        if (v->len != 4) {
            return MIPC_DATACALL_ERR_VALUE_LENGTH;
        }
        out->interface_id = read_le32(v->value);
        out->interface_id_present = 1;
        if (out->interface_id != MIPC_DATACALL_NO_INTERFACE_ID) {
            int n = snprintf(out->ifname, sizeof out->ifname, "ccmni%u",
                             (unsigned)out->interface_id);
            if (n < 0 || (size_t)n >= sizeof out->ifname) {
                return MIPC_DATACALL_ERR_BUFFER_TOO_SMALL;
            }
            out->ifname_present = 1;
        }
    }
    return MIPC_DATACALL_OK;
}

static int ctx_v4(uint32_t *dst, const struct mipc_datacall_tlv_view *v)
{
    if (v->len != 4) {
        return -1;
    }
    *dst = ((uint32_t)v->value[0] << 24) | ((uint32_t)v->value[1] << 16) |
           ((uint32_t)v->value[2] << 8) | (uint32_t)v->value[3];
    return 0;
}

enum mipc_datacall_error mipc_datacall_parse_context(
    const uint8_t *payload, size_t payload_len,
    struct mipc_datacall_context *out)
{
    size_t off = 0;
    int have_addr = 0;
    int have_prefix = 0;
    enum mipc_datacall_error iter;

    if (payload == NULL || out == NULL) {
        return MIPC_DATACALL_ERR_NULL;
    }
    memset(out, 0, sizeof *out);
    if (payload_len == 0 || (payload_len % 8u) != 0) {
        return MIPC_DATACALL_ERR_MALFORMED_TLV;
    }
    while (off < payload_len) {
        struct mipc_datacall_tlv_view v;

        iter = mipc_datacall_tlv_iter(payload, payload_len, &off, &v);
        if (iter != MIPC_DATACALL_TLV_RECORD) {
            return iter == MIPC_DATACALL_TLV_END ? MIPC_DATACALL_ERR_MALFORMED_TLV
                                                 : iter;
        }
        switch (v.tag) {
        case MIPC_DATACALL_TAG_APN:
            if (v.len > MIPC_DATACALL_APN_MAX) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            memcpy(out->apn, v.value, v.len);
            out->apn[v.len] = '\0';
            break;
        case MIPC_DATACALL_TAG_PDP_TYPE:
            if (v.len != 1) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            out->pdp_type = v.value[0];
            break;
        case MIPC_DATACALL_TAG_V4_ADDR:
            if (ctx_v4(&out->v4_addr, &v) != 0) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            have_addr = 1;
            break;
        case MIPC_DATACALL_TAG_V4_PREFIX:
            if (v.len != 4) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            out->v4_prefix = (uint8_t)read_le32(v.value);
            have_prefix = 1;
            break;
        case 0x8121u: /* subnet-side address, the other end of a /30 */
            if (ctx_v4(&out->v4_alt, &v) != 0) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            break;
        case MIPC_DATACALL_TAG_V4_DNS1:
            if (ctx_v4(&out->v4_dns1, &v) != 0) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            break;
        case MIPC_DATACALL_TAG_V4_DNS2:
            if (ctx_v4(&out->v4_dns2, &v) != 0) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            break;
        case MIPC_DATACALL_TAG_MTU:
            if (v.len != 4) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            out->mtu = read_le32(v.value);
            break;
        case MIPC_DATACALL_TAG_INTERFACE_ID:
            if (v.len != 4) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            out->interface_id = read_le32(v.value);
            break;
        case MIPC_DATACALL_TAG_V6_ADDR:
        case MIPC_DATACALL_TAG_V6_DNS1:
        case MIPC_DATACALL_TAG_V6_DNS2: {
            uint8_t *dst = v.tag == MIPC_DATACALL_TAG_V6_ADDR ? out->v6_addr
                         : v.tag == MIPC_DATACALL_TAG_V6_DNS1 ? out->v6_dns1
                                                              : out->v6_dns2;
            if (v.len != 16) {
                return MIPC_DATACALL_ERR_VALUE_LENGTH;
            }
            memcpy(dst, v.value, 16);
            if (v.tag == MIPC_DATACALL_TAG_V6_ADDR) {
                out->v6_addr_present = 1;
            } else {
                out->v6_dns_present = 1;
            }
            break;
        }
        default:
            break;
        }
    }
    if (!have_addr || !have_prefix) {
        return MIPC_DATACALL_ERR_MISSING_CONTEXT;
    }
    /* The answer carries no gateway; pick a valid in-subnet peer rather than
     * blindly adding 1 (which hits the broadcast address on even /30 hosts). */
    if (out->v4_prefix >= 1 && out->v4_prefix <= 30) {
        uint32_t mask = 0xffffffffu << (32u - out->v4_prefix);
        uint32_t net = out->v4_addr & mask;
        uint32_t bcast = net | ~mask;

        if (out->v4_addr + 1u != bcast) {
            out->v4_gw = out->v4_addr + 1u;
        } else if (out->v4_addr - 1u != net) {
            out->v4_gw = out->v4_addr - 1u;
        } else {
            out->v4_gw = 0u;
        }
    } else if (out->v4_prefix == 31) {
        out->v4_gw = out->v4_addr ^ 1u;
    } else {
        out->v4_gw = 0u;
    }
    out->present = 1;
    return MIPC_DATACALL_OK;
}

enum mipc_datacall_error mipc_datacall_response_parse_frame(
    const uint8_t *frame, size_t frame_len,
    struct mipc_datacall_response *out)
{
    struct mipc_frame decoded;
    int used;

    if (frame == NULL || out == NULL) {
        return MIPC_DATACALL_ERR_NULL;
    }
    used = mipc_frame_decode(frame, frame_len, &decoded);
    if (used < 0 || (size_t)used != frame_len) {
        return MIPC_DATACALL_ERR_FRAME_HEADER;
    }
    if (decoded.hdr.msgid != MIPC_DATACALL_RSP_MSGID) {
        return MIPC_DATACALL_ERR_MSGID;
    }
    return mipc_datacall_response_parse_payload(decoded.payload,
                                                decoded.payload_len, out);
}
