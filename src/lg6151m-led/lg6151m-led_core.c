#include "lg6151m-led_core.h"

#include <stdlib.h>
#include <string.h>

int lg_led_signal_quality(int rssi)
{
    if (rssi < 0 || rssi > 31) {
        /* 99 is CSQ's "not known or not detectable": not a weak signal, no
         * signal claim at all. */
        return -1;
    }
    if (rssi >= 20) {
        return 3;
    }
    if (rssi >= 12) {
        return 2;
    }
    return 1;
}

int lg_led_act_is_nr(int act)
{
    return act >= 11;
}

/* modem.reg is the modem's own registration report (lg6151m-modemd, read from
 * +C5GREG / +CEREG / +CREG since 2026-12-03). Registered is home or roaming;
 * none, searching and denied are the three ways to be off the network. Until
 * then the fact was read from COPS and only ever said home, none or unknown -
 * which is how "roam", a word the plane never published, sat in this file's
 * comparison and was believed to be handled. */
static int reg_registered(const char *reg)
{
    return reg != NULL && (strcmp(reg, "home") == 0 || strcmp(reg, "roaming") == 0);
}

static int reg_unregistered(const char *reg)
{
    return reg != NULL && (strcmp(reg, "none") == 0 || strcmp(reg, "searching") == 0 ||
                           strcmp(reg, "denied") == 0);
}

const char *lg_led_reason_name(enum lg_led_reason why)
{
    switch (why) {
    case LG_LED_REASON_NO_FACT: return "no_fact";
    case LG_LED_REASON_SIM_NOT_READY: return "sim_not_ready";
    case LG_LED_REASON_NO_BEARER: return "no_bearer";
    case LG_LED_REASON_NOT_REGISTERED: return "not_registered";
    case LG_LED_REASON_REG_CONFLICT: return "reg_conflict";
    case LG_LED_REASON_NO_RSSI: return "no_rssi";
    case LG_LED_REASON_QUALITY: return "quality";
    case LG_LED_REASON_HYSTERESIS: return "hysteresis";
    case LG_LED_REASON_NONE:
    default: return "none";
    }
}

int lg_led_signal_observe(const struct lg_led_input *in, int shown, enum lg_led_reason *why)
{
    enum lg_led_reason reason = LG_LED_REASON_NONE;
    int q;
    int colour;

    /* A card that is out (or locked behind a PIN) is a hard absence, and it
     * outranks a stale bearer: pulling the card leaves wwan0's old address in
     * place, so data_if_up still reads 1. The measured 2026-11-23 report was
     * exactly that box - card out, reg=none, data_if_up=1 - and the old
     * contradiction rule painted it amber. */
    if (in->have_sim &&
        (strcmp(in->sim, "absent") == 0 || strcmp(in->sim, "locked") == 0)) {
        reason = LG_LED_REASON_SIM_NOT_READY;
        colour = LG_LED_COLOUR_RED;
        goto out;
    }
    /* The data plane answers next: the bearer interface either holds an
     * address or it does not. */
    if (in->have_bearer && !in->bearer_up) {
        reason = LG_LED_REASON_NO_BEARER;
        colour = LG_LED_COLOUR_RED;
        goto out;
    }
    if (!in->have_bearer) {
        /* No bearer claim at all: registration is the only evidence there is,
         * and "not registered" with nothing else to go on is still the data
         * plane's absence. */
        if (!in->have_reg) {
            reason = LG_LED_REASON_NO_FACT;
            colour = LG_LED_COLOUR_UNKNOWN;
            goto out;
        }
        if (reg_unregistered(in->reg)) {
            reason = LG_LED_REASON_NOT_REGISTERED;
            colour = LG_LED_COLOUR_RED;
            goto out;
        }
    } else if (in->have_reg && reg_unregistered(in->reg)) {
        /* Contradiction: the bearer holds an address while the modem reports
         * no registration (none, searching or denied). The bearer is the data
         * plane's own claim, so the box HAS one - this is a radio reading to
         * distrust, not an outage. Amber: online, quality unknown. Before
         * 2026-11-18 this case was red, and a cell re-selection that answered
         * "+COPS: 0,2" for a few seconds reddened a panel on a box that was
         * passing traffic. */
        reason = LG_LED_REASON_REG_CONFLICT;
        colour = LG_LED_COLOUR_AMBER;
        goto out;
    }
    if (in->have_reg && !reg_registered(in->reg)) {
        reason = LG_LED_REASON_NO_FACT;
        colour = LG_LED_COLOUR_UNKNOWN;
        goto out;
    }
    /* Online, so the columns are a quality claim, and an unusable number is
     * no claim: dark, never red. */
    if (!in->have_rssi || in->rssi < 0) {
        reason = LG_LED_REASON_NO_RSSI;
        colour = LG_LED_COLOUR_UNKNOWN;
        goto out;
    }
    q = lg_led_signal_quality(in->rssi);
    if (q < 0) {
        reason = LG_LED_REASON_NO_RSSI;
        colour = LG_LED_COLOUR_UNKNOWN;
        goto out;
    }
    if (q == 3) {
        reason = LG_LED_REASON_QUALITY;
        colour = LG_LED_COLOUR_GREEN;
        goto out;
    }
    /* Hysteresis: green is promoted at 20 and only given up at 17, so a
     * reading that sits on the edge (this box alternates 19 and 20) does not
     * paint the panel two colours. */
    if (q == 2 && shown == LG_LED_COLOUR_GREEN && in->rssi > 17) {
        reason = LG_LED_REASON_HYSTERESIS;
        colour = LG_LED_COLOUR_GREEN;
        goto out;
    }
    /* q == 1 (weak) lands here too: a working link is amber, never red. */
    reason = LG_LED_REASON_QUALITY;
    colour = LG_LED_COLOUR_AMBER;
out:
    if (why != NULL) {
        *why = reason;
    }
    return colour;
}

int lg_led_signal_step(struct lg_led_signal_state *st, int observed,
                       unsigned long long now_ms, unsigned long long dwell_ms)
{
    if (st == NULL) {
        return observed;
    }
    if (observed == LG_LED_COLOUR_UNKNOWN) {
        /* An absent fact goes dark at once and forgets the timing: a panel
         * that held a stale colour through a producer outage would be lying
         * for as long as the outage lasted. */
        st->colour = LG_LED_COLOUR_DARK;
        st->candidate = LG_LED_COLOUR_UNKNOWN;
        st->since_ms = 0;
        return st->colour;
    }
    if (observed == st->colour) {
        st->candidate = LG_LED_COLOUR_UNKNOWN;
        st->since_ms = 0;
        return st->colour;
    }
    if (observed > st->colour) {
        /* Improvement is shown at once: nobody doubts good news. Dark ranks
         * below every colour, so the panel also takes its *first* claim at
         * once - a boot with no service says red without waiting. */
        st->colour = observed;
        st->candidate = LG_LED_COLOUR_UNKNOWN;
        st->since_ms = 0;
        return st->colour;
    }
    /* A worse colour has to hold for dwell_ms before it is believed. */
    if (st->candidate != observed) {
        st->candidate = observed;
        st->since_ms = now_ms;
        return st->colour;
    }
    if (now_ms - st->since_ms >= dwell_ms) {
        st->colour = observed;
        st->candidate = LG_LED_COLOUR_UNKNOWN;
        st->since_ms = 0;
    }
    return st->colour;
}

/* The Reset key's unified picture (ADR-0043): red (`4G_RED` + `5G_RED`) means
 * RESET / fault / refusal, amber (`4G_AMBER` + `5G_AMBER`) alternates on
 * refused, and `WIFI` alone acknowledges a harmless short press. Returns how
 * many lamps the word lit, 0 when dark, and -1 when key.panel makes no claim
 * (idle, absent, or unknown word) so a fact nobody reads never blanks a panel. */
static int key_panel(const struct lg_led_input *in, unsigned char out[LG_LED_COUNT])
{
    int n;

    if (!in->have_key || strcmp(in->key, "idle") == 0) {
        return -1;
    }
    memset(out, 0, LG_LED_COUNT);
    if (strcmp(in->key, "armed") == 0 || strcmp(in->key, "stuck") == 0) {
        out[LG_LED_4G_RED] = 255;
        out[LG_LED_5G_RED] = 255;
        return 2;
    }
    if (strcmp(in->key, "ack") == 0) {
        /* a short press, acknowledged: wifi lamp only (distinct from WPS green) */
        out[LG_LED_WIFI] = 255;
        return 1;
    }
    if (strcmp(in->key, "refused") == 0) {
        /* red one pass, amber the next: the panel saying no */
        if (in->blink) {
            out[LG_LED_4G_RED] = 255;
            out[LG_LED_5G_RED] = 255;
        } else {
            out[LG_LED_4G_AMBER] = 255;
            out[LG_LED_5G_AMBER] = 255;
        }
        return 2;
    }
    if (strncmp(in->key, "hold:", 5) == 0) {
        /* slow-blink both red lamps once >= 1 s held; dark under a second */
        const char *p = in->key + 5;
        n = 0;
        if (*p < '0' || *p > '9') {
            return 0;
        }
        while (*p >= '0' && *p <= '9') {
            if (n < 1000) {
                n = n * 10 + (*p - '0');
            }
            p++;
        }
        if (n < 1 || !in->blink) {
            return 0;
        }
        out[LG_LED_4G_RED] = 255;
        out[LG_LED_5G_RED] = 255;
        return 2;
    }
    return -1;
}

int lg_led_key_owns_panel(const struct lg_led_input *in)
{
    unsigned char skip[LG_LED_COUNT];

    return key_panel(in, skip) >= 0;
}

/* The wifi lamp's one claim. Until 2026-12-01 this lamp was also the panel's
 * only beacon and blinked while health.overall was down, whatever row had
 * said it: a card pulled while the wire carried the traffic blinked "WiFi"
 * for four minutes on a box whose WiFi was fine - 25 s after the 4G/5G
 * columns had already gone red for the same card, and 7 s after they were
 * green again. A fault is read where it has a lamp of its own, and in the
 * plane's own record; the AP's lamp is the AP's. */
int lg_led_wifi_serving(const struct lg_led_input *in)
{
    if (in->have_wifi_ap) {
        if (strcmp(in->wifi_ap, "down") == 0) {
            return 0; /* the plane says a BSS is not serving */
        }
        if (strcmp(in->wifi_ap, "ok") == 0) {
            return 1; /* the plane says every BSS serves */
        }
    }
    return in->wifi_ap_up; /* no verdict: the netdev's own word */
}

/* The levels the facts ask for on their own, with no key on the panel. */
static int levels_normal(const struct lg_led_input *in, struct lg_led_signal_state *sig,
                         unsigned long long now_ms, unsigned long long dwell_ms,
                         unsigned char out[LG_LED_COUNT])
{
    int driven = 0;
    int shown = sig != NULL ? sig->colour : LG_LED_COLOUR_DARK;
    int colour;
    int base;
    int nr;

    memset(out, 0, LG_LED_COUNT);

    if (lg_led_wifi_serving(in)) {
        out[LG_LED_WIFI] = 255;
        driven++;
    }

    /* The WAN lamp is the wire's own claim, not a netdev's existence: the
     * arbiter names the winning egress in network.path and its first-hop
     * verdict in network.wire_probe. "split" still carries wire traffic, so
     * it lights; a cellular-only path leaves the lamp dark. An absent fact is
     * no claim, and a down probe is not a hope. */
    if (in->have_path && in->have_wire_probe &&
        (strcmp(in->path, "ethernet") == 0 || strcmp(in->path, "wire") == 0 ||
         strcmp(in->path, "split") == 0) &&
        strcmp(in->wire_probe, "up") == 0) {
        out[LG_LED_WAN] = 255;
        driven++;
    }

    {
        enum lg_led_reason why = LG_LED_REASON_NONE;
        int observed = lg_led_signal_observe(in, shown, &why);

        if (sig != NULL) {
            sig->observed = observed;
            sig->why = why;
        }
        if (why == LG_LED_REASON_SIM_NOT_READY) {
            /* A card that is out is not a sample to dwell on: the CPIN answer
             * is already the held fact, and waiting 15 s to redden a panel
             * with no data plane would be a lie in the other direction. */
            if (sig != NULL) {
                sig->colour = LG_LED_COLOUR_RED;
                sig->candidate = LG_LED_COLOUR_UNKNOWN;
                sig->since_ms = 0;
            }
            colour = LG_LED_COLOUR_RED;
        } else {
            colour = lg_led_signal_step(sig, observed, now_ms, dwell_ms);
        }
    }
    if (colour == LG_LED_COLOUR_UNKNOWN || colour == LG_LED_COLOUR_DARK) {
        return driven;
    }
    if (colour == LG_LED_COLOUR_RED) {
        /* No data plane. Which radio was carrying it is beside the point, so
         * both columns say it instead of guessing a technology from an AcT
         * that may be unknown. */
        out[LG_LED_4G_RED] = 255;
        out[LG_LED_5G_RED] = 255;
        return driven + 2;
    }
    nr = in->have_act && lg_led_act_is_nr(in->act);
    base = nr ? LG_LED_5G_GREEN : LG_LED_4G_GREEN;
    if (colour == LG_LED_COLOUR_GREEN) {
        out[base] = 255;
    } else {
        out[base + 1] = 255;
    }
    return driven + 1;
}

/* The levels the facts ask for, with the key laid over them when it holds
 * the panel. The signal columns keep stepping underneath either way, so the
 * panel returns to the truth it had timed when the key lets go. */
int lg_led_levels_ex(const struct lg_led_input *in, struct lg_led_signal_state *sig,
                     unsigned long long now_ms, unsigned long long dwell_ms,
                     unsigned char out[LG_LED_COUNT])
{
    unsigned char normal[LG_LED_COUNT];
    int driven = levels_normal(in, sig, now_ms, dwell_ms, normal);

    if (lg_led_key_owns_panel(in)) {
        return key_panel(in, out);
    }
    memcpy(out, normal, LG_LED_COUNT);
    return driven;
}

int lg_led_levels(const struct lg_led_input *in, unsigned char out[LG_LED_COUNT])
{
    return lg_led_levels_ex(in, NULL, 0, 0, out);
}
