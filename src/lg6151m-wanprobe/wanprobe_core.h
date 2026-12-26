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

/* Builds a 31-byte DNS 'probe.invalid' A IN query (RFC 6761, RD=1). */
size_t wp_dns_build_probe(uint8_t *out, size_t cap, uint16_t txid);

/* Matches a DNS response header with matching txid and QR=1. */
int wp_dns_match_reply(const uint8_t *pkt, size_t len, uint16_t expect_txid);

/* Strict IPv4 dotted-quad parser (no leading spaces/trailing garbage). */
int wp_is_valid_ipv4(const char *s);

/* Extracts deduplicated non-loopback IPv4 nameservers for `# Interface <iface>`. */
size_t wp_parse_resolv_iface(const char *text, const char *iface,
                             char out[][16], size_t max_out);

#define WP_MAX_MEMBERS 4
#define WP_MAX_SLOTS 40

enum wp_role {
    WP_ROLE_DISABLED = 0,
    WP_ROLE_ACTIVE = 1,
    WP_ROLE_STANDBY = 2
};

struct wp_member_spec {
    char iface[32];
    char dev[32];
    char gw[16];
    char ip[16];
    int up;
    unsigned weight;
    unsigned table_id;
    uint32_t mark;
    enum wp_role role;
    unsigned priority;
    unsigned base_metric;
};

const char *wp_role_name(enum wp_role r);

/* Selects the active egress set from member specs and live FSM states.
 * Pass 1: all healthy, up, active members with weight > 0.
 * Pass 2: if none, the single healthy, up, standby member with lowest priority
 *         (ties broken by index order).
 * Returns number of selected members (0 if none). */
size_t wp_select_egress(const struct wp_member_spec *specs,
                        const enum wp_state *states,
                        size_t count, int *selected_out);

/* Build smooth interleaved weighted slot schedule (e.g. weights [3,2,1] -> [0,1,2,0,1,0]).
 * Weights are clamped to 0..10; members with !healthy[i] or weights[i]==0 are skipped.
 * Returns total slot count (0 if no healthy member with weight > 0). */
size_t wp_build_weighted_slots(const unsigned *weights, const int *healthy,
                               size_t count, size_t *slots_out, size_t max_slots);

/* Parses `<iface>:<dev>:<gw>:<ip>:<up>:<weight>:<table_id>:<mark_hex>[:<role>:<priority>[:<base_metric>]]`.
 * Returns 0 on success, -1 on validation failure. */
int wp_parse_member_spec(const char *spec, struct wp_member_spec *out);

#endif
