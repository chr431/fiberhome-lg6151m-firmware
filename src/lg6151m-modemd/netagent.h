/* netagent - pure MIPC netagent wire codec (ADR-0047).
 *
 * Original code, MIT. Independent implementation of the AP-side MIPC netagent
 * protocol recovered in docs/investigations/modem-ims-netagent.md from the
 * vendor libnetagent.so (which carries its symbols): onEifIndCallback,
 * confirmInterfaceUpToMd, confirmInterfaceDownToMd, confirmNoRaToMd,
 * confirmIpUpdateToMd, confirmTcpUdpRsvnToMd.
 *
 * No I/O or netlink in this unit: host unit tests exercise every parser and
 * encoder without a modem.
 */
#ifndef LG_NETAGENT_H
#define LG_NETAGENT_H

#include <stddef.h>
#include <stdint.h>

/* MD1 -> AP indications, subscribed with 0x0307 (sim type 0x10/0x20). */
#define NETAGENT_IND_EIF        0x4302u
#define NETAGENT_IND_MD_STATE   0x4006u
#define NETAGENT_IND_NW_REG     0x4401u
#define NETAGENT_IND_IMS_STATE  0x4A01u
#define NETAGENT_IND_IMS_PDN    0x4A03u
/* MD1 -> AP command, subscribed with 0x030b. */
#define NETAGENT_CMD_EIP_PORT   0x8303u
#define NETAGENT_RSP_EIP_PORT   0x8304u
/* AP -> MD1 confirmation; MD1 answers 0x0314 with a result TLV. */
#define NETAGENT_REQ_CONFIRM    0x0313u
#define NETAGENT_RSP_CONFIRM    0x0314u

/* The AT unsolicited-result-code indication: atcid's "listen URC" is
 * mipc_msg_register_ind(sim, 0x4001, cb), and the URC line is the string TLV
 * 0x0100 (0x8100 by key). */
#define MIPC_IND_AT_URC         0x4001u
#define MIPC_TLV_URC_TEXT       0x0100u

/* EIF event codes in 0x4302 TLV 0x0101 (onEifIndCallback). */
#define NETAGENT_EIF_IFUP   0u
#define NETAGENT_EIF_IFDOWN 1u
#define NETAGENT_EIF_MTU    4u
/* 5 is "ifchange": the vendor netagent logs "not support" and sends nothing. */
#define NETAGENT_EIF_IFCHG  5u

/* Confirmation cmd codes in 0x0313 TLV 0x0101. */
#define NETAGENT_CFM_IFUP     0u
#define NETAGENT_CFM_IFDOWN   1u
#define NETAGENT_CFM_IPUPDATE 2u
#define NETAGENT_CFM_NORA_RA  4u /* confirmNoRaToMd, RA flag 1 */
#define NETAGENT_CFM_NORA     5u /* confirmNoRaToMd, RA flag 0 */

/* Address types of an EIF IFUP (getIpAddrTypeFromMdMsg). */
#define NETAGENT_ADDR_NONE 0
#define NETAGENT_ADDR_V4   1
#define NETAGENT_ADDR_V6   2
#define NETAGENT_ADDR_V4V6 3

/* The routing table every MD1-owned ccmni is confined to (ADR-0047). */
#define NETAGENT_TABLE_IMS 1000

struct netagent_eif_ev {
    uint32_t if_id;     /* TLV 0x0100: the transaction interface id */
    int if_index;       /* TLV 0x0108: present on some frames, not the ccmni index */
    uint32_t event;     /* TLV 0x0101 */
    uint32_t mtu;       /* TLV 0x0103 on IFUP, IFCHG and MTU */
    uint32_t cause;     /* TLV 0x0102 on all events (reason / IFDOWN cause) */
    uint8_t v4_count;   /* TLV 0x0104 */
    uint8_t v6_count;   /* TLV 0x0106 */
    int addr_type;      /* NETAGENT_ADDR_* */
    int has_v4;         /* TLV 0x0105 (12 B): +4 address, +8 gateway */
    uint8_t v4[4];
    uint8_t v4_gw[4];
    int has_v6;         /* TLV 0x0107 (24 B): +4 the 16-byte address */
    uint8_t v6[16];
};

struct netagent_port_req {
    uint32_t if_id;
    uint8_t action; /* 1 = reserve/bind, 0 = release */
    uint8_t proto;  /* 6 = TCP, 17 = UDP */
    uint16_t port;
    int is_v6;
    uint8_t addr[16];
};

struct netagent_data_ind {
    uint8_t if_id;
    uint8_t pdp_type;
};

struct netagent_ims_pdn_ind {
    uint32_t pdn_state; /* TLV 0x0102: 1 is the PDN active, which the vendor
                         * answers by taking the AP-side ccmni down again */
    uint32_t apn_type;  /* TLV 0x0103: 2 is IMS */
    uint32_t if_id;     /* TLV 0x0104: interface id */
};

/* Parse 0x4A03 IMS PDN indication payload. Returns 0 ok, -1 malformed. */
int netagent_parse_eif_ind(const uint8_t *payload, size_t len,
                           struct netagent_eif_ev *out);

/* Parse 0x4A03 IMS PDN indication payload. Returns 0 ok, -1 malformed. */
int netagent_parse_ims_pdn_ind(const uint8_t *payload, size_t len,
                               struct netagent_ims_pdn_ind *out);

/* Address type from the two counts (getIpAddrTypeFromMdMsg). */
int netagent_addr_type(unsigned v4_count, unsigned v6_count);

/* Encode 0x0313 AP -> MD1 confirmation payload. ip32 may be NULL.
 * Returns payload length (>0) or -1 on error. */
int netagent_encode_confirm(uint32_t if_id, uint32_t cmd, const uint8_t *ip32,
                            uint8_t *out, size_t out_sz);

/* Build the 32-byte TLV 0x8102 address block of confirmIpUpdateToMd:
 * u32 address length, the address in a 16-byte field, u32 extra at +28. */
void netagent_build_ip32(const uint8_t *addr, uint32_t addr_len, uint32_t extra,
                         uint8_t out[32]);

/* Result code of a 0x0314 confirmation answer; -1 when it carries none. */
int netagent_confirm_result(const uint8_t *payload, size_t len, uint32_t *result);

/* Parse 0x4205 / 0x4206 data call activation/deactivation indication.
 * Returns 0 ok, -1 malformed. */
int netagent_parse_data_ind(const uint8_t *payload, size_t len,
                            struct netagent_data_ind *out);

/* Parse 0x8303 EIP_PORT command payload. Returns 0 ok, -1 malformed. */
int netagent_parse_port_cmd(const uint8_t *payload, size_t len,
                            struct netagent_port_req *out);

/* Encode 0x8304 EIP_PORT response payload. Returns payload length (>0) or -1. */
int netagent_encode_port_rsp(uint32_t if_id, uint8_t action, uint8_t result,
                             uint8_t *out, size_t out_sz);

/* Linux ccmni index of an EIF transaction: vendor configureNetworkInterface
 * computes transIntfId % 100 and never reads TLV 0x0108 in the EIF path
 * (confirmed on-device with trans_if_id=1801 on ccmni1/wwan0 with 0x0108=3). */
static inline uint32_t netagent_ccmni_id(uint32_t trans_if_id, int if_index)
{
    (void)if_index;
    return trans_if_id % 100u;
}

/* Parse AT+CIREG? response ("+CIREG: <n>,<reg_info>[,<ext_info>]").
 * Returns 1 if IMS registered, 0 if unregistered, -1 if unparseable. */
int netagent_parse_cireg(const char *resp);

#endif /* LG_NETAGENT_H */
