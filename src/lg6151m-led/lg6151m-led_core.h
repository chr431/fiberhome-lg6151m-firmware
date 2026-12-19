/* lg6151m-led_core - the LED policy as pure functions.
 *
 * The front panel has five lamps. The DT node gpio_leds carries eleven
 * channels: the four stock 5g_evb_* ones (only voice is on this case: the
 * WAN lamp) and seven physically verified lg6851f: ones. lg6151m-led drives the
 * eight behind four lamps - wifi, a tri-colour 4G lamp, a tri-colour 5G lamp
 * and the WAN lamp - from the bus facts, and rewrites the absolute level
 * every pass (V4 lesson: an edge-triggered write lies, CLM-LED-WRITE). The
 * host tests hold the mapping; the daemon only owns files and the clock.
 *
 * The signal columns state one thing: **is the data plane there, and how good
 * is it**. Red is the data plane's verdict (no usable SIM, no registration, or
 * no bearer address), never a guess about the radio - 2026-11-17, after the
 * panel showed red on a box that was passing traffic. An unknown reading is
 * dark, not red: "an indicator reflects the data plane, not a hope".
 */
#ifndef LG_LED_CORE_H
#define LG_LED_CORE_H

#include <stddef.h>

#define LG_LED_COUNT 8

/* Physical LED channels; order matches led_names[] in lg6151m-led.c.
 * Note: the board DT labels on the 5G lamp are historical ("lg6851f:5g-bad"
 * is physically orange/amber, "lg6851f:5g-fair" is physically red; see
 * V4 FINDINGS "5G 三色 475 绿/473 橙/474 红"). Userspace always uses the true
 * physical colour names below; the raw sysfs node names stay isolated in the
 * LG_LED_SYSFS_* macros and lg6151m-led.c:led_names[]. */
enum lg_led_channel {
    LG_LED_WIFI = 0,
    LG_LED_4G_GREEN,
    LG_LED_4G_AMBER,
    LG_LED_4G_RED,
    LG_LED_5G_GREEN,
    LG_LED_5G_AMBER,
    LG_LED_5G_RED,
    LG_LED_WAN
};

#define LG_LED_SYSFS_WIFI     "lg6851f:wifi"
#define LG_LED_SYSFS_4G_GREEN "lg6851f:4g-good"
#define LG_LED_SYSFS_4G_AMBER "lg6851f:4g-fair"
#define LG_LED_SYSFS_4G_RED   "lg6851f:4g-bad"
#define LG_LED_SYSFS_5G_GREEN "lg6851f:5g-good"
#define LG_LED_SYSFS_5G_AMBER "lg6851f:5g-bad"   /* historical DT label for 5G orange */
#define LG_LED_SYSFS_5G_RED   "lg6851f:5g-fair"  /* historical DT label for 5G red */
#define LG_LED_SYSFS_WAN      "5g_evb_voice"

/* What a pass wants the signal columns to say. UNKNOWN is not a colour: it
 * means no fact supports any claim, and the columns stay dark. */
enum lg_led_colour {
    LG_LED_COLOUR_UNKNOWN = -1,
    LG_LED_COLOUR_DARK = 0,
    LG_LED_COLOUR_RED = 1,
    LG_LED_COLOUR_AMBER = 2,
    LG_LED_COLOUR_GREEN = 3
};

/* One pass of inputs, all optional: an absent fact must leave its column
 * dark rather than guessed. rssi is the CSQ 0..31 scale modem.rssi carries
 * (99 is the modem's "not known", and it arrives here as an out-of-range
 * number). act is the COPS AcT (-1 unknown); act >= 11 is NR (TS 27.007: 11
 * NR, 12 NG-RAN). bearer_up is modem.data_if_up: the data interface holds an
 * address. blink toggles once a pass; the Reset key's `hold:<n>` and
 * `refused` words read it. */
struct lg_led_input {
    int have_health;
    char health[16];      /* health.overall: ok|degraded|down|unknown - logged with a
                           * signal change; it drives no lamp */
    int have_reg;
    char reg[16];         /* modem.reg: home|roaming|none|searching|denied|unknown */
    int have_sim;
    char sim[16];         /* modem.sim: ready|absent|locked|unknown */
    int have_rssi;
    int rssi;             /* 0..31, -1 unreadable (99 and >31 are not a read) */
    int have_act;
    int act;              /* COPS AcT, -1 unknown */
    int have_bearer;
    int bearer_up;        /* 1 when the bearer interface holds an address */
    int have_path;
    char path[16];        /* network.path: ethernet|split|cellular */
    int have_wire_probe;
    char wire_probe[16];  /* network.wire_probe: up|down|unknown */
    int have_wifi_ap;     /* health.check.wifi.ap: the plane's verdict on the AP */
    char wifi_ap[16];     /* ok | down | unknown (any other word is no verdict) */
    int wifi_ap_up;       /* the AP netdev exists and is IFF_UP */
    int blink;            /* 0/1, toggled once a pass; only the key's `refused` word reads it */
    int have_key;         /* key.panel: the Reset key has the panel */
    char key[16];         /* hold:<n> | armed | stuck | ack | refused (idle is no claim) */
};

/* Is the AP serving? All the wifi lamp says (the Lead's decision, 2026-12-01):
 * a box whose uplink is down still serves its WiFi clients, and the lamp is
 * theirs - the fold health.overall drives no lamp. The plane's verdict is the
 * claim (wifi.ap: every BSS hostapd serves answers state=ENABLED), because a
 * netdev that is up says nothing about beacons. Where the plane is silent -
 * no verdict yet, or the prober has not answered - the netdev's IFF_UP
 * stands in. */
int lg_led_wifi_serving(const struct lg_led_input *in);

/* Does key.panel take the panel away from the signal columns? While a hand
 * is on the Reset key the panel is the key's (ADR-0043): slow-blinking red
 * (`4G_RED` + `5G_RED`) while held, steady red when armed or stuck, alternating
 * red/amber on refused, and `WIFI` alone on a short press (`ack`). */
int lg_led_key_owns_panel(const struct lg_led_input *in);

/* Why the columns say what they say, published as led.why. A colour without a
 * reason is a verdict nobody can audit: the 2026-11-18 report ("red while the
 * network was fine") could not be attributed from the box, because the panel
 * named no input and logged no transition. */
enum lg_led_reason {
    LG_LED_REASON_NONE = 0,       /* no claim this pass (dark) */
    LG_LED_REASON_NO_FACT,        /* neither a bearer nor a registration fact */
    LG_LED_REASON_SIM_NOT_READY,  /* the SIM is absent or locked: no data plane */
    LG_LED_REASON_NO_BEARER,      /* the data interface holds no address */
    LG_LED_REASON_NOT_REGISTERED, /* not registered, and no bearer claim either */
    LG_LED_REASON_REG_CONFLICT,   /* COPS says none while the bearer is up */
    LG_LED_REASON_NO_RSSI,        /* online, but no usable CSQ reading */
    LG_LED_REASON_QUALITY,        /* the columns carry the reading's quality */
    LG_LED_REASON_HYSTERESIS      /* quality kept green by the 17/20 edge */
};
const char *lg_led_reason_name(enum lg_led_reason why);

/* The dwell state carried between passes. A better colour lands at once; a
 * worse one has to hold for dwell_ms, so one bad sample is not a verdict. */
struct lg_led_signal_state {
    int colour;                    /* shown now (enum lg_led_colour) */
    int candidate;                 /* worse colour being timed */
    unsigned long long since_ms;   /* when candidate was first seen */
    int observed;                  /* the last pass's pre-dwell verdict */
    enum lg_led_reason why;        /* why that verdict said what it said */
};

/* Absolute levels for one pass. 255 means on (a gpio channel clamps to its
 * max_brightness of 1), 0 means off. When sig is not NULL the signal columns
 * go through the dwell state (one-shot: sig == NULL means "no dwell, show what
 * the facts say now"). The WAN lamp follows network.path + network.wire_probe:
 * lit only when the wire is the winning egress and its first hop answers.
 * Returns the number of channels driven by a real fact - a column that stayed
 * dark because nothing is known does not count. */
int lg_led_levels_ex(const struct lg_led_input *in, struct lg_led_signal_state *sig,
                     unsigned long long now_ms, unsigned long long dwell_ms,
                     unsigned char out[LG_LED_COUNT]);

/* The same pass without dwell state (a fresh panel: every fact is new). */
int lg_led_levels(const struct lg_led_input *in, unsigned char out[LG_LED_COUNT]);

/* Signal quality on the CSQ scale: 0 bad .. 3 good; -1 when the number is not
 * a reading (negative, or above 31 - 99 means "not known", never "no signal"). */
int lg_led_signal_quality(int rssi);

/* What the facts say this pass, before the dwell. `shown` biases the
 * green->amber edge (hysteresis): a green column does not drop until the
 * reading is three CSQ steps below the 20 that promoted it. Returns
 * enum lg_led_colour, UNKNOWN included; *why (optional) names the input that
 * decided it.
 *
 * Red is the data plane's verdict and only that: a SIM that is absent or
 * locked, or a bearer claim of "no address". Registration alone cannot redden
 * the panel - COPS answers "+COPS: 0,2" for seconds while a cell is
 * re-selected and on 2026-11-18 that painted red on a box that was passing
 * traffic (docs/investigations/health-verdict-flap.md). A registration fact
 * with no bearer claim at all is the weaker case and still reds: nothing says
 * the box has a data plane. SIM absence is a hard fact and outranks a stale
 * bearer: pulling the card leaves the old wwan0 address behind, so
 * data_if_up can still say 1 while there is no data plane (2026-11-23). */
int lg_led_signal_observe(const struct lg_led_input *in, int shown, enum lg_led_reason *why);

/* One dwell step. Returns the colour to show now and updates *st. */
int lg_led_signal_step(struct lg_led_signal_state *st, int observed,
                       unsigned long long now_ms, unsigned long long dwell_ms);

/* 1 when the AcT belongs to the 5G column, 0 to the 4G one. */
int lg_led_act_is_nr(int act);

#endif
