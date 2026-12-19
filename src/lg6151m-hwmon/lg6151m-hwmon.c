/* lg6151m-hwmon - the board's own telemetry onto the bus.
 *
 * The kernel already runs the sensors (thirteen thermal zones, two pwm-fan
 * nodes, 2026-11-16 boot). This daemon reads them and publishes: nothing
 * here drives hardware - the fan's duty is lg6151m-fan's (the device tree keeps the
 * fan out of the thermal governor, so until 2026-12-03 nobody wrote it and
 * the fan ran at its boot duty), and the second fan (no tach) is deliberately
 * not judged. The facts: hw.temp_max and hw.zones (thermal), hw.fan_pwm /
 * hw.fan_rpm / hw.fan_ok (the first pwm-fan, as measured). Every fact is
 * published only when its source exists, so absence reads unknown, never a
 * fake zero.
 */
#define _GNU_SOURCE
#include "hwmon_core.h"
#include "lg_sink.h"
#include "lg_util.h"

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define HW_MON_ZONES_MAX 32
#define FAN_MIN_RPM 300

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--thermal-root DIR] [--hwmon-root DIR] [--state-dir DIR]\n"
            "          [--state-socket PATH] [--interval-ms N] [--version]\n"
            "  Publishes hw.* facts: zone temperatures, the first pwm-fan's\n"
            "  command and tach, and the fan-ok judgement. Never writes a sensor.\n",
            argv0);
}

static int read_int_file(const char *path, long long *out)
{
    char buf[32];

    if (lg_read_file(path, buf, sizeof(buf), NULL) != 0) {
        return -1;
    }
    *out = strtoll(buf, NULL, 10);
    return 0;
}

/* Every thermal zone's temp, in DT order; returns how many were read. */
static size_t read_temps(const char *root, long long *temps, size_t cap)
{
    DIR *d = opendir(root);
    struct dirent *de;
    size_t n = 0;

    if (d == NULL) {
        return 0;
    }
    while ((de = readdir(d)) != NULL && n < cap) {
        char path[512];
        long long t;

        if (strncmp(de->d_name, "thermal_zone", 12) != 0) {
            continue;
        }
        if (snprintf(path, sizeof(path), "%s/%s/temp", root, de->d_name) >= (int)sizeof(path)) {
            continue;
        }
        if (read_int_file(path, &t) == 0 && t > 0) {
            temps[n++] = t;
        }
    }
    closedir(d);
    return n;
}

/* The first hwmon that is a pwm-fan (name file says "pwmfan") with a tach.
 * Returns 0 and fills pwm/rpm when found, -1 when no measurable fan exists. */
static int read_fan(const char *root, long long *pwm, long long *rpm)
{
    DIR *d = opendir(root);
    struct dirent *de;

    if (d == NULL) {
        return -1;
    }
    while ((de = readdir(d)) != NULL) {
        char path[512];
        char name[32];
        char fan_path[512];

        if (strncmp(de->d_name, "hwmon", 5) != 0) {
            continue;
        }
        if (snprintf(path, sizeof(path), "%s/%s/name", root, de->d_name) >= (int)sizeof(path)) {
            continue;
        }
        if (lg_read_file(path, name, sizeof(name), NULL) != 0) {
            continue;
        }
        name[strcspn(name, "\n")] = '\0';
        if (strcmp(name, "pwmfan") != 0) {
            continue;
        }
        if (snprintf(fan_path, sizeof(fan_path), "%s/%s/fan1_input", root, de->d_name) >=
            (int)sizeof(fan_path)) {
            continue;
        }
        if (read_int_file(fan_path, rpm) != 0) {
            continue; /* this one has no tach: not the fan we judge */
        }
        if (snprintf(fan_path, sizeof(fan_path), "%s/%s/pwm1", root, de->d_name) >=
            (int)sizeof(fan_path)) {
            *pwm = -1;
            closedir(d);
            return 0;
        }
        if (read_int_file(fan_path, pwm) != 0) {
            *pwm = -1;
        }
        closedir(d);
        return 0;
    }
    closedir(d);
    return -1;
}

static void publish_slot_facts(const lg_sink_t *sink, const char *cmdline_path,
                               const char *fallback_path, const char *trial_path)
{
    char buf[2048];
    const char *slot = NULL;
    const char *fb = "none";
    const char *pending = "none";

    if (lg_read_file(cmdline_path, buf, sizeof(buf), NULL) == 0) {
        if (strstr(buf, "bootslot=b") != NULL) {
            slot = "b";
        } else if (strstr(buf, "bootslot=a") != NULL) {
            slot = "a";
        }
    }
    if (slot == NULL) {
        return;
    }
    (void)lg_sink_state_push(sink, "system.slot", slot, 400);

    if (fallback_path[0] != '\0' && lg_read_file(fallback_path, buf, sizeof(buf), NULL) == 0) {
        buf[strcspn(buf, "\r\n \t")] = '\0';
        if (strcmp(buf, "a") == 0) {
            fb = "a";
        } else if (strcmp(buf, "b") == 0) {
            fb = "b";
        }
    }
    (void)lg_sink_state_push(sink, "system.fallback_from", fb, 400);

    if (trial_path[0] != '\0' && lg_read_file(trial_path, buf, sizeof(buf), NULL) == 0 && buf[0] != '\0') {
        pending = "trial";
    }
    (void)lg_sink_state_push(sink, "system.slot_pending", pending, 400);
}

int main(int argc, char **argv)
{
    const char *thermal_root = "/sys/class/thermal";
    const char *hwmon_root = "/sys/class/hwmon";
    const char *state_dir = NULL;
    const char *state_socket = NULL;
    const char *cmdline_path = "/proc/cmdline";
    const char *fallback_arg = NULL;
    const char *trial_arg = NULL;
    char fallback_path[256] = "";
    char trial_path[256] = "";
    lg_sink_t sink;
    unsigned long long interval_ms = 5000;
    struct sigaction sa;
    unsigned long long last_pass = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--thermal-root") == 0 && i + 1 < argc) {
            thermal_root = argv[++i];
        } else if (strcmp(argv[i], "--hwmon-root") == 0 && i + 1 < argc) {
            hwmon_root = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            state_socket = argv[++i];
        } else if (strcmp(argv[i], "--cmdline") == 0 && i + 1 < argc) {
            cmdline_path = argv[++i];
        } else if (strcmp(argv[i], "--fallback-file") == 0 && i + 1 < argc) {
            fallback_arg = argv[++i];
        } else if (strcmp(argv[i], "--trial-file") == 0 && i + 1 < argc) {
            trial_arg = argv[++i];
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &interval_ms) != 0 || interval_ms < 1000 ||
                interval_ms > 300000) {
                fprintf(stderr, "lg6151m-hwmon: invalid --interval-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("lg6151m-hwmon 0.1.0 (telemetry)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "lg6151m-hwmon: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (lg_sink_init(&sink, state_socket, NULL, state_dir, "lg6151m-hwmon") != 0) {
        fprintf(stderr, "lg6151m-hwmon: missing run directory (--state-dir or LG_RUN_DIR)\n");
        return 2;
    }
    if (lg_sink_resolve(fallback_path, sizeof(fallback_path), fallback_arg, state_dir,
                        "LG_RUN_DIR", "slot.fallback", LG_PATH_SLOT_FALLBACK) != 0) {
        fallback_path[0] = '\0';
    }
    if (lg_sink_resolve(trial_path, sizeof(trial_path), trial_arg, NULL,
                        "LG_DATA_DIR", "update/trial", LG_PATH_UPDATE_TRIAL) != 0) {
        trial_path[0] = '\0';
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    printf("lg6151m-hwmon: thermal=%s hwmon=%s interval=%llums\n", thermal_root, hwmon_root,
           interval_ms);
    fflush(stdout);

    while (!stop_requested) {
        unsigned long long now = lg_mono_ms();
        long long temps[HW_MON_ZONES_MAX];
        size_t zones;
        long long pwm = -1, rpm = -1;
        char text[32];

        if (last_pass != 0 && now - last_pass < interval_ms) {
            struct timespec req = {0, 50 * 1000 * 1000};
            nanosleep(&req, NULL);
            continue;
        }
        last_pass = now;

        zones = read_temps(thermal_root, temps, HW_MON_ZONES_MAX);
        if (zones > 0) {
            long long tmax = lg_hwmon_max_temp(temps, zones);
            /* The band is the producer's judgement (the plane judges the
             * eq:1 fact): 90 C degraded, 105 C critical, both owned here and
             * recorded in docs/archive/reference/health-plane.md. */
            int band = lg_hwmon_temp_band(tmax, 90000, 105000);
            snprintf(text, sizeof(text), "%lld", tmax);
            (void)lg_sink_state_push(&sink, "hw.temp_max", text, 400);
            snprintf(text, sizeof(text), "%zu", zones);
            (void)lg_sink_state_push(&sink, "hw.zones", text, 400);
            snprintf(text, sizeof(text), "%d", band == 0 ? 1 : 0);
            (void)lg_sink_state_push(&sink, "hw.temp_ok", text, 400);
        }
        if (read_fan(hwmon_root, &pwm, &rpm) == 0) {
            int ok = lg_hwmon_fan_ok(pwm >= 0, (int)pwm, rpm >= 0, (int)rpm, FAN_MIN_RPM);
            char pwm_text[32];
            char rpm_text[32];
            char ok_text[8];

            snprintf(pwm_text, sizeof(pwm_text), "%lld", pwm);
            snprintf(rpm_text, sizeof(rpm_text), "%lld", rpm);
            snprintf(ok_text, sizeof(ok_text), "%d", ok);
            (void)lg_sink_state_push(&sink, "hw.fan_pwm", pwm_text, 400);
            (void)lg_sink_state_push(&sink, "hw.fan_rpm", rpm_text, 400);
            /* fan_ok is -1 when nothing is measurable; the honest value then
             * is no fact, not a zero the plane would read as a fault. */
            if (ok >= 0) {
                (void)lg_sink_state_push(&sink, "hw.fan_ok", ok_text, 400);
            }
        }
        publish_slot_facts(&sink, cmdline_path, fallback_path, trial_path);
    }
    return 0;
}
