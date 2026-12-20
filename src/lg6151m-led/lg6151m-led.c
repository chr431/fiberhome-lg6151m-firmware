/* lg6151m-led - the front panel as the health plane's first consumer (R2.4 LED).
 *
 * Every pass it reads the bus snapshot, computes absolute levels for the
 * eight panel channels (lg6151m-led_core owns the mapping), writes each brightness
 * and reads it back - the absolute rewrite is the V4 lesson that
 * an edge-triggered LED manager went five hours without one write, and the
 * read-back is the proof the GPIO took it. Facts: led.bound (channels the
 * kernel exported), led.errors (write/read-back disagreements this pass,
 * published only when the panel exists so absence reads unknown, not ok).
 *
 * It never judges: the plane owns the verdict, this daemon only displays it.
 */
#define _GNU_SOURCE
#include "lg6151m-led_core.h"
#include "lg_sink.h"
#include "lg_json.h"
#include "lg_util.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *const led_names[LG_LED_COUNT] = {
    "green:wifi", /* LG_LED_WIFI */
    "green:4g",   /* LG_LED_4G_GREEN */
    "amber:4g",   /* LG_LED_4G_AMBER */
    "red:4g",     /* LG_LED_4G_RED */
    "green:5g",   /* LG_LED_5G_GREEN */
    "amber:5g",   /* LG_LED_5G_AMBER */
    "red:5g",     /* LG_LED_5G_RED */
    "green:wan",  /* LG_LED_WAN */
};

#define STATE_READ_CAP (256 * 1024)

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--led-root DIR] [--state-dir DIR] [--state-socket PATH]\n"
            "          [--netdev NAME] [--interval-ms N] [--dwell-ms N] [--version]\n"
            "  Drives the front panel from the bus facts: absolute levels,\n"
            "  rewritten every pass, each one read back.\n",
            argv0);
}

struct led_ctx {
    const char *led_root;
    const char *state_dir;
    lg_sink_t sink;
    const char *netdev;
    unsigned long long interval_ms;
    unsigned long long dwell_ms;
    struct lg_led_signal_state sig;
    int bound[LG_LED_COUNT];
    int bound_count;
    unsigned long long mismatch_logged;
    int last_colour; /* the last colour logged (-2 before the first pass) */
    int last_wan;    /* the last WAN lamp state logged (-1 before the first pass) */
    int last_wifi;   /* the last wifi lamp state logged (-1 before the first pass) */
    int key_owns;    /* the Reset key had the panel on the last pass */
    char key_word[16]; /* the last word of the key's that was not a bar */
};

/* The bus snapshot as facts. Cached per pass (one read serves every input). */
static int snapshot_facts(const char *state_dir, struct lg_led_input *in,
                          char *body, struct lg_json **root_out)
{
    char path[512];
    char err[96];
    struct lg_json *root;
    const struct lg_json *facts;
    const char *v;

    if (lg_path_join(path, sizeof(path), state_dir, "state.json") != 0) {
        return -1;
    }
    if (lg_read_file(path, body, STATE_READ_CAP, NULL) != 0) {
        return -1;
    }
    root = lg_json_parse(body, err, sizeof(err));
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        return -1;
    }
    facts = lg_json_obj_get(root, "facts");
    if (facts == NULL || facts->type != LG_JSON_OBJ) {
        lg_json_free(root);
        return -1;
    }
    /* the caller owns the non-fact inputs (wifi_ap_up, blink): this
     * function fills only the fact slots of an already-zeroed input. */
    v = lg_json_str(lg_json_obj_get(facts, "health.overall"));
    if (v != NULL && v[0] != '\0') {
        in->have_health = 1;
        snprintf(in->health, sizeof(in->health), "%s", v);
    }
    /* The plane's verdict on the AP (wifi.ap: every BSS hostapd serves
     * answers state=ENABLED): the wifi lamp's claim. The fold above is read
     * for the signal change's log line only - it drives no lamp. */
    v = lg_json_str(lg_json_obj_get(facts, "health.check.wifi.ap"));
    if (v != NULL && v[0] != '\0') {
        in->have_wifi_ap = 1;
        snprintf(in->wifi_ap, sizeof(in->wifi_ap), "%s", v);
    }
    v = lg_json_str(lg_json_obj_get(facts, "modem.reg"));
    if (v != NULL && v[0] != '\0') {
        in->have_reg = 1;
        snprintf(in->reg, sizeof(in->reg), "%s", v);
    }
    /* The card's own answer. A stale bearer address survives a SIM pull, so
     * this is the fact that lets the panel say "no data plane" truthfully. */
    v = lg_json_str(lg_json_obj_get(facts, "modem.sim"));
    if (v != NULL && v[0] != '\0') {
        in->have_sim = 1;
        snprintf(in->sim, sizeof(in->sim), "%s", v);
    }
    v = lg_json_str(lg_json_obj_get(facts, "modem.rssi"));
    if (v != NULL && v[0] != '\0') {
        int val = 0;
        if (lg_parse_int_prefix(v, &val) == 0) {
            in->have_rssi = 1;
            in->rssi = val;
        }
    }
    v = lg_json_str(lg_json_obj_get(facts, "modem.act"));
    if (v != NULL && v[0] != '\0') {
        int val = 0;
        if (lg_parse_int_prefix(v, &val) == 0) {
            in->have_act = 1;
            in->act = val;
        }
    }
    /* The data plane's own answer, which is what red is allowed to mean. */
    v = lg_json_str(lg_json_obj_get(facts, "modem.data_if_up"));
    if (v != NULL && v[0] != '\0') {
        int val = 0;
        if (lg_parse_int_prefix(v, &val) == 0) {
            in->have_bearer = 1;
            in->bearer_up = val != 0;
        }
    }
    /* The WAN lamp's own two facts: which uplink won, and whether the wire's
     * first hop answered. Neither is inferred from a netdev. */
    v = lg_json_str(lg_json_obj_get(facts, "network.path"));
    if (v != NULL && v[0] != '\0') {
        in->have_path = 1;
        snprintf(in->path, sizeof(in->path), "%s", v);
    }
    v = lg_json_str(lg_json_obj_get(facts, "network.wire_probe"));
    if (v != NULL && v[0] != '\0') {
        in->have_wire_probe = 1;
        snprintf(in->wire_probe, sizeof(in->wire_probe), "%s", v);
    }
    /* The Reset key's word (ADR-0043): while a hand is on the key the panel
     * is the key's, and the signal columns step on underneath. */
    v = lg_json_str(lg_json_obj_get(facts, "key.panel"));
    if (v != NULL && v[0] != '\0') {
        in->have_key = 1;
        snprintf(in->key, sizeof(in->key), "%s", v);
    }
    *root_out = root;
    return 0;
}

/* IFF_UP (0x1) on the AP netdev, read from the kernel's own flags file: the
 * wifi indicator follows the data plane's existence, not hostapd's pid. */
static int netdev_up(const char *name)
{
    char path[512];
    char buf[32];
    unsigned long flags;

    if (snprintf(path, sizeof(path), "/sys/class/net/%s/flags", name) >= (int)sizeof(path)) {
        return 0;
    }
    if (lg_read_file(path, buf, sizeof(buf), NULL) != 0) {
        return 0;
    }
    flags = strtoul(buf, NULL, 16);
    return (flags & 0x1) != 0;
}

/* Write one absolute level and prove it stuck. Returns 0 = agreed, 1 = the
 * read-back disagreed, -1 = the channel does not exist. */
static int led_write_readback(const char *led_root, int idx, unsigned char level)
{
    char path[512];
    char text[32];
    char back[32];
    size_t len;

    if (snprintf(path, sizeof(path), "%s/%s/brightness", led_root, led_names[idx]) >=
        (int)sizeof(path)) {
        return -1;
    }
    len = (size_t)snprintf(text, sizeof(text), "%u\n", level);
    if (lg_write_file(path, text, len) != 0) {
        return -1;
    }
    if (lg_read_file(path, back, sizeof(back), NULL) != 0) {
        return 1;
    }
    {
        int readback = 0;
        if (lg_parse_int_prefix(back, &readback) != 0) {
            return 1;
        }
        if (level == 0) {
            return readback == 0 ? 0 : 1;
        }
        /* A gpio channel clamps 255 to its max_brightness of 1; any non-zero
         * read-back is the level we asked the panel to hold. */
        return readback != 0 ? 0 : 1;
    }
}

static const char *colour_name(int colour)
{
    switch (colour) {
    case -2:
        return "none"; /* before the first pass: no colour shown yet */
    case LG_LED_COLOUR_RED:
        return "red";
    case LG_LED_COLOUR_AMBER:
        return "amber";
    case LG_LED_COLOUR_GREEN:
        return "green";
    default:
        return "dark";
    }
}

static void publish(struct led_ctx *c, unsigned errors, int driven)
{
    char bound_text[16];
    char err_text[16];
    char driven_text[16];

    snprintf(bound_text, sizeof(bound_text), "%d", c->bound_count);
    snprintf(err_text, sizeof(err_text), "%llu", (unsigned long long)errors);
    snprintf(driven_text, sizeof(driven_text), "%d", driven);
    (void)lg_sink_state_push(&c->sink, "led.bound", bound_text, 400);
    (void)lg_sink_state_push(&c->sink, "led.driven", driven_text, 400);
    /* What the signal columns say, as a word: the panel's own verdict, so a
     * drill reads one fact instead of poking brightness files. */
    (void)lg_sink_state_push(&c->sink, "led.signal", colour_name(c->sig.colour), 400);
    /* ... and WHY, so a red panel can be attributed from the box. The
     * 2026-11-18 report could not be: the colour was on the bus with no
     * reason behind it and no transition in any log. */
    (void)lg_sink_state_push(&c->sink, "led.why", lg_led_reason_name(c->sig.why), 400);
    /* led.errors only exists when the panel does: with no channel bound the
     * honest value is "no fact", not a zero nobody measured. */
    if (c->bound_count > 0) {
        (void)lg_sink_state_push(&c->sink, "led.errors", err_text, 400);
    }
}

int main(int argc, char **argv)
{
    struct led_ctx c;
    const char *state_dir_arg = NULL;
    const char *state_socket_arg = NULL;
    const char *log_socket_arg = NULL;
    char state_dir_buf[256] = "";
    struct sigaction sa;
    char *body;
    unsigned long long last_pass = 0;
    int blink = 0;

    memset(&c, 0, sizeof(c));
    c.led_root = "/sys/class/leds";
    c.netdev = "ap-mld0";
    c.interval_ms = 2000;
    /* A worse colour must hold this long before the panel believes it: the
     * facts refresh every 5 s, so 15 s is three samples (ADR-0018's dwell
     * idea, applied to the panel). */
    c.dwell_ms = 15000;
    /* Nothing shown yet: -2 is not a colour, so the first real verdict logs. */
    c.last_colour = -2;
    c.last_wan = -1;
    c.last_wifi = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--led-root") == 0 && i + 1 < argc) {
            c.led_root = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            state_dir_arg = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            state_socket_arg = argv[++i];
        } else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc) {
            log_socket_arg = argv[++i];
        } else if (strcmp(argv[i], "--netdev") == 0 && i + 1 < argc) {
            c.netdev = argv[++i];
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &c.interval_ms) != 0 || c.interval_ms < 200 ||
                c.interval_ms > 60000) {
                fprintf(stderr, "lg6151m-led: invalid --interval-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--dwell-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &c.dwell_ms) != 0 || c.dwell_ms > 600000) {
                fprintf(stderr, "lg6151m-led: invalid --dwell-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("lg6151m-led 0.4.0 (front panel)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "lg6151m-led: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (lg_sink_resolve(state_dir_buf, sizeof(state_dir_buf), state_dir_arg, NULL,
                        "LG_RUN_DIR", NULL, LG_PATH_RUN_DIR) == 0) {
        c.state_dir = state_dir_buf;
    }
    if (lg_sink_init(&c.sink, state_socket_arg, log_socket_arg, c.state_dir, "lg6151m-led") != 0) {
        fprintf(stderr, "lg6151m-led: missing run directory (--state-dir or LG_RUN_DIR)\n");
        return 2;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    body = malloc(STATE_READ_CAP);
    if (body == NULL) {
        fprintf(stderr, "lg6151m-led: out of memory\n");
        return 1;
    }
    printf("lg6151m-led: root=%s interval=%llums dwell=%llums netdev=%s\n", c.led_root,
           c.interval_ms, c.dwell_ms, c.netdev);
    fflush(stdout);

    while (!stop_requested) {
        unsigned long long now = lg_mono_ms();
        struct lg_led_input in;
        struct lg_json *root = NULL;
        unsigned char levels[LG_LED_COUNT];
        unsigned errors = 0;
        int driven;

        if (last_pass != 0 && now - last_pass < c.interval_ms) {
            struct timespec req = {0, 50 * 1000 * 1000};
            nanosleep(&req, NULL);
            continue;
        }
        last_pass = now;
        blink = !blink;

        /* Which channels exist is re-checked each pass: a driver rebind must
         * be picked up without a restart, and a missing panel is a fact. */
        c.bound_count = 0;
        for (int i = 0; i < LG_LED_COUNT; i++) {
            char path[512];
            snprintf(path, sizeof(path), "%s/%s/brightness", c.led_root, led_names[i]);
            c.bound[i] = access(path, W_OK) == 0;
            if (c.bound[i]) {
                c.bound_count++;
            }
        }
        memset(&in, 0, sizeof(in));
        if (snapshot_facts(c.state_dir, &in, body, &root) != 0) {
            /* No bus yet: drive the wifi channel from the netdev alone, dark
             * elsewhere. The panel must not wait for the bus to show life. */
        }
        lg_json_free(root);
        /* measured after the snapshot so a producer cannot wipe them */
        in.wifi_ap_up = netdev_up(c.netdev);
        in.blink = blink;

        driven = lg_led_levels_ex(&in, &c.sig, now, c.dwell_ms, levels);
        for (int i = 0; i < LG_LED_COUNT; i++) {
            int r;
            if (!c.bound[i]) {
                continue;
            }
            r = led_write_readback(c.led_root, i, levels[i]);
            if (r == 1) {
                errors++;
            }
        }
        if (errors > 0 && c.mismatch_logged != errors) {
            char msg[96];
            snprintf(msg, sizeof(msg), "led readback mismatch errors=%u bound=%d",
                     errors, c.bound_count);
            (void)lg_sink_log(&c.sink, "warn", msg, 400);
        }
        c.mismatch_logged = errors;
        /* One line per colour change, naming every input that decided it. A
         * verdict that changes without a record is a verdict nobody can
         * audit, which is exactly how the false red of 2026-11-18 survived
         * the night with no trace. */
        if (c.sig.colour != c.last_colour) {
            char msg[300];

            snprintf(msg, sizeof(msg),
                     "signal %s->%s reason=%s reg=%s sim=%s data_if_up=%s rssi=%d "
                     "act=%d path=%s wire=%s health=%s",
                     colour_name(c.last_colour), colour_name(c.sig.colour),
                     lg_led_reason_name(c.sig.why), in.have_reg ? in.reg : "?",
                     in.have_sim ? in.sim : "?",
                     !in.have_bearer ? "?" : (in.bearer_up ? "1" : "0"),
                     in.have_rssi ? in.rssi : -1, in.have_act ? in.act : -1,
                     in.have_path ? in.path : "?",
                     in.have_wire_probe ? in.wire_probe : "?",
                     in.have_health ? in.health : "?");
            (void)lg_sink_log(&c.sink, "info", msg, 400);
            c.last_colour = c.sig.colour;
        }
        /* The Reset key taking the panel is a line too (ADR-0043). The bar
         * growing is not, or a ten-second hold would be ten lines. */
        {
            int owns = lg_led_key_owns_panel(&in);
            const char *word = in.have_key ? in.key : "idle";
            int said = strncmp(word, "hold:", 5) == 0;

            if (owns != c.key_owns || (owns && !said && strcmp(word, c.key_word) != 0)) {
                char msg[96];

                snprintf(msg, sizeof(msg), "panel %s the reset key (%s)",
                         owns ? "goes to" : "returns from", owns ? word : c.key_word);
                (void)lg_sink_log(&c.sink, "info", msg, 400);
                c.key_owns = owns;
                snprintf(c.key_word, sizeof(c.key_word), "%s", owns && !said ? word : "hold");
            }
        }
        /* The WAN lamp changes on a different clock from the signal column
         * (a failover does not move the radio), so it gets its own line. */
        if (c.bound[LG_LED_WAN]) {
            int wan_on = levels[LG_LED_WAN] != 0;
            if (wan_on != c.last_wan) {
                char msg[180];
                snprintf(msg, sizeof(msg), "wan %s->%s path=%s probe=%s",
                         c.last_wan < 0 ? "unknown" : (c.last_wan ? "on" : "off"),
                         wan_on ? "on" : "off",
                         in.have_path ? in.path : "?",
                         in.have_wire_probe ? in.wire_probe : "?");
                (void)lg_sink_log(&c.sink, "info", msg, 400);
                c.last_wan = wan_on;
            }
        }
        /* The wifi lamp says whether the AP serves, and a change is a line
         * too: the verdict, the netdev, and the fold beside it. Until
         * 2026-12-01 the lamp's blink left no line anywhere in this daemon,
         * and only the plane's incident said what it was. */
        if (c.bound[LG_LED_WIFI]) {
            int serving = lg_led_wifi_serving(&in);

            if (serving != c.last_wifi) {
                char msg[180];

                snprintf(msg, sizeof(msg), "wifi %s->%s wifi.ap=%s %s=%s health=%s",
                         c.last_wifi < 0 ? "unknown" : (c.last_wifi ? "on" : "off"),
                         serving ? "on" : "off",
                         in.have_wifi_ap ? in.wifi_ap : "?", c.netdev,
                         in.wifi_ap_up ? "up" : "down",
                         in.have_health ? in.health : "?");
                (void)lg_sink_log(&c.sink, "info", msg, 400);
                c.last_wifi = serving;
            }
        }
        publish(&c, errors, driven);
    }
    /* Leave the panel dark on the way out: a stopped manager must not leave
     * a stale claim lit (V4 lesson one, the other edge of it). */
    for (int i = 0; i < LG_LED_COUNT; i++) {
        if (c.bound[i]) {
            (void)led_write_readback(c.led_root, i, 0);
        }
    }
    free(body);
    return 0;
}
