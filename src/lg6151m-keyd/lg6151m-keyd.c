/* lg6151m-keyd - reads the Reset key and asks for the image's defaults (ADR-0043).
 *
 * The board's key is an input event: the DT gives it KEY_RESTART, gpio-keys
 * reports it, and this daemon is the one place that decides what a press
 * means (key_core owns the rule). One shape is destructive - held for the
 * whole threshold - and it ends with a reset request: a marker, and a soft
 * reboot into the defaults. Every other shape only acknowledges itself, so
 * the key can be tried without a consequence.
 *
 * A key that is already down when this daemon starts is not a press: it is
 * ignored until it is seen up, and published as key.stuck, because nothing
 * can tell a hand on the key from a pad wired to ground.
 *
 * Facts: key.stuck (1 while a key that was down at the start is still down),
 * key.presses (short presses acknowledged since the start) and key.panel
 * (what lg6151m-led shows: idle, hold:<seconds>, armed, stuck, ack, refused).
 *
 * The POWER key (ADR-0044) rides in the same daemon, because this is the one
 * place that decides what a press means: KEY_POWER from the MT6361 PMIC
 * driver, the same gesture rule, and a hold of --power-hold-ms (4 s) ends in
 * `poweroff` - init's orderly stop, and then the PMIC removes power. Its
 * threshold has a ceiling that is not this daemon's: the PMIC cuts power by
 * itself 8.2-8.5 s after the press began (measured 2026-11-27), so the clean
 * shut-down must be finished well before that. Fact: power.state (idle,
 * hold:<n>, off, stuck). The key is optional: on a kernel without its driver
 * the Reset key works exactly as before.
 */
#define _GNU_SOURCE
#include "key_core.h"
#include "../lg6151m-led/lg6151m-led_core.h"
#include "lg_sink.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#define KEY_BITS ((KEY_MAX / 8) + 1)
#define EVENT_DEVICES 32
#define LOG_EVERY_MS 5000
/* lg6151m-led rewrites the panel every 2 s, so the "armed" picture needs one whole
 * pass on the screen before the box goes away. */
#define ARMED_MS 2200
/* The PMIC cuts power 8.2 s after the POWER press began: no threshold may sit
 * at or beyond that (measured 2026-11-27, _local/evidence/2026-11-27-power-key). */
#define POWER_HOLD_MAX_MS 8000
/* How often the POWER key is looked for while its driver is still loading. */
#define POWER_RETRY_MS 1000
#ifndef KEY_POWER
#define KEY_POWER 116
#endif
#ifndef KEY_WPS_BUTTON
#define KEY_WPS_BUTTON 0x211
#endif

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--event PATH] [--state-dir DIR] [--state-socket PATH] [--log-socket PATH]\n"
            "          [--reset-tool PATH] [--hold-ms N] [--ack-ms N] [--refused-ms N]\n"
            "          [--power-event PATH] [--no-power] [--power-tool PATH] [--power-hold-ms N]\n"
            "          [--power-wait-ms N]\n"
            "          [--down-at-start] [--no-reboot] [--no-poweroff] [--version]\n"
            "  Reads the Reset key (KEY_RESTART) and runs the reset tool for the defaults\n"
            "  after a hold of --hold-ms; reads the POWER key (KEY_POWER) and runs the\n"
            "  power tool after a hold of --power-hold-ms. A key down at the start is\n"
            "  ignored.\n",
            argv0);
}

struct cfg {
    const char *event;       /* NULL: the first device that carries KEY_RESTART */
    const char *state_dir;
    const char *state_socket;
    const char *log_socket;
    const char *reset_tool;
    lg_sink_t sink;
    unsigned long long hold_ms;
    unsigned long long min_press_ms;
    unsigned long long ack_ms;
    unsigned long long refused_ms;
    unsigned long long power_hold_ms;
    unsigned long long power_wait_ms;   /* how long to wait for the key's driver */
    const char *power_event;    /* NULL: the first device that carries KEY_POWER */
    const char *power_tool;
    int down_at_start;       /* the venue's word about a key it cannot ask */
    int no_reboot;
    int no_power;            /* do not read the POWER key */
    int no_poweroff;         /* the shut-down is the operator's */
};

static void say(struct cfg *c, const char *level, const char *msg)
{
    printf("lg6151m-keyd: %s\n", msg);
    fflush(stdout);
    (void)lg_sink_log(&c->sink, level, msg, 400);
}

/* One bit out of the key state or the key capability set; -1 when the device
 * cannot be asked (the venue's event source is not an input device). */
static int key_bit(int fd, unsigned long request, int code)
{
    unsigned char bits[KEY_BITS];

    memset(bits, 0, sizeof(bits));
    if (ioctl(fd, request, bits) < 0) {
        return -1;
    }
    return (bits[code / 8] >> (code % 8)) & 1;
}

static int open_event(struct cfg *c, const char *path, char *name, size_t namesz,
                      int *down_at_start, char *err, size_t errsz, int code)
{
    int fd;
    int down;

    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errsz, "open %s: %s", path, strerror(errno));
        return -1;
    }
    memset(name, 0, namesz);
    if (ioctl(fd, EVIOCGNAME(namesz - 1), name) < 0) {
        snprintf(name, namesz, "?");
    }
    down = key_bit(fd, EVIOCGKEY(sizeof(unsigned char[KEY_BITS])), code);
    *down_at_start = down > 0 || (down < 0 && c->down_at_start);
    return fd;
}

/* The device that carries a key, by capability and not by number: event0 is
 * event0 only until another input device probes first. A path given on the
 * command line is taken as it is (the venue's pipe is not an input device). */
static int find_event_for(struct cfg *c, const char *given, char *path, size_t pathsz, char *name,
                          size_t namesz, int *down_at_start, char *err, size_t errsz, int code)
{
    char candidate[64];
    int fd;

    if (given != NULL) {
        snprintf(path, pathsz, "%s", given);
        return open_event(c, path, name, namesz, down_at_start, err, errsz, code);
    }
    for (int i = 0; i < EVENT_DEVICES; i++) {
        snprintf(candidate, sizeof(candidate), "/dev/input/event%d", i);
        fd = open_event(c, candidate, name, namesz, down_at_start, err, errsz, code);
        if (fd < 0) {
            continue;
        }
        if (key_bit(fd, EVIOCGBIT(EV_KEY, KEY_BITS), code) == 1) {
            snprintf(path, pathsz, "%s", candidate);
            return fd;
        }
        close(fd);
    }
    snprintf(err, errsz, "no input device under /dev/input carries KEY_%s",
             code == LG_KEY_RESTART ? "RESTART" : "POWER");
    return -1;
}

static int find_event(struct cfg *c, char *path, size_t pathsz, char *name, size_t namesz,
                      int *down_at_start, char *err, size_t errsz)
{
    return find_event_for(c, c->event, path, pathsz, name, namesz, down_at_start, err, errsz,
                          LG_KEY_RESTART);
}

static void boot_led_set(const char *channel, int on)
{
    char path[128];
    int fd;
    ssize_t n;

    if (snprintf(path, sizeof(path), "/sys/class/leds/%s/brightness", channel) >=
        (int)sizeof(path)) {
        return;
    }
    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    n = write(fd, on ? "1" : "0", 1);
    (void)n;
    close(fd);
}

/* Early boot-time physical key probe (ADR-0050 P1): returns 1 only when the
 * key is already pressed at invocation and stays continuously held for hold_ms.
 * Costs 0 ms and touches no LEDs on a normal boot when no key is pressed.
 * While held, slow-blinks the corresponding front-panel pair (500 ms cadence):
 * red (5g-fair + 4g-bad) for RESET, green (5g-good + 4g-good) for WPS. */
static int boot_check_key(int code, unsigned long long hold_ms)
{
#ifdef LG_SINK_V6
    static const char *const panel_chs[] = {
        "green:5g", "amber:5g", "red:5g",
        "green:4g", "amber:4g", "red:4g",
        "green:wifi", "green:wan"
    };
    const char *c0 = (code == KEY_WPS_BUTTON) ? "green:5g" : "red:5g";
    const char *c1 = (code == KEY_WPS_BUTTON) ? "green:4g" : "red:4g";
#else
    static const char *const panel_chs[] = {
        LG_LED_SYSFS_5G_GREEN, LG_LED_SYSFS_5G_AMBER, LG_LED_SYSFS_5G_RED,
        LG_LED_SYSFS_4G_GREEN, LG_LED_SYSFS_4G_AMBER, LG_LED_SYSFS_4G_RED,
        LG_LED_SYSFS_WIFI
    };
    const char *c0 = (code == KEY_WPS_BUTTON) ? LG_LED_SYSFS_5G_GREEN : LG_LED_SYSFS_5G_RED;
    const char *c1 = (code == KEY_WPS_BUTTON) ? LG_LED_SYSFS_4G_GREEN : LG_LED_SYSFS_4G_RED;
#endif
    char candidate[64];
    int fd = -1;
    unsigned long long start_ms;
    int prev_on = -1;

    for (int i = 0; i < EVENT_DEVICES; i++) {
        int cand;
        snprintf(candidate, sizeof(candidate), "/dev/input/event%d", i);
        cand = open(candidate, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (cand < 0) {
            continue;
        }
        if (key_bit(cand, EVIOCGBIT(EV_KEY, KEY_BITS), code) == 1) {
            fd = cand;
            break;
        }
        close(cand);
    }
    if (fd < 0) {
        return 0;
    }
    if (key_bit(fd, EVIOCGKEY(sizeof(unsigned char[KEY_BITS])), code) != 1) {
        close(fd);
        return 0;
    }
    for (size_t i = 0; i < sizeof(panel_chs) / sizeof(panel_chs[0]); i++) {
        boot_led_set(panel_chs[i], 0);
    }
    start_ms = lg_mono_ms();
    while (1) {
        unsigned long long elapsed = lg_mono_ms() - start_ms;
        int on;

        if (elapsed >= hold_ms) {
            break;
        }
        on = ((elapsed / 500ULL) % 2ULL) == 0;
        if (on != prev_on) {
            boot_led_set(c0, on);
            boot_led_set(c1, on);
            prev_on = on;
        }
        usleep(100000);
        if (key_bit(fd, EVIOCGKEY(sizeof(unsigned char[KEY_BITS])), code) != 1) {
            boot_led_set(c0, 0);
            boot_led_set(c1, 0);
            close(fd);
            return 0;
        }
    }
    boot_led_set(c0, 0);
    boot_led_set(c1, 0);
    close(fd);
    return 1;
}

struct published {
    const lg_sink_t *sink;
    char stuck[24];   /* "0" or "1"; the same width as every fact's text */
    char presses[24];
    char panel[24];
    char power[24];
};

static int publish(struct published *p, int stuck, unsigned long long presses,
                   const char *panel, const char *power)
{
    char stuck_text[16];
    char presses_text[24];
    const char *keys[4];
    const char *vals[4];
    size_t n = 0;
    int upd_power = 0, upd_stuck = 0, upd_presses = 0, upd_panel = 0;

    if (power != NULL && strcmp(power, p->power) != 0) {
        keys[n] = "power.state";
        vals[n++] = power;
        upd_power = 1;
    }
    snprintf(stuck_text, sizeof(stuck_text), "%d", stuck);
    if (strcmp(stuck_text, p->stuck) != 0) {
        keys[n] = "key.stuck";
        vals[n++] = stuck_text;
        upd_stuck = 1;
    }
    snprintf(presses_text, sizeof(presses_text), "%llu", presses);
    if (strcmp(presses_text, p->presses) != 0) {
        keys[n] = "key.presses";
        vals[n++] = presses_text;
        upd_presses = 1;
    }
    if (strcmp(panel, p->panel) != 0) {
        keys[n] = "key.panel";
        vals[n++] = panel;
        upd_panel = 1;
    }
    if (n == 0) {
        return 0;
    }
    if (lg_sink_state_push_many(p->sink, keys, vals, n, 400) != 0) {
        return 1;
    }
    if (upd_power) {
        snprintf(p->power, sizeof(p->power), "%s", power);
    }
    if (upd_stuck) {
        snprintf(p->stuck, sizeof(p->stuck), "%s", stuck_text);
    }
    if (upd_presses) {
        snprintf(p->presses, sizeof(p->presses), "%s", presses_text);
    }
    if (upd_panel) {
        snprintf(p->panel, sizeof(p->panel), "%s", panel);
    }
    return 0;
}

static void pause_ms(unsigned long long ms)
{
    struct timespec req = { (time_t)(ms / 1000), (long)((ms % 1000) * 1000000) };

    nanosleep(&req, NULL);
}

/* Ask for the reset. 0 when the marker is staged, -1 when the tool refused
 * or could not be run; `why` gets its last words either way. */
static int ask_for_reset(struct cfg *c, char *why, size_t whysz)
{
    const char *argv[6];
    char out[512];
    int exit_code = -1;

    if (c->reset_tool == NULL || c->reset_tool[0] == '\0') {
        snprintf(why, whysz, "reset tool not configured");
        return -1;
    }
    argv[0] = c->reset_tool;
    argv[1] = "request";
    argv[2] = "--yes";
    argv[3] = "--by";
    argv[4] = "key";
    argv[5] = NULL;
    out[0] = '\0';
    if (lg_spawn_capture_err(argv, out, sizeof(out), &exit_code) != 0) {
        snprintf(why, whysz, "%s could not be run", c->reset_tool);
        return -1;
    }
    /* the tool's own first line: "update job is pending" is the difference
     * between a box that needs a commit and one that needs a key */
    snprintf(why, whysz, "%s", out);
    return exit_code == 0 ? 0 : -1;
}

/* The shut-down: the system's own poweroff (BusyBox init's orderly stop - a
 * TERM to every process, the shutdown actions - and then the PMIC removes
 * power). 0 when the tool did its part, -1 when it could not be run. */
static int ask_for_poweroff(struct cfg *c, char *why, size_t whysz)
{
    const char *argv[2];
    char out[512];
    int exit_code = -1;

    argv[0] = c->power_tool;
    argv[1] = NULL;
    out[0] = '\0';
    if (lg_spawn_capture_err(argv, out, sizeof(out), &exit_code) != 0) {
        snprintf(why, whysz, "%s could not be run", c->power_tool);
        return -1;
    }
    snprintf(why, whysz, "%s", out);
    return exit_code == 0 ? 0 : -1;
}

/* The POWER key's word, the fact power.state:
 *   idle        up, and nothing is being timed
 *   hold:<n>    held, n seconds so far
 *   off         the threshold was reached and the shut-down was asked for
 *   stuck       down when the reader started: ignored until released */
static void power_text(const struct lg_key *key, unsigned long long now_ms, int off,
                       char *out, size_t outsz)
{
    if (off) {
        snprintf(out, outsz, "off");
    } else if (lg_key_is_ignored(key)) {
        snprintf(out, outsz, "stuck");
    } else if (lg_key_is_down(key)) {
        snprintf(out, outsz, "hold:%llu", lg_key_held_ms(key, now_ms) / 1000);
    } else {
        snprintf(out, outsz, "idle");
    }
}

int main(int argc, char **argv)
{
    struct cfg c;
    struct lg_key_cfg kcfg;
    struct lg_key key;
    struct published pub;
    struct sigaction sa;
    char path[128];
    char name[128];
    char err[192];
    char panel[24];
    char msg[640];
    char why[512];
    unsigned long long presses = 0;
    unsigned long long ack_until_ms = 0;
    unsigned long long refused_until_ms = 0;
    unsigned long long last_ack_log = 0;
    unsigned long long held;
    int down_at_start = 0;
    int fd;
    int flags;
    /* the POWER key: absent on a kernel without its driver */
    struct lg_key_cfg pkcfg;
    struct lg_key pkey;
    char ppath[128];
    char pname[128];
    char power[24];
    unsigned long long p_last_ack_log = 0;
    int p_down_at_start = 0;
    int pfd = -1;
    int power_off = 0;
    int power_retry = 0;
    unsigned long long power_next_ms = 0;
    unsigned long long power_deadline_ms = 0;

    memset(&c, 0, sizeof(c));
    c.reset_tool = lg_sink_default_path(LG_PATH_RESET_TOOL);
    c.power_tool = "/bin/poweroff";
    c.hold_ms = 10000;
    c.min_press_ms = 50;
    c.ack_ms = 2500;
    c.refused_ms = 6000;
    c.power_hold_ms = 4000;
    c.power_wait_ms = 30000;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--event") == 0 && i + 1 < argc) {
            c.event = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            c.state_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            c.state_socket = argv[++i];
        } else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc) {
            c.log_socket = argv[++i];
        } else if (strcmp(argv[i], "--reset-tool") == 0 && i + 1 < argc) {
            c.reset_tool = argv[++i];
        } else if (strcmp(argv[i], "--hold-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &c.hold_ms) != 0 || c.hold_ms < 200 || c.hold_ms > 600000) {
                fprintf(stderr, "lg6151m-keyd: invalid --hold-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--power-wait-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &c.power_wait_ms) != 0 || c.power_wait_ms > 600000) {
                fprintf(stderr, "lg6151m-keyd: invalid --power-wait-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--ack-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &c.ack_ms) != 0 || c.ack_ms < 100 || c.ack_ms > 60000) {
                fprintf(stderr, "lg6151m-keyd: invalid --ack-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--refused-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &c.refused_ms) != 0 || c.refused_ms < 100 ||
                c.refused_ms > 600000) {
                fprintf(stderr, "lg6151m-keyd: invalid --refused-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--down-at-start") == 0) {
            c.down_at_start = 1;
        } else if (strcmp(argv[i], "--no-reboot") == 0) {
            c.no_reboot = 1;
        } else if (strcmp(argv[i], "--power-event") == 0 && i + 1 < argc) {
            c.power_event = argv[++i];
        } else if (strcmp(argv[i], "--no-power") == 0) {
            c.no_power = 1;
        } else if (strcmp(argv[i], "--power-tool") == 0 && i + 1 < argc) {
            c.power_tool = argv[++i];
        } else if (strcmp(argv[i], "--no-poweroff") == 0) {
            c.no_poweroff = 1;
        } else if (strcmp(argv[i], "--power-hold-ms") == 0 && i + 1 < argc) {
            /* The ceiling is the PMIC's, not a preference: a threshold at or
             * beyond it could not fire before the hard cut. */
            if (lg_parse_u64(argv[++i], &c.power_hold_ms) != 0 || c.power_hold_ms < 200 ||
                c.power_hold_ms >= POWER_HOLD_MAX_MS) {
                fprintf(stderr, "lg6151m-keyd: invalid --power-hold-ms (200 to %d)\n",
                        POWER_HOLD_MAX_MS - 1);
                return 2;
            }
        } else if (strcmp(argv[i], "--boot-check") == 0) {
            if (boot_check_key(LG_KEY_RESTART, 5000ULL)) {
                puts("reset");
                return 10;
            }
            if (boot_check_key(KEY_WPS_BUTTON, 5000ULL)) {
                puts("switch");
                return 11;
            }
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("lg6151m-keyd 0.2.0 (reset key, power key)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "lg6151m-keyd: unknown argument %s\n", argv[i]);
            return 2;
        }
    }

    if (lg_sink_init(&c.sink, c.state_socket, c.log_socket, c.state_dir, "lg6151m-keyd") != 0) {
        fprintf(stderr, "lg6151m-keyd: missing run directory (--state-dir or LG_RUN_DIR)\n");
        return 2;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    fd = find_event(&c, path, sizeof(path), name, sizeof(name), &down_at_start, err, sizeof(err));
    if (fd < 0) {
        /* Said on stdout as well: the supervisor forwards it, and a box whose
         * kernel names no key has to say so in its own record. */
        snprintf(msg, sizeof(msg), "%s (the board DT of this kernel gives no Reset key)", err);
        printf("lg6151m-keyd: %s\n", msg);
        (void)lg_sink_log(&c.sink, "error", msg, 400);
        return 1;
    }

    kcfg.hold_ms = c.hold_ms;
    kcfg.min_press_ms = c.min_press_ms;
    lg_key_init(&key, down_at_start);

    if (!c.no_power) {
        pfd = find_event_for(&c, c.power_event, ppath, sizeof(ppath), pname, sizeof(pname),
                             &p_down_at_start, err, sizeof(err), KEY_POWER);
        if (pfd < 0) {
            /* Not an error yet: the supervisor starts this daemon before the
             * boot scripts load the PMIC driver, so the key may still be
             * coming. It is looked for again below, for --power-wait-ms; a
             * kernel without the driver simply never has it, and the Reset
             * key goes on as before. */
            power_retry = 1;
            power_next_ms = lg_mono_ms() + POWER_RETRY_MS;
            power_deadline_ms = lg_mono_ms() + c.power_wait_ms;
        }
    }
    pkcfg.hold_ms = c.power_hold_ms;
    pkcfg.min_press_ms = c.min_press_ms;
    lg_key_init(&pkey, pfd >= 0 ? p_down_at_start : 0);

    memset(&pub, 0, sizeof(pub));
    pub.sink = &c.sink;
    (void)lg_key_panel_text(&key, 0, 0, 0, panel, sizeof(panel));
    power_text(&pkey, 0, 0, power, sizeof(power));
    publish(&pub, lg_key_is_ignored(&key), presses, panel, pfd >= 0 ? power : NULL);

    snprintf(msg, sizeof(msg), "watching %s on %s: hold=%llu ms, key %s at start", name, path,
             c.hold_ms, down_at_start ? "down" : "up");
    say(&c, down_at_start ? "warn" : "info", msg);
    if (pfd >= 0) {
        snprintf(msg, sizeof(msg), "watching %s on %s for the power key: hold=%llu ms, key %s at start",
                 pname, ppath, c.power_hold_ms, p_down_at_start ? "down" : "up");
        say(&c, p_down_at_start ? "warn" : "info", msg);
    }

    while (!stop_requested) {
        struct pollfd pfd2[2];
        unsigned long long now;
        int pending;
        int nfd = 1;

        if (power_retry && lg_mono_ms() >= power_next_ms) {
            pfd = find_event_for(&c, c.power_event, ppath, sizeof(ppath), pname, sizeof(pname),
                                 &p_down_at_start, err, sizeof(err), KEY_POWER);
            if (pfd >= 0) {
                lg_key_init(&pkey, p_down_at_start);
                power_retry = 0;
                snprintf(msg, sizeof(msg),
                         "watching %s on %s for the power key: hold=%llu ms, key %s at start",
                         pname, ppath, c.power_hold_ms, p_down_at_start ? "down" : "up");
                say(&c, p_down_at_start ? "warn" : "info", msg);
            } else if (lg_mono_ms() >= power_deadline_ms) {
                power_retry = 0;
                snprintf(msg, sizeof(msg), "%s: the POWER key is not read on this boot", err);
                say(&c, "info", msg);
            } else {
                power_next_ms = lg_mono_ms() + POWER_RETRY_MS;
            }
        }

        pfd2[0].fd = fd;
        pfd2[0].events = POLLIN;
        pfd2[0].revents = 0;
        pfd2[1].fd = pfd;
        pfd2[1].events = POLLIN;
        pfd2[1].revents = 0;
        if (pfd >= 0) {
            nfd = 2;
        }
        if (poll(pfd2, (nfds_t)nfd, 100) > 0 && (pfd2[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            struct input_event ev[16];
            ssize_t n = read(fd, ev, sizeof(ev));

            if (n > 0) {
                now = lg_mono_ms();
                for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++) {
                    if (ev[i].type == EV_KEY && ev[i].code == LG_KEY_RESTART) {
                        flags = lg_key_event(&key, &kcfg, ev[i].value, now);
                        if ((flags & LG_KEY_RELEASED) != 0) {
                            say(&c, "info", "reset key released: it is watched again");
                        }
                        if ((flags & LG_KEY_ACK) != 0) {
                            presses++;
                            ack_until_ms = now + c.ack_ms;
                            /* A chattering pad is one line every few seconds,
                             * not one per edge: the count is the record. */
                            if (last_ack_log == 0 || now - last_ack_log >= LOG_EVERY_MS) {
                                last_ack_log = now;
                                snprintf(msg, sizeof(msg),
                                         "reset key pressed %llu ms, under the %llu ms threshold: "
                                         "nothing done (presses=%llu)",
                                         lg_key_last_press_ms(&key), c.hold_ms, presses);
                                say(&c, "info", msg);
                            }
                        }
                    }
                }
            } else {
                /* The venue's pipe with no writer: end of file, not an event,
                 * and poll would answer again at once. */
                pause_ms(100);
            }
        }
        if (pfd >= 0 && (pfd2[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            struct input_event ev[16];
            ssize_t n = read(pfd, ev, sizeof(ev));

            if (n > 0) {
                now = lg_mono_ms();
                for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++) {
                    if (ev[i].type == EV_KEY && ev[i].code == KEY_POWER) {
                        flags = lg_key_event(&pkey, &pkcfg, ev[i].value, now);
                        if ((flags & LG_KEY_ACK) != 0) {
                            /* A short press does nothing, and says so at most
                             * every few seconds: the count is not kept. */
                            if (p_last_ack_log == 0 || now - p_last_ack_log >= LOG_EVERY_MS) {
                                p_last_ack_log = now;
                                snprintf(msg, sizeof(msg),
                                         "power key pressed %llu ms, under the %llu ms threshold: "
                                         "nothing done",
                                         lg_key_last_press_ms(&pkey), c.power_hold_ms);
                                say(&c, "info", msg);
                            }
                        }
                    }
                }
            } else {
                pause_ms(100);
            }
        }
        now = lg_mono_ms();
        flags = lg_key_poll(&key, &kcfg, now);
        if ((flags & LG_KEY_FIRED) != 0) {
            held = lg_key_held_ms(&key, now);
            (void)lg_key_panel_text(&key, now, ack_until_ms, refused_until_ms, panel, sizeof(panel));
            publish(&pub, lg_key_is_ignored(&key), presses, panel, pfd >= 0 ? power : NULL);
            snprintf(msg, sizeof(msg), "reset key held %llu ms: asking for the image's defaults", held);
            say(&c, "info", msg);
            if (ask_for_reset(&c, why, sizeof(why)) == 0) {
                say(&c, "info", "reset staged; the defaults return on the next boot");
                if (c.no_reboot) {
                    say(&c, "info", "--no-reboot: the reboot is the operator's");
                } else {
                    /* one whole pass of the panel (ARMED_MS), then the soft reboot */
                    for (unsigned long long t = 0; t < ARMED_MS && !stop_requested; t += 100) {
                        pause_ms(100);
                    }
                    if (stop_requested) {
                        break;
                    }
                    sync();
                    if (reboot(RB_AUTOBOOT) != 0) {
                        snprintf(msg, sizeof(msg), "reboot failed errno=%d", errno);
                        say(&c, "error", msg);
                    }
                }
            } else {
                refused_until_ms = now + c.refused_ms;
                snprintf(msg, sizeof(msg), "reset refused: %s", why);
                say(&c, "warn", msg);
                /* The key is still down and nothing more will come from this
                 * press; a later one starts clean, and its release is not an
                 * event. */
                lg_key_init(&key, 0);
            }
        }

        /* The POWER key: a hold of the whole threshold is the shut-down. It
         * has to be *done* before the PMIC's own cut at 8.2 s, so nothing in
         * here waits: the word goes on the bus and the tool is asked at once. */
        if (pfd >= 0) {
            flags = lg_key_poll(&pkey, &pkcfg, now);
            if ((flags & LG_KEY_FIRED) != 0) {
                held = lg_key_held_ms(&pkey, now);
                snprintf(msg, sizeof(msg), "power key held %llu ms: the box is shut down", held);
                say(&c, "info", msg);
                if (c.no_poweroff) {
                    say(&c, "info", "--no-poweroff: the shut-down is the operator's");
                    lg_key_init(&pkey, 0);
                } else if (ask_for_poweroff(&c, why, sizeof(why)) == 0) {
                    power_off = 1;
                    power_text(&pkey, now, power_off, power, sizeof(power));
                    (void)publish(&pub, lg_key_is_ignored(&key), presses, panel, power);
                    say(&c, "info", "poweroff asked: init stops the system, and the PMIC removes power");
                    /* init's TERM arrives shortly; nothing else is this daemon's */
                    while (!stop_requested) {
                        pause_ms(100);
                    }
                    break;
                } else {
                    snprintf(msg, sizeof(msg), "poweroff refused: %s", why);
                    say(&c, "warn", msg);
                    lg_key_init(&pkey, 0);
                }
            }
        }
        (void)lg_key_panel_text(&key, now, ack_until_ms, refused_until_ms, panel, sizeof(panel));
        power_text(&pkey, now, power_off, power, sizeof(power));
        pending = publish(&pub, lg_key_is_ignored(&key), presses, panel, pfd >= 0 ? power : NULL);
        if (pending) {
            pause_ms(100); /* the bus is not taking facts: try again shortly */
        }
    }
    close(fd);
    if (pfd >= 0) {
        close(pfd);
    }
    return 0;
}
