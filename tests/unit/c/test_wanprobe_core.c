/* Host unit tests for lg6151m-wanprobe pure state machine, packets, and resolv parser.
 * MIT License.
 */
#include "wanprobe_core.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

static void test_fsm(void)
{
    struct wp_fsm fsm;

    /* Blackhole demote on fail_thresh=3, recover on recover_thresh=5 */
    wp_fsm_init(&fsm, WP_HEALTHY, 3, 5);
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_FAIL, 1) == WP_ACT_NONE, "fail 1 stays healthy");
    ok(fsm.state == WP_HEALTHY && fsm.fail_count == 1, "state healthy fail=1");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_FAIL, 1) == WP_ACT_NONE, "fail 2 stays healthy");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_FAIL, 1) == WP_ACT_DEMOTE, "fail 3 demotes");
    ok(fsm.state == WP_DEMOTED && fsm.fail_count == 3, "state demoted fail=3");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_FAIL, 1) == WP_ACT_NONE, "fail 4 no duplicate demote");

    /* Recovery requires 5 consecutive passes; a single fail resets pass_count */
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_OK, 1) == WP_ACT_NONE, "pass 1 stays demoted");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_OK, 1) == WP_ACT_NONE, "pass 2 stays demoted");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_FAIL, 1) == WP_ACT_NONE, "interrupted fail resets pass");
    ok(fsm.pass_count == 0 && fsm.state == WP_DEMOTED, "pass count reset");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_OK, 1) == WP_ACT_NONE, "recover pass 1");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_OK, 1) == WP_ACT_NONE, "recover pass 2");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_OK, 1) == WP_ACT_NONE, "recover pass 3");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_OK, 1) == WP_ACT_NONE, "recover pass 4");
    ok(wp_fsm_step(&fsm, WP_EV_PROBE_OK, 1) == WP_ACT_RECOVER, "recover pass 5 recovers");
    ok(fsm.state == WP_HEALTHY && fsm.pass_count == 0 && fsm.fail_count == 0, "healthy clean");

    /* Instant carrier-down with backup up */
    wp_fsm_init(&fsm, WP_HEALTHY, 3, 5);
    ok(wp_fsm_step(&fsm, WP_EV_CARRIER_DOWN, 1) == WP_ACT_DEMOTE, "carrier down demotes immediately");
    ok(fsm.state == WP_DEMOTED, "state demoted after carrier down");
    ok(wp_fsm_step(&fsm, WP_EV_CARRIER_UP, 1) == WP_ACT_NONE, "carrier up while demoted does not flap");
    ok(fsm.state == WP_DEMOTED, "still demoted awaiting probes");

    /* Carrier-down with no backup goes WP_DOWN without route churn */
    wp_fsm_init(&fsm, WP_HEALTHY, 3, 5);
    ok(wp_fsm_step(&fsm, WP_EV_CARRIER_DOWN, 0) == WP_ACT_NONE, "carrier down no backup no demote");
    ok(fsm.state == WP_DOWN, "state down without backup");
    ok(wp_fsm_step(&fsm, WP_EV_CARRIER_UP, 0) == WP_ACT_NONE, "carrier up from down");
    ok(fsm.state == WP_HEALTHY, "state healthy after carrier up from down");
    ok(strcmp(wp_state_name(WP_DOWN), "down") == 0, "state name down");
    ok(strcmp(wp_state_name(WP_HEALTHY), "healthy") == 0, "state name healthy");
    ok(strcmp(wp_state_name(WP_DEMOTED), "demoted") == 0, "state name demoted");
}

static void test_icmp(void)
{
    uint8_t echo[16];
    uint8_t pkt[36];
    uint32_t src_ip = 0;
    size_t n;

    n = wp_icmp_build_echo(echo, sizeof echo, 0x1234, 0x0042, 0x0102030405060708ULL);
    ok(n == 16, "icmp echo length 16");
    ok(echo[0] == 8 && echo[1] == 0, "icmp echo type/code");
    ok(wp_icmp_checksum(echo, n) == 0, "icmp checksum verifies to 0");

    /* Build synthetic IPv4 + ICMP Echo Reply (20-byte IP header + 16-byte ICMP) */
    memset(pkt, 0, sizeof pkt);
    pkt[0] = 0x45; /* IPv4, IHL=5 (20 bytes) */
    pkt[9] = 1;    /* IPPROTO_ICMP */
    pkt[12] = 192; pkt[13] = 0; pkt[14] = 2; pkt[15] = 1;
    memcpy(pkt + 20, echo, 16);
    pkt[20] = 0;   /* Echo Reply */

    ok(wp_icmp_match_reply(pkt, sizeof pkt, 0x1234, 0x0042, &src_ip) == 1, "icmp reply matches");
    ok(src_ip != 0, "src_ip populated");
    ok(wp_icmp_match_reply(pkt, sizeof pkt, 0x1234, 0x0043, NULL) == 0, "wrong seq rejected");
    ok(wp_icmp_match_reply(pkt, sizeof pkt, 0x9999, 0x0042, NULL) == 0, "wrong id rejected");
    pkt[20] = 8;
    ok(wp_icmp_match_reply(pkt, sizeof pkt, 0x1234, 0x0042, NULL) == 0, "echo request rejected");
}

static void test_dns(void)
{
    static const uint8_t expect_qname[] = {
        5, 'p', 'r', 'o', 'b', 'e',
        7, 'i', 'n', 'v', 'a', 'l', 'i', 'd',
        0
    };
    uint8_t q[64];
    uint8_t resp[16];
    size_t n;

    ok(wp_dns_build_probe(q, 30, 0xabcd) == 0, "dns probe rejects cap < 31");
    n = wp_dns_build_probe(q, sizeof q, 0xabcd);
    ok(n == 31, "dns probe len 31");
    ok(q[0] == 0xab && q[1] == 0xcd, "dns txid");
    ok(q[2] == 0x01 && q[5] == 0x01, "dns RD=1 QDCOUNT=1");
    ok(memcmp(q + 12, expect_qname, sizeof expect_qname) == 0, "dns qname probe.invalid");
    ok(q[27] == 0x00 && q[28] == 0x01, "dns qtype A");
    ok(q[29] == 0x00 && q[30] == 0x01, "dns qclass IN");
    ok(wp_dns_match_reply(q, n, 0xabcd) == 0, "query (QR=0) rejected");

    memcpy(resp, q, 12);
    resp[2] = 0x81; /* QR=1, RD=1 */
    ok(wp_dns_match_reply(resp, 12, 0xabcd) == 1, "dns response matched");
    ok(wp_dns_match_reply(resp, 12, 0x0001) == 0, "dns wrong txid rejected");
    ok(wp_dns_match_reply(resp, 11, 0xabcd) == 0, "dns truncated header rejected");
}

static void test_resolv(void)
{
    static const char sample[] =
        "# Interface wan\n"
        "nameserver 192.0.2.10\n"
        "nameserver 192.0.2.10\n"
        "nameserver 127.0.0.1\n"
        "nameserver 2001:db8::1\n"
        "nameserver 192.0.2.11\n"
        "# Interface wwan\n"
        "nameserver 198.51.100.1\n"
        "# Interface wan6\n"
        "nameserver 2001:db8::2\n";
    char out[4][16];
    size_t n;

    ok(wp_is_valid_ipv4("192.0.2.10") == 1, "valid ipv4");
    ok(wp_is_valid_ipv4("256.0.0.1") == 0, "invalid octet");
    ok(wp_is_valid_ipv4("2001:db8::1") == 0, "ipv6 rejected");
    ok(wp_is_valid_ipv4("192.0.2.1x") == 0, "trailing char rejected");

    n = wp_parse_resolv_iface(sample, "wan", out, 4);
    ok(n == 2, "wan yields 2 deduped non-loopback ipv4 nameservers");
    ok(strcmp(out[0], "192.0.2.10") == 0, "wan ns[0]");
    ok(strcmp(out[1], "192.0.2.11") == 0, "wan ns[1]");

    n = wp_parse_resolv_iface(sample, "wwan", out, 4);
    ok(n == 1 && strcmp(out[0], "198.51.100.1") == 0, "wwan ns[0]");

    n = wp_parse_resolv_iface(sample, "wan6", out, 4);
    ok(n == 0, "wan6 ipv6-only yields 0 ipv4");
}

static void test_weighted_slots(void)
{
    size_t slots[WP_MAX_SLOTS];
    unsigned w_eq[3] = { 1, 1, 1 };
    int h_all[3] = { 1, 1, 1 };
    size_t n;

    n = wp_build_weighted_slots(w_eq, h_all, 3, slots, WP_MAX_SLOTS);
    ok(n == 3 && slots[0] == 0 && slots[1] == 1 && slots[2] == 2, "equal weights 1:1:1");

    unsigned w_un[3] = { 3, 2, 1 };
    n = wp_build_weighted_slots(w_un, h_all, 3, slots, WP_MAX_SLOTS);
    ok(n == 6 && slots[0] == 0 && slots[1] == 1 && slots[2] == 2 &&
       slots[3] == 0 && slots[4] == 1 && slots[5] == 0, "interleaved 3:2:1");

    int h_mid_down[3] = { 1, 0, 1 };
    n = wp_build_weighted_slots(w_un, h_mid_down, 3, slots, WP_MAX_SLOTS);
    ok(n == 4 && slots[0] == 0 && slots[1] == 2 && slots[2] == 0 && slots[3] == 0, "unhealthy skipped");

    unsigned w_zero[3] = { 2, 0, 1 };
    n = wp_build_weighted_slots(w_zero, h_all, 3, slots, WP_MAX_SLOTS);
    ok(n == 3 && slots[0] == 0 && slots[1] == 2 && slots[2] == 0, "weight 0 skipped");

    unsigned w_big[2] = { 25, 1 };
    int h_two[2] = { 1, 1 };
    n = wp_build_weighted_slots(w_big, h_two, 2, slots, WP_MAX_SLOTS);
    ok(n == 11 && slots[0] == 0 && slots[1] == 1 && slots[2] == 0, "weight >10 clamped to 10");

    int h_none[3] = { 0, 0, 0 };
    n = wp_build_weighted_slots(w_un, h_none, 3, slots, WP_MAX_SLOTS);
    ok(n == 0, "all down yields 0 slots");
}

static void test_member_spec(void)
{
    struct wp_member_spec m;

    ok(wp_parse_member_spec("wan:eth1:192.0.2.1:192.0.2.2:1:3:101:0x100", &m) == 0, "valid wan spec");
    ok(strcmp(m.iface, "wan") == 0 && strcmp(m.dev, "eth1") == 0, "parsed iface/dev");
    ok(strcmp(m.gw, "192.0.2.1") == 0 && strcmp(m.ip, "192.0.2.2") == 0, "parsed gw/ip");
    ok(m.up == 1 && m.weight == 3 && m.table_id == 101 && m.mark == 0x100U, "parsed flags/mark");
    ok(m.role == WP_ROLE_ACTIVE && m.priority == 1 && m.base_metric == 10, "legacy 8-field role defaults");

    ok(wp_parse_member_spec("wwan:wwan0::10.0.0.2:1:0:102:200", &m) == 0, "legacy weight=0 maps disabled");
    ok(m.role == WP_ROLE_DISABLED && m.mark == 0x200U, "legacy weight=0 disabled");

    ok(wp_parse_member_spec("wwan:wwan0::10.0.0.2:1:2:102:200:standby:2", &m) == 0, "10-field standby spec");
    ok(m.role == WP_ROLE_STANDBY && m.priority == 2 && m.base_metric == 40, "10-field standby defaults");

    ok(wp_parse_member_spec("wifiwan:phy1-sta0:203.0.113.1:203.0.113.2:1:1:103:0x300:active:3:12", &m) == 0, "11-field active spec");
    ok(m.role == WP_ROLE_ACTIVE && m.priority == 3 && m.base_metric == 12, "11-field active values");

    ok(wp_parse_member_spec("wan:eth1:::1:1:101:0x100:bogus:1", &m) != 0, "invalid role rejected");
    ok(wp_parse_member_spec("wan:eth1:::1:1:101:0x100:standby:0", &m) != 0, "priority=0 rejected");
    ok(wp_parse_member_spec("wan:eth1:::1:1:101:0x100:active:1:100", &m) != 0, "base_metric=100 rejected");
    ok(wp_parse_member_spec("wan:eth1:::1:1:101:0x100:active", &m) != 0, "9-field spec rejected");

    ok(wp_parse_member_spec("wifiwan:phy1-sta0:::0:1:103:0x300", &m) == 0, "down empty gw/ip allowed");
    ok(m.up == 0 && m.table_id == 103 && m.mark == 0x300U, "down fields");

    ok(wp_parse_member_spec("bad-name:eth1:::1:1:101:0x100", &m) != 0, "invalid iface rejected");
    ok(wp_parse_member_spec("wan:eth1:999.0.0.1:::1:101:0x100", &m) != 0, "bad gw rejected");
    ok(wp_parse_member_spec("wan:eth1:::2:1:101:0x100", &m) != 0, "up=2 rejected");
    ok(wp_parse_member_spec("wan:eth1:::1:11:101:0x100", &m) != 0, "weight=11 rejected");
    ok(wp_parse_member_spec("wan:eth1:::1:1:99:0x100", &m) != 0, "table=99 rejected");
    ok(wp_parse_member_spec("wan:eth1:::1:1:101:0x0", &m) != 0, "mark=0 rejected");
    ok(wp_parse_member_spec("wan:eth1:::1:1:101", &m) != 0, "too few fields rejected");
}

static void test_select_egress(void)
{
    struct wp_member_spec specs[3];
    enum wp_state states[3];
    int sel[3];
    size_t n;

    ok(strcmp(wp_role_name(WP_ROLE_ACTIVE), "active") == 0, "role name active");
    ok(strcmp(wp_role_name(WP_ROLE_STANDBY), "standby") == 0, "role name standby");
    ok(strcmp(wp_role_name(WP_ROLE_DISABLED), "disabled") == 0, "role name disabled");

    /* 3-way active: all healthy -> all 3 selected. */
    memset(specs, 0, sizeof specs);
    specs[0].role = WP_ROLE_ACTIVE; specs[0].up = 1; specs[0].weight = 1; specs[0].priority = 1;
    specs[1].role = WP_ROLE_ACTIVE; specs[1].up = 1; specs[1].weight = 2; specs[1].priority = 2;
    specs[2].role = WP_ROLE_ACTIVE; specs[2].up = 1; specs[2].weight = 1; specs[2].priority = 3;
    states[0] = WP_HEALTHY; states[1] = WP_HEALTHY; states[2] = WP_HEALTHY;
    n = wp_select_egress(specs, states, 3, sel);
    ok(n == 3 && sel[0] && sel[1] && sel[2], "3-way active all healthy");

    /* 2-way active + 1 standby: one active down -> stay on remaining active, do NOT pull standby. */
    specs[2].role = WP_ROLE_STANDBY; specs[2].priority = 1;
    states[0] = WP_DEMOTED; states[1] = WP_HEALTHY; states[2] = WP_HEALTHY;
    n = wp_select_egress(specs, states, 3, sel);
    ok(n == 1 && !sel[0] && sel[1] && !sel[2], "2+1 one active demoted stays on active");

    /* 2-way active + 1 standby: both active down -> failover to standby. */
    states[0] = WP_DEMOTED; states[1] = WP_DOWN; states[2] = WP_HEALTHY;
    n = wp_select_egress(specs, states, 3, sel);
    ok(n == 1 && !sel[0] && !sel[1] && sel[2], "2+1 both active down fails over to standby");

    /* 1 active + 2 standby: standby priority ordering (prio 1 beats prio 2). */
    specs[0].role = WP_ROLE_ACTIVE;  specs[0].priority = 1;
    specs[1].role = WP_ROLE_STANDBY; specs[1].priority = 2;
    specs[2].role = WP_ROLE_STANDBY; specs[2].priority = 1;
    states[0] = WP_DEMOTED; states[1] = WP_HEALTHY; states[2] = WP_HEALTHY;
    n = wp_select_egress(specs, states, 3, sel);
    ok(n == 1 && !sel[0] && !sel[1] && sel[2], "lower priority standby wins");

    /* When prio 1 standby is demoted, prio 2 standby takes over. */
    states[2] = WP_DEMOTED;
    n = wp_select_egress(specs, states, 3, sel);
    ok(n == 1 && !sel[0] && sel[1] && !sel[2], "next priority standby takes over");

    /* Disabled member is never selected even when healthy and all others down. */
    specs[1].role = WP_ROLE_DISABLED;
    states[0] = WP_DEMOTED; states[1] = WP_HEALTHY; states[2] = WP_DEMOTED;
    n = wp_select_egress(specs, states, 3, sel);
    ok(n == 0 && !sel[0] && !sel[1] && !sel[2], "disabled ignored even when healthy");

    /* Single active healthy -> count=1. */
    specs[0].role = WP_ROLE_ACTIVE; states[0] = WP_HEALTHY;
    specs[1].role = WP_ROLE_DISABLED; states[1] = WP_HEALTHY;
    specs[2].role = WP_ROLE_STANDBY; states[2] = WP_HEALTHY;
    n = wp_select_egress(specs, states, 3, sel);
    ok(n == 1 && sel[0] && !sel[1] && !sel[2], "single active healthy");
}

int main(void)
{
    test_fsm();
    test_icmp();
    test_dns();
    test_resolv();
    test_weighted_slots();
    test_member_spec();
    test_select_egress();
    printf("test_wanprobe: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
