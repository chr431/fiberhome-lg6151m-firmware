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
    uint8_t q[32];
    uint8_t resp[16];
    size_t n;

    n = wp_dns_build_probe(q, sizeof q, 0xabcd);
    ok(n == 17, "dns probe len 17");
    ok(q[0] == 0xab && q[1] == 0xcd, "dns txid");
    ok(q[2] == 0x01 && q[5] == 0x01, "dns RD=1 QDCOUNT=1");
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

int main(void)
{
    test_fsm();
    test_icmp();
    test_dns();
    test_resolv();
    printf("test_wanprobe: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
