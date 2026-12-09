/* V5-owned MIPC data-call request/response codec.
 *
 * Original code, MIT. Independent implementation; no vendor code or binaries.
 *
 * Static evidence establishes request msgid 0x0201 and the request TLV schema.
 * Response msgid 0x0202 is inferred by the +1 convention. Only the data-call
 * result, a conservative cid/identifier scalar and an interface-id-derived
 * ccmni name are decoded. The exact tag mapping for address, DNS, MTU and CLAT
 * fields is NOT proven; those fields remain explicitly unknown. This codec does
 * not open a channel, send a frame, log values, or dial automatically.
 */
#ifndef MIPC_DATACALL_H
#define MIPC_DATACALL_H

#include "mipc.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MIPC_DATACALL_REQ_MSGID 0x0201u
#define MIPC_DATACALL_RSP_MSGID 0x0202u
/* Deactivate one context. Captured from the vendor client's wire on
 * 2026-11-11: type 0x01, one TLV 0x0101 carrying the cid, response 0x0204.
 * The vendor sends it before every act; without it the act is refused. */
#define MIPC_DATACALL_DEACT_MSGID     0x0203u
#define MIPC_DATACALL_DEACT_RSP_MSGID 0x0204u
#define MIPC_DATACALL_TAG_CID         0x0101u

#define MIPC_DATACALL_APN_MAX       100u
#define MIPC_DATACALL_USERNAME_MAX   64u
#define MIPC_DATACALL_AUTH_VALUE_MAX     64u
#define MIPC_DATACALL_IFNAME_MAX     32u

/* Request tags recovered statically. */
#define MIPC_DATACALL_TAG_APN             0x0101u
#define MIPC_DATACALL_TAG_APN_TYPE        0x0102u
#define MIPC_DATACALL_TAG_IP_TYPE         0x0103u
#define MIPC_DATACALL_TAG_ROAMING_TYPE    0x0104u
#define MIPC_DATACALL_TAG_AUTH_TYPE       0x0105u
#define MIPC_DATACALL_TAG_USERNAME        0x8106u
#define MIPC_DATACALL_TAG_AUTH_VALUE          0x8107u
#define MIPC_DATACALL_TAG_V4V6_FALLBACK   0x0108u
#define MIPC_DATACALL_TAG_BEARER_BITMASK  0x0109u

/* Response getters observed statically. 0x0100 is specific to this message;
 * the generic mipc_tlv_result() helper for tag 0x0000 is unchanged. */
#define MIPC_DATACALL_TAG_RESULT            0x0100u
#define MIPC_DATACALL_TAG_OBSERVED_0101     0x0101u
#define MIPC_DATACALL_TAG_CID_OR_ID        0x0102u
#define MIPC_DATACALL_TAG_SCALAR_0103      0x0103u
#define MIPC_DATACALL_TAG_SCALAR_0108      0x0108u
#define MIPC_DATACALL_TAG_SCALAR_010D      0x010du
#define MIPC_DATACALL_TAG_SCALAR_0112      0x0112u
#define MIPC_DATACALL_TAG_SCALAR_0123      0x0123u
#define MIPC_DATACALL_TAG_SCALAR_0124      0x0124u
#define MIPC_DATACALL_TAG_V4_ADDR          0x8104u
#define MIPC_DATACALL_TAG_V4_PREFIX        0x0128u
#define MIPC_DATACALL_TAG_V4_DNS1          0x810eu
#define MIPC_DATACALL_TAG_V4_DNS2          0x810fu
#define MIPC_DATACALL_TAG_MTU              0x0123u
#define MIPC_DATACALL_TAG_V6_ADDR          0x8109u
#define MIPC_DATACALL_TAG_V6_DNS1          0x8113u
#define MIPC_DATACALL_TAG_V6_DNS2          0x8114u
#define MIPC_DATACALL_TAG_PDP_TYPE         0x0102u
#define MIPC_DATACALL_TAG_INTERFACE_ID     0x0125u
#define MIPC_DATACALL_NO_INTERFACE_ID      0xffu

#define MIPC_DATACALL_IP_TYPE_V4     1u
#define MIPC_DATACALL_IP_TYPE_V6     2u
#define MIPC_DATACALL_IP_TYPE_V4V6   3u

/* The bearer a 0x0202 answer describes, decoded from the tags measured on
 * hardware on 2026-11-11/12 (paired against the vendor client's own JSON):
 *   0x8104 v4 address, 0x0128 v4 prefix, 0x810e/0x810f v4 DNS,
 *   0x0123 v4 MTU, 0x0125 interface id (-> ccmni<N>), 0x8109 v6 address,
 *   0x8113/0x8114 v6 DNS, 0x0102 PDP type, 0x0101 APN.
 * The response carries no gateway: the vendor client uses address + 1, and
 * every paired sample agreed, so v4_gw here is that computed value. */
struct mipc_datacall_context {
    int present;
    char apn[MIPC_DATACALL_APN_MAX + 1];
    uint8_t pdp_type;
    uint32_t v4_addr;
    uint8_t v4_prefix;
    uint32_t v4_gw;
    uint32_t v4_alt;   /* tag 0x8121, the subnet's first host */
    uint32_t v4_dns1;
    uint32_t v4_dns2;
    uint32_t mtu;
    uint32_t interface_id;
    uint8_t v6_addr[16];
    uint8_t v6_dns1[16];
    uint8_t v6_dns2[16];
    int v6_addr_present;
    int v6_dns_present;
};

enum mipc_datacall_error {
    MIPC_DATACALL_OK = 0,
    MIPC_DATACALL_ERR_NULL,
    MIPC_DATACALL_ERR_MISSING_APN,
    MIPC_DATACALL_ERR_APN_TOO_LONG,
    MIPC_DATACALL_ERR_USERNAME_TOO_LONG,
    MIPC_DATACALL_ERR_AUTH_VALUE_TOO_LONG,
    MIPC_DATACALL_ERR_IP_TYPE,
    MIPC_DATACALL_ERR_VALUE_LENGTH,
    MIPC_DATACALL_ERR_BUFFER_TOO_SMALL,
    MIPC_DATACALL_ERR_MALFORMED_TLV,
    MIPC_DATACALL_ERR_DUPLICATE_TAG,
    MIPC_DATACALL_ERR_MISSING_RESULT,
    MIPC_DATACALL_ERR_FRAME_HEADER,
    MIPC_DATACALL_ERR_MSGID,
    MIPC_DATACALL_ERR_UNKNOWN_MAPPING,
    MIPC_DATACALL_ERR_MISSING_CONTEXT,
    MIPC_DATACALL_TLV_RECORD = 100,
    MIPC_DATACALL_TLV_END
};

enum mipc_datacall_error mipc_datacall_parse_context(
    const uint8_t *payload, size_t payload_len,
    struct mipc_datacall_context *out);

struct mipc_datacall_request {
    const uint8_t *apn;
    size_t apn_len;
    uint32_t apn_type;
    uint8_t ip_type;
    uint8_t roaming_type;
    uint8_t auth_type;
    const uint8_t *username;
    size_t username_len;
    const uint8_t *auth_value;
    size_t auth_value_len;
    uint8_t ipv4v6_fallback;
    uint32_t bearer_bitmask;
};

/* One strict, bounded TLV observation. value points into the caller buffer. */
struct mipc_datacall_tlv_view {
    uint16_t tag;
    uint16_t len;
    const uint8_t *value;
    size_t record_size;
};

struct mipc_datacall_response {
    uint8_t result;
    uint8_t result_present;
    uint8_t cid_or_identifier;
    uint8_t cid_or_identifier_present;
    uint32_t interface_id;
    uint8_t interface_id_present;
    char ifname[MIPC_DATACALL_IFNAME_MAX];
    uint8_t ifname_present;
    /* Address, mask, gateway, DNS, MTU and CLAT values are intentionally not
     * represented: their exact response tag-to-field mapping is unproven. */
    uint8_t address_fields_unknown;
    struct mipc_datacall_tlv_view tlvs[32];
    size_t tlv_count;
};

const char *mipc_datacall_error_name(enum mipc_datacall_error err);

/* Build the request TLV payload. Sensitive buffers are never copied to logs. */
enum mipc_datacall_error mipc_datacall_request_build(
    const struct mipc_datacall_request *req,
    uint8_t *payload, size_t payload_cap, size_t *payload_len);

/* Wrap a built request payload in a 16-byte MIPC frame. */
enum mipc_datacall_error mipc_datacall_request_frame(
    const struct mipc_datacall_request *req,
    uint16_t txid, uint8_t *frame, size_t frame_cap, size_t *frame_len);

/* Parse a full response frame or a payload-only synthetic vector. Frame input
 * is detected by calling mipc_datacall_response_parse_frame(). */
enum mipc_datacall_error mipc_datacall_response_parse_frame(
    const uint8_t *frame, size_t frame_len,
    struct mipc_datacall_response *out);

enum mipc_datacall_error mipc_datacall_response_parse_payload(
    const uint8_t *payload, size_t payload_len,
    struct mipc_datacall_response *out);

/* Generic strict iteration: returns MIPC_DATACALL_TLV_RECORD for one record,
 * MIPC_DATACALL_TLV_END at the end, or an error. Callers that need observed
 * response records use this without assuming a field mapping. */
enum mipc_datacall_error mipc_datacall_tlv_iter(
    const uint8_t *payload, size_t payload_len, size_t *offset,
    struct mipc_datacall_tlv_view *view);

#ifdef __cplusplus
}
#endif

#endif /* MIPC_DATACALL_H */
