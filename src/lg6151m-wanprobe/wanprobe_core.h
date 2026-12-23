/* Pure state-machine, packet, and resolv.conf helpers for lg6151m-wanprobed.
 * MIT License. Zero OS/service-plane dependencies so host tests run directly.
 */
#ifndef LG6151M_WANPROBE_CORE_H
#define LG6151M_WANPROBE_CORE_H

#include <stddef.h>
#include <stdint.h>

enum wp_state {
    WP_DOWN = 0,
    WP_HEALTHY = 1,
    WP_DEMOTED = 2
};

enum wp_event {
    WP_EV_PROBE_OK = 0,
    WP_EV_PROBE_FAIL = 1,
    WP_EV_CARRIER_DOWN = 2,
    WP_EV_CARRIER_UP = 3,
    WP_EV_PRIMARY_DOWN = 4
};

enum wp_action {
    WP_ACT_NONE = 0,
    WP_ACT_DEMOTE = 1,
    WP_ACT_RECOVER = 2
};

struct wp_fsm {
    enum wp_state state;
    unsigned fail_count;
    unsigned pass_count;
    unsigned fail_thresh;
    unsigned recover_thresh;
};

void wp_fsm_init(struct wp_fsm *fsm, enum wp_state initial,
                 unsigned fail_thresh, unsigned recover_thresh);

enum wp_action wp_fsm_step(struct wp_fsm *fsm, enum wp_event ev, int backup_up);

const char *wp_state_name(enum wp_state st);

uint16_t wp_icmp_checksum(const void *buf, size_t len);

size_t wp_icmp_build_echo(uint8_t *out, size_t cap,
                          uint16_t id, uint16_t seq, uint64_t ts_ms);

/* Matches an IPv4 packet (with IP header) containing an ICMP Echo Reply.
 * Returns 1 on match, 0 otherwise. */
int wp_icmp_match_reply(const uint8_t *pkt, size_t len,
                        uint16_t expect_id, uint16_t expect_seq,
                        uint32_t *src_ip_out);

/* Builds a 17-byte DNS root '.' NS IN query with RD=1 (zero hardcoded domains). */
size_t wp_dns_build_probe(uint8_t *out, size_t cap, uint16_t txid);

/* Matches a DNS response header with matching txid and QR=1. */
int wp_dns_match_reply(const uint8_t *pkt, size_t len, uint16_t expect_txid);

/* Strict IPv4 dotted-quad parser (no leading spaces/trailing garbage). */
int wp_is_valid_ipv4(const char *s);

/* Extracts deduplicated non-loopback IPv4 nameservers for `# Interface <iface>`. */
size_t wp_parse_resolv_iface(const char *text, const char *iface,
                             char out[][16], size_t max_out);

#endif
