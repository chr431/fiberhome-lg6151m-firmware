/* Host unit tests for the hardware-surface cores: the LED policy
 * (v5led_core), the fan/thermal judgement (hwmon_core) and the SNTP
 * decision (time_core). Every case is a scenario from the board: the panel
 * map and the V4 LED lessons, the tach-less second fan, and the fake-date
 * suppression the time service exists for. */
#include "lg6151m-led_core.h"
#include "hwmon_core.h"
#include "time_core.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

#define CHECK(cond) do { \
        checks++; \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

/* NTP stamp helpers: build a 64-bit stamp from Unix seconds + fraction. */
static void put_stamp(unsigned char *pkt, int off, long long unix_ms)
{
    long long secs = unix_ms / 1000 + V5_NTP_UNIX_DELTA_SECONDS;
    unsigned frac = (unsigned)((unix_ms % 1000) * 1000);
    /* fraction is 1/2^32 units: ms -> frac = ms * 2^32 / 1000 ~= ms<<22 */
    frac = (unsigned)(((unsigned long long)(unix_ms % 1000) << 32) / 1000);
    pkt[off + 0] = (unsigned char)(secs >> 24);
    pkt[off + 1] = (unsigned char)(secs >> 16);
    pkt[off + 2] = (unsigned char)(secs >> 8);
    pkt[off + 3] = (unsigned char)secs;
    pkt[off + 4] = (unsigned char)(frac >> 24);
    pkt[off + 5] = (unsigned char)(frac >> 16);
    pkt[off + 6] = (unsigned char)(frac >> 8);
    pkt[off + 7] = (unsigned char)frac;
}

int main(void)
{
    unsigned char lv[LG_LED_COUNT];
    struct lg_led_input in;

    /* --- the LED policy ---------------------------------------------- */
    memset(&in, 0, sizeof in);
    CHECK(lg_led_levels(&in, lv) == 0);
    CHECK(lv[LG_LED_WIFI] == 0);
    for (int i = 0; i < LG_LED_COUNT; i++) {
        CHECK(lv[i] == 0);
    }

    /* The wired-egress lamp: network.path names the winning uplink and
     * network.wire_probe says its first hop answered. A cellular path or a
     * down/unknown probe is not lit; split still carries the wire. */
    in.have_path = 1;
    in.have_wire_probe = 1;
    snprintf(in.path, sizeof in.path, "ethernet");
    snprintf(in.wire_probe, sizeof in.wire_probe, "up");
    CHECK(lg_led_levels(&in, lv) == 1 && lv[LG_LED_WAN] == 255);
    snprintf(in.path, sizeof in.path, "split");
    CHECK(lg_led_levels(&in, lv) == 1 && lv[LG_LED_WAN] == 255);
    snprintf(in.path, sizeof in.path, "cellular");
    CHECK(lg_led_levels(&in, lv) == 0 && lv[LG_LED_WAN] == 0);
    snprintf(in.path, sizeof in.path, "ethernet");
    snprintf(in.wire_probe, sizeof in.wire_probe, "down");
    CHECK(lg_led_levels(&in, lv) == 0 && lv[LG_LED_WAN] == 0);
    snprintf(in.wire_probe, sizeof in.wire_probe, "unknown");
    CHECK(lg_led_levels(&in, lv) == 0 && lv[LG_LED_WAN] == 0);
    in.have_path = 0;
    in.have_wire_probe = 0;

    memset(&in, 0, sizeof in);
    in.wifi_ap_up = 1;
    CHECK(lg_led_levels(&in, lv) == 1);
    CHECK(lv[LG_LED_WIFI] == 255);

    /* 2026-12-01: the wifi lamp says whether the AP serves, and nothing
     * else. The fold drives no lamp - a card out while the wire carried the
     * traffic used to blink "WiFi" for four minutes on a box whose WiFi was
     * fine - so health down changes nothing on this channel, on either blink
     * phase, and neither does degraded. */
    in.have_health = 1;
    snprintf(in.health, sizeof in.health, "down");
    in.blink = 0;
    CHECK(lg_led_levels(&in, lv) == 1 && lv[LG_LED_WIFI] == 255);
    in.blink = 1;
    CHECK(lg_led_levels(&in, lv) == 1 && lv[LG_LED_WIFI] == 255);
    snprintf(in.health, sizeof in.health, "degraded");
    CHECK(lg_led_levels(&in, lv) == 1 && lv[LG_LED_WIFI] == 255);
    in.have_health = 0;

    /* The plane's verdict is the claim (the 2026-10-21 V4 report: a netdev
     * that is up is not an AP that beacons). wifi.ap ok lights the lamp with
     * no AP netdev at all - the dual-BSS fallback has no ap-mld0 - wifi.ap
     * down darks it under an IFF_UP netdev, and any other word is no
     * verdict: the netdev's IFF_UP stands in. */
    in.wifi_ap_up = 0;
    in.have_wifi_ap = 1;
    snprintf(in.wifi_ap, sizeof in.wifi_ap, "ok");
    CHECK(lg_led_levels(&in, lv) == 1 && lv[LG_LED_WIFI] == 255);
    snprintf(in.wifi_ap, sizeof in.wifi_ap, "down");
    in.wifi_ap_up = 1;
    CHECK(lg_led_levels(&in, lv) == 0 && lv[LG_LED_WIFI] == 0);
    snprintf(in.wifi_ap, sizeof in.wifi_ap, "unknown");
    CHECK(lg_led_levels(&in, lv) == 1 && lv[LG_LED_WIFI] == 255);
    in.wifi_ap_up = 0;
    CHECK(lg_led_levels(&in, lv) == 0 && lv[LG_LED_WIFI] == 0);
    in.have_wifi_ap = 0;
    in.wifi_ap_up = 1;

    /* signal columns: registered, NR, strong CSQ -> 5g-good only */
    in.have_health = 0;
    in.have_reg = 1;
    snprintf(in.reg, sizeof in.reg, "home");
    in.have_rssi = 1;
    in.rssi = 25;
    in.have_act = 1;
    in.act = 11;
    in.have_bearer = 1;
    in.bearer_up = 1;
    CHECK(lg_led_levels(&in, lv) == 2);
    CHECK(lv[LG_LED_5G_GREEN] == 255);
    CHECK(lv[LG_LED_5G_AMBER] == 0 && lv[LG_LED_5G_RED] == 0);
    CHECK(lv[LG_LED_4G_GREEN] == 0 && lv[LG_LED_4G_RED] == 0);

    /* LTE mid signal -> 4g-fair */
    in.act = 7;
    in.rssi = 15;
    CHECK(lg_led_levels(&in, lv) == 2);
    CHECK(lv[LG_LED_4G_AMBER] == 255);
    CHECK(lv[LG_LED_4G_GREEN] == 0 && lv[LG_LED_5G_RED] == 0);

    /* 2026-11-17: weak while the box is online is amber, never red. Red is
     * the data plane's verdict, so a radio reading can no longer paint it. */
    in.act = 11;
    in.rssi = 4;
    CHECK(lg_led_levels(&in, lv) == 2);
    CHECK(lv[LG_LED_5G_AMBER] == 255);
    CHECK(lv[LG_LED_5G_RED] == 0 && lv[LG_LED_4G_RED] == 0);

    /* CSQ 99 ("not known or not detectable") and any out-of-range number is no
     * reading at all - the columns go dark. It used to paint the bad column
     * red while the box was passing traffic (the false red, 2026-11-17). */
    in.rssi = 99;
    CHECK(lg_led_signal_quality(99) == -1);
    CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, NULL) == LG_LED_COLOUR_UNKNOWN);
    CHECK(lg_led_levels(&in, lv) == 1);
    CHECK(lv[LG_LED_5G_RED] == 0 && lv[LG_LED_5G_AMBER] == 0 && lv[LG_LED_5G_GREEN] == 0);
    in.rssi = 32;
    CHECK(lg_led_levels(&in, lv) == 1);
    CHECK(lv[LG_LED_5G_RED] == 0);
    in.rssi = -1;
    CHECK(lg_led_levels(&in, lv) == 1);

    /* red is the data plane's verdict: no bearer address. Both columns say it,
     * because which radio was carrying the traffic is beside the point. */
    in.rssi = 25;
    in.bearer_up = 0;
    {
        enum lg_led_reason why = LG_LED_REASON_NONE;

        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, &why) == LG_LED_COLOUR_RED);
        CHECK(why == LG_LED_REASON_NO_BEARER);
        CHECK(strcmp(lg_led_reason_name(why), "no_bearer") == 0);
    }
    CHECK(lg_led_levels(&in, lv) == 3);
    CHECK(lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    in.bearer_up = 1;
    snprintf(in.reg, sizeof in.reg, "none");
    /* 2026-11-18: a registration fact that contradicts a live bearer is a
     * reading to distrust, not an outage. COPS answers "+COPS: 0,2" for
     * seconds while a cell is re-selected; that used to redden the panel on a
     * box that was passing traffic. Amber: online, quality unknown. */
    {
        enum lg_led_reason why = LG_LED_REASON_NONE;

        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, &why) == LG_LED_COLOUR_AMBER);
        CHECK(why == LG_LED_REASON_REG_CONFLICT);
    }
    CHECK(lg_led_levels(&in, lv) == 2);
    CHECK(lv[LG_LED_4G_RED] == 0 && lv[LG_LED_5G_RED] == 0);

    /* 2026-11-23: the card was pulled and the panel stayed amber. A SIM pull
     * leaves the old wwan0 address behind, so data_if_up still reads 1 and the
     * contradiction rule above saw a live bearer. The card's own answer is the
     * hard fact: absent (or PIN-locked) reds both columns, and it does so at
     * once - there is nothing to dwell on. */
    in.have_sim = 1;
    snprintf(in.sim, sizeof in.sim, "absent");
    {
        enum lg_led_reason why = LG_LED_REASON_NONE;

        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_AMBER, &why) ==
              LG_LED_COLOUR_RED);
        CHECK(why == LG_LED_REASON_SIM_NOT_READY);
        CHECK(strcmp(lg_led_reason_name(why), "sim_not_ready") == 0);
    }
    CHECK(lg_led_levels(&in, lv) == 3);
    CHECK(lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    {
        struct lg_led_signal_state sig;
        memset(&sig, 0, sizeof sig);
        sig.colour = LG_LED_COLOUR_AMBER;
        CHECK(lg_led_levels_ex(&in, &sig, 1000, 15000, lv) == 3);
        CHECK(lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
        CHECK(sig.colour == LG_LED_COLOUR_RED);
    }
    /* A ready card does not overrule the contradiction rule: a COPS 0,2
     * reading beside a live bearer is still the amber case, not red. */
    snprintf(in.sim, sizeof in.sim, "ready");
    {
        enum lg_led_reason why = LG_LED_REASON_NONE;

        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, &why) ==
              LG_LED_COLOUR_AMBER);
        CHECK(why == LG_LED_REASON_REG_CONFLICT);
    }
    in.have_sim = 0;

    /* with no bearer claim at all, "not registered" is the only evidence there
     * is and it is still the data plane's absence */
    in.have_bearer = 0;
    {
        enum lg_led_reason why = LG_LED_REASON_NONE;

        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, &why) == LG_LED_COLOUR_RED);
        CHECK(why == LG_LED_REASON_NOT_REGISTERED);
        /* 2026-12-03: the fact is the modem's own registration report, which
         * also says "searching" and "denied" - the other two ways to be off
         * the network, and red here for the same reason as "none". */
        snprintf(in.reg, sizeof in.reg, "searching");
        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, &why) == LG_LED_COLOUR_RED);
        CHECK(why == LG_LED_REASON_NOT_REGISTERED);
        snprintf(in.reg, sizeof in.reg, "denied");
        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, &why) == LG_LED_COLOUR_RED);
        CHECK(why == LG_LED_REASON_NOT_REGISTERED);
        snprintf(in.reg, sizeof in.reg, "none");
    }
    CHECK(lg_led_levels(&in, lv) == 3);
    CHECK(lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    in.have_bearer = 1;
    /* 2026-12-03: "roaming" is a word the plane publishes now, and it is
     * registered: the quality claim is made exactly as for home (rssi 25 on
     * NR: 5g-good lit, nothing else). The old "roam" here was a word no
     * producer ever published, so the case proved less than it read. */
    snprintf(in.reg, sizeof in.reg, "roaming");
    CHECK(lg_led_levels(&in, lv) == 2);
    CHECK(lv[LG_LED_5G_GREEN] == 255 && lv[LG_LED_4G_RED] == 0);
    /* searching or denied beside a live bearer: the amber case, as "none" */
    {
        enum lg_led_reason why = LG_LED_REASON_NONE;

        snprintf(in.reg, sizeof in.reg, "searching");
        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, &why) == LG_LED_COLOUR_AMBER);
        CHECK(why == LG_LED_REASON_REG_CONFLICT);
        snprintf(in.reg, sizeof in.reg, "denied");
        CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, &why) == LG_LED_COLOUR_AMBER);
        CHECK(why == LG_LED_REASON_REG_CONFLICT);
    }
    snprintf(in.reg, sizeof in.reg, "home");
    in.bearer_up = 0;
    CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, NULL) == LG_LED_COLOUR_RED);
    CHECK(lg_led_levels(&in, lv) == 3);
    CHECK(lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    /* without the bearer fact the panel degrades to the quality claim, which
     * is the honest floor: no data-plane claim, no red */
    in.have_bearer = 0;
    CHECK(lg_led_levels(&in, lv) == 2);
    CHECK(lv[LG_LED_5G_GREEN] == 255);

    /* hysteresis: green is promoted at 20 and only given up at 17, so a box
     * alternating 19 and 20 does not paint two colours */
    in.have_bearer = 1;
    in.bearer_up = 1;
    in.rssi = 19;
    CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_GREEN, NULL) == LG_LED_COLOUR_GREEN);
    in.rssi = 18;
    CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_GREEN, NULL) == LG_LED_COLOUR_GREEN);
    in.rssi = 17;
    CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_GREEN, NULL) == LG_LED_COLOUR_AMBER);
    in.rssi = 19;
    CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_AMBER, NULL) == LG_LED_COLOUR_AMBER);
    in.rssi = 20;
    CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_AMBER, NULL) == LG_LED_COLOUR_GREEN);
    CHECK(lg_led_signal_observe(&in, LG_LED_COLOUR_DARK, NULL) == LG_LED_COLOUR_GREEN);

    /* dwell: good news lands at once, bad news has to hold for the window */
    {
        struct lg_led_signal_state sig;
        memset(&sig, 0, sizeof sig);
        CHECK(lg_led_signal_step(&sig, LG_LED_COLOUR_GREEN, 0, 15000) == LG_LED_COLOUR_GREEN);
        /* one bad pass is not a verdict */
        CHECK(lg_led_signal_step(&sig, LG_LED_COLOUR_RED, 2000, 15000) == LG_LED_COLOUR_GREEN);
        CHECK(sig.candidate == LG_LED_COLOUR_RED);
        /* recovered inside the window: nothing changes, the timing is dropped */
        CHECK(lg_led_signal_step(&sig, LG_LED_COLOUR_GREEN, 4000, 15000) == LG_LED_COLOUR_GREEN);
        CHECK(sig.candidate == LG_LED_COLOUR_UNKNOWN);
        /* three bad samples in a row: red only once 15 s have passed */
        CHECK(lg_led_signal_step(&sig, LG_LED_COLOUR_RED, 6000, 15000) == LG_LED_COLOUR_GREEN);
        CHECK(lg_led_signal_step(&sig, LG_LED_COLOUR_RED, 14000, 15000) == LG_LED_COLOUR_GREEN);
        CHECK(lg_led_signal_step(&sig, LG_LED_COLOUR_RED, 21000, 15000) == LG_LED_COLOUR_RED);
        /* an unknown observation goes dark at once, dwell or not */
        CHECK(lg_led_signal_step(&sig, LG_LED_COLOUR_UNKNOWN, 22000, 15000) ==
              LG_LED_COLOUR_DARK);
        CHECK(sig.colour == LG_LED_COLOUR_DARK);
        CHECK(lg_led_signal_step(&sig, LG_LED_COLOUR_GREEN, 24000, 15000) ==
              LG_LED_COLOUR_GREEN);
    }
    /* the dwell really gates the columns, not just the word: the box is green,
     * the bearer drops, and the panel holds green until the window closes */
    memset(&in, 0, sizeof in);
    in.wifi_ap_up = 1;
    in.have_reg = 1;
    snprintf(in.reg, sizeof in.reg, "home");
    in.have_bearer = 1;
    in.bearer_up = 1;
    in.have_rssi = 1;
    in.rssi = 25;
    in.have_act = 1;
    in.act = 11;
    {
        struct lg_led_signal_state sig;
        memset(&sig, 0, sizeof sig);
        CHECK(lg_led_levels_ex(&in, &sig, 0, 15000, lv) == 2);
        CHECK(lv[LG_LED_5G_GREEN] == 255);
        in.bearer_up = 0;
        CHECK(lg_led_levels_ex(&in, &sig, 2000, 15000, lv) == 2);
        CHECK(lv[LG_LED_5G_RED] == 0 && lv[LG_LED_4G_RED] == 0);
        CHECK(lg_led_levels_ex(&in, &sig, 14999, 15000, lv) == 2);
        CHECK(lv[LG_LED_5G_RED] == 0);
        CHECK(lg_led_levels_ex(&in, &sig, 17000, 15000, lv) == 3);
        CHECK(lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
        /* an absent fact goes dark at once, not red - but the bearer claim is
         * the data plane's own word: while it is present and says "no address"
         * the panel is red whatever the radio facts say, so this case drops
         * the bearer too (2026-11-18: the criterion is no longer gated on a
         * registration fact existing). */
        in.have_reg = 0;
        CHECK(lg_led_levels_ex(&in, &sig, 18000, 15000, lv) == 3);
        CHECK(lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
        in.have_bearer = 0;
        CHECK(lg_led_levels_ex(&in, &sig, 19000, 15000, lv) == 1);
        CHECK(lv[LG_LED_5G_RED] == 0 && lv[LG_LED_4G_RED] == 0 && lv[LG_LED_WIFI] == 255);
        /* and a live bearer with no registration fact is still a data plane:
         * the columns carry the reading's quality */
        in.have_bearer = 1;
        in.bearer_up = 1;
        CHECK(lg_led_levels_ex(&in, &sig, 20000, 15000, lv) == 2);
        CHECK(lv[LG_LED_5G_GREEN] == 255);
    }

    CHECK(lg_led_signal_quality(31) == 3);
    CHECK(lg_led_signal_quality(20) == 3);
    CHECK(lg_led_signal_quality(19) == 2);
    CHECK(lg_led_signal_quality(12) == 2);
    CHECK(lg_led_signal_quality(11) == 1);
    CHECK(lg_led_signal_quality(0) == 1);
    CHECK(lg_led_signal_quality(-1) == -1);
    CHECK(lg_led_signal_quality(32) == -1);
    CHECK(lg_led_act_is_nr(11) == 1);
    CHECK(lg_led_act_is_nr(12) == 1);
    CHECK(lg_led_act_is_nr(7) == 0);

    /* --- fan and thermal ---------------------------------------------- */
    CHECK(lg_hwmon_fan_ok(1, 100, 1, 2569, 300) == 1);
    CHECK(lg_hwmon_fan_ok(1, 100, 1, 100, 300) == 0);
    CHECK(lg_hwmon_fan_ok(1, 100, 0, 0, 300) == 0);  /* commanded, tach silent */
    CHECK(lg_hwmon_fan_ok(1, 0, 1, 0, 300) == 1);    /* off, agrees */
    CHECK(lg_hwmon_fan_ok(1, 0, 0, 0, 300) == 1);
    CHECK(lg_hwmon_fan_ok(0, 0, 1, 2500, 300) == 1); /* tach alone */
    CHECK(lg_hwmon_fan_ok(0, 0, 0, 0, 300) == -1);   /* nothing measurable */
    CHECK(lg_hwmon_fan_ok(0, 0, 1, 100, 300) == 0);

    {
        long long t[3] = {44000, 45500, 43000};
        CHECK(lg_hwmon_max_temp(t, 3) == 45500);
        CHECK(lg_hwmon_max_temp(t, 0) == -1);
    }
    CHECK(lg_hwmon_temp_band(89000, 90000, 105000) == 0);
    CHECK(lg_hwmon_temp_band(90000, 90000, 105000) == 1);
    CHECK(lg_hwmon_temp_band(104999, 90000, 105000) == 1);
    CHECK(lg_hwmon_temp_band(105000, 90000, 105000) == 2);

    /* --- SNTP ---------------------------------------------------------- */
    {
        unsigned char req[V5_NTP_PACKET];
        unsigned char rsp[V5_NTP_PACKET];
        struct v5_ntp_answer ans;
        const char *why = NULL;
        long long base = 1795000000000LL; /* a sane modern date */

        v5_ntp_request(req);
        CHECK(req[0] == 0x1b);
        CHECK(req[1] == 0 && req[47] == 0);

        /* a clean exchange: t1 = base, t4 = base+1000; t2 = base+250,
         * t3 = base+500 (250/500 ms are exact quarter/half seconds, so the
         * fraction encode/decode round trip loses nothing). Stamps live at
         * bytes 32 (receive) and 40 (transmit). */
        memset(rsp, 0, sizeof rsp);
        rsp[0] = 0x24; /* LI=0 VN=4 mode=4 */
        rsp[1] = 2;    /* stratum 2 */
        put_stamp(rsp, 32, base + 250); /* receive t2 */
        put_stamp(rsp, 40, base + 500); /* transmit t3 */
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 1000, 60000, &ans, &why) == 0);
        CHECK(ans.stratum == 2);
        CHECK(ans.offset_ms == -125); /* ((250-0)+(500-1000))/2: clock fast */
        CHECK(ans.delay_ms == 750);   /* (1000-0)-(500-250) */
        CHECK(ans.leap == 0);

        /* rejections, one per reason */
        why = NULL;
        CHECK(v5_ntp_parse(rsp, 40, base, base + 100, 60000, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "short packet") == 0);
        rsp[0] = 0x22; /* mode 2 = symmetric passive, not a server answer */
        why = NULL;
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 100, 60000, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "not a server answer") == 0);
        rsp[0] = 0x04; /* version 0 */
        why = NULL;
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 100, 60000, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "version") == 0);
        rsp[0] = 0x24;
        rsp[1] = 0; /* kiss of death */
        why = NULL;
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 100, 60000, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "kiss of death") == 0);
        rsp[1] = 16; /* unsynchronized */
        why = NULL;
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 100, 60000, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "stratum") == 0);
        rsp[1] = 2;
        memset(rsp + 40, 0, 8); /* zero transmit stamp */
        why = NULL;
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 100, 60000, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "zero timestamp") == 0);
        put_stamp(rsp, 40, 1000LL * 3600 * 24 * 365 * 5); /* 1975: insane */
        why = NULL;
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 100, 60000, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "insane timestamp") == 0);
        put_stamp(rsp, 32, base + 50);
        put_stamp(rsp, 40, base + 495); /* t3-t2 = 445 inside a 100 ms trip */
        why = NULL;
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 100, 60000, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "negative delay") == 0);
        put_stamp(rsp, 40, base + 55);
        /* a server 10 s ahead of us, against a 100 ms bound: rejected */
        put_stamp(rsp, 32, base + 10000);
        put_stamp(rsp, 40, base + 10005);
        why = NULL;
        CHECK(v5_ntp_parse(rsp, sizeof rsp, base, base + 100, 100, &ans, &why) != 0);
        CHECK(why != NULL && strcmp(why, "offset beyond bound") == 0);
    }

    CHECK(v5_ntp_stamp_unix_ms(0, 0) == 0);
    {
        long long unix_ms = 1795000000123LL;
        /* fraction 0x80000000 is exactly half a second: the decode lands on
         * the second boundary + 500 ms, sub-ms lost by design */
        long long back = v5_ntp_stamp_unix_ms(
            (unsigned)(unix_ms / 1000 + V5_NTP_UNIX_DELTA_SECONDS), 0x80000000u);
        long long expect = (unix_ms - unix_ms % 1000) + 500;
        CHECK(back == expect);
    }
    CHECK(v5_time_epoch_sane(1000LL * 1640995200) == 1);      /* 2022-01-01 */
    CHECK(v5_time_epoch_sane(1000LL * 1640995199) == 0);
    CHECK(v5_time_epoch_sane(0) == 0);
    CHECK(v5_time_epoch_sane(4102444800000LL) == 0);          /* 2100-01-01 */
    CHECK(v5_time_should_step(0, 400000, 500) == 1);
    CHECK(v5_time_should_step(1, 400, 500) == 0);
    CHECK(v5_time_should_step(1, 501, 500) == 1);
    CHECK(v5_time_should_step(1, -501, 500) == 1);
    CHECK(v5_time_synced(2000, 2000) == 1);
    CHECK(v5_time_synced(2001, 2000) == 0);

    /* --- the Reset key owns the panel while a hand is on it (ADR-0043) --- */
    /* a healthy 5G panel underneath everything that follows */
    memset(&in, 0, sizeof in);
    in.wifi_ap_up = 1;
    in.have_reg = 1;    snprintf(in.reg, sizeof in.reg, "home");
    in.have_sim = 1;    snprintf(in.sim, sizeof in.sim, "ready");
    in.have_bearer = 1; in.bearer_up = 1;
    in.have_rssi = 1;   in.rssi = 25;
    in.have_act = 1;    in.act = 11;
    CHECK(lg_led_levels(&in, lv) == 2);
    CHECK(lv[LG_LED_WIFI] == 255 && lv[LG_LED_5G_GREEN] == 255);
    /* no word, or "idle", is no claim: the signal columns keep the panel */
    in.have_key = 1;
    snprintf(in.key, sizeof in.key, "idle");
    CHECK(!lg_led_key_owns_panel(&in));
    snprintf(in.key, sizeof in.key, "nonsense");
    CHECK(!lg_led_key_owns_panel(&in)); /* an unreadable fact never blanks a panel */
    CHECK(lg_led_levels(&in, lv) == 2 && lv[LG_LED_WIFI] == 255 && lv[LG_LED_5G_GREEN] == 255);
    /* hold >= 1 s slow-blinks both red lamps; < 1 s or malformed keeps dark */
    snprintf(in.key, sizeof in.key, "hold:3");
    CHECK(lg_led_key_owns_panel(&in));
    in.blink = 1;
    CHECK(lg_led_levels(&in, lv) == 2 && lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    CHECK(lv[LG_LED_WIFI] == 0 && lv[LG_LED_WAN] == 0);
    in.blink = 0;
    CHECK(lg_led_levels(&in, lv) == 0);
    for (int i = 0; i < LG_LED_COUNT; i++) {
        CHECK(lv[i] == 0);
    }
    snprintf(in.key, sizeof in.key, "hold:9");
    in.blink = 1;
    CHECK(lg_led_levels(&in, lv) == 2 && lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    snprintf(in.key, sizeof in.key, "hold:0");
    CHECK(lg_led_levels(&in, lv) == 0);
    for (int i = 0; i < LG_LED_COUNT; i++) {
        CHECK(lv[i] == 0);
    }
    snprintf(in.key, sizeof in.key, "hold:-4");
    CHECK(lg_led_levels(&in, lv) == 0);
    /* armed: both red lamps, steady (unified with RESET red) */
    snprintf(in.key, sizeof in.key, "armed");
    CHECK(lg_led_levels(&in, lv) == 2 && lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    CHECK(lv[LG_LED_WIFI] == 0 && lv[LG_LED_4G_GREEN] == 0 && lv[LG_LED_5G_GREEN] == 0 && lv[LG_LED_WAN] == 0);
    /* ack: wifi lamp only (distinct from WPS green) */
    snprintf(in.key, sizeof in.key, "ack");
    CHECK(lg_led_levels(&in, lv) == 1 && lv[LG_LED_WIFI] == 255);
    CHECK(lv[LG_LED_4G_GREEN] == 0 && lv[LG_LED_5G_GREEN] == 0 && lv[LG_LED_4G_RED] == 0 && lv[LG_LED_5G_RED] == 0);
    /* stuck: both red lamps, steady */
    snprintf(in.key, sizeof in.key, "stuck");
    CHECK(lg_led_levels(&in, lv) == 2 && lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    /* refused: red one pass, orange the next */
    snprintf(in.key, sizeof in.key, "refused");
    in.blink = 1;
    CHECK(lg_led_levels(&in, lv) == 2 && lv[LG_LED_4G_RED] == 255 && lv[LG_LED_5G_RED] == 255);
    in.blink = 0;
    CHECK(lg_led_levels(&in, lv) == 2 && lv[LG_LED_4G_AMBER] == 255 && lv[LG_LED_5G_AMBER] == 255);
    /* the signal columns keep their own time underneath: when the key lets
     * go the panel returns to the verdict the dwell state had reached */
    {
        struct lg_led_signal_state sig;

        memset(&sig, 0, sizeof sig);
        in.blink = 0;
        snprintf(in.key, sizeof in.key, "armed");
        CHECK(lg_led_levels_ex(&in, &sig, 1000, 15000, lv) == 2);
        CHECK(sig.colour == LG_LED_COLOUR_GREEN && sig.why == LG_LED_REASON_QUALITY);
        snprintf(in.key, sizeof in.key, "idle");
        CHECK(lg_led_levels_ex(&in, &sig, 2000, 15000, lv) == 2 && lv[LG_LED_5G_GREEN] == 255);
    }
    in.have_key = 0;

    printf("test_hw_surface: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
