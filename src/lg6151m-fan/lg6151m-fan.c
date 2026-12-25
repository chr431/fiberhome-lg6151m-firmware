/* lg6151m-fan - the fan's only writer: the board's fan ladder.
 *
 * The kernel boots this fan at one fixed duty and the device tree keeps it
 * out of the thermal governor (the vendor's userspace controller is not
 * carried), so without this daemon the fan runs at the boot speed forever.
 * Each pass reads soc_max, picks a level of the ladder (fan_core owns the
 * table and the hysteresis), writes the duty and reads it back - a plain
 * write, no stop in between: measured on the V5 kernel (2026-12-03) the fan
 * follows a direct write in five seconds and starts from rest at 60 within
 * two, so the vendor's restart (0, three seconds, then the duty) only cost
 * every change a standstill. No reading goes to the top level: a cooling part
 * must not stall silently (the V4 lesson, fan_mgr v1.7). The beat file is
 * touched every pass so the health plane can see a daemon that is alive and
 * not turning (V4, fan_mgr v1.4). A clean stop puts the fan back at the
 * kernel's boot speed. Facts: fan.level, fan.mode, fan.pwm and
 * fan.write_ok; the measured duty and tach stay lg6151m-hwmon's (hw.*).
 */
#define _GNU_SOURCE
#include "fan_core.h"
#include "lg_sink.h"
#include "lg_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WRITE_TOLERANCE 3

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
            "          [--state-socket PATH] [--log-socket PATH] [--conf PATH]\n"
            "          [--beat PATH] [--zone NAME] [--interval-ms N] [--once] [--version]\n"
            "  Drives the fan from soc_max by the ladder in fan_core: one writer,\n"
            "  every write read back, a clean stop back at the boot speed.\n",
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

static int write_duty(const char *pwm_path, int duty)
{
    char text[16];

    snprintf(text, sizeof(text), "%d\n", duty);
    return lg_write_file(pwm_path, text, strlen(text));
}

/* The first pwm-fan with a tachometer: the fitted assembly. Its pwm1 is the
 * one file this daemon writes. Returns 0 when found, -1 when the board has
 * no such fan (the tach-less second node is not driven). */
static int find_fan(const char *root, char *dir, size_t dirsz)
{
    DIR *d = opendir(root);
    struct dirent *de;
    int found = -1;

    if (d == NULL) {
        return -1;
    }
    while ((de = readdir(d)) != NULL) {
        char path[512];
        char name[32];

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
        if (snprintf(path, sizeof(path), "%s/%s/fan1_input", root, de->d_name) >=
            (int)sizeof(path)) {
            continue;
        }
        if (access(path, R_OK) != 0) {
            continue; /* no tach: not the fan we drive */
        }
        if (snprintf(dir, dirsz, "%s/%s", root, de->d_name) >= (int)dirsz) {
            continue;
        }
        found = 0;
        break;
    }
    closedir(d);
    return found;
}

/* soc_max's temp file; the zone is found by name, not by number. */
static int find_zone(const char *root, const char *zone_name, char *path, size_t pathsz)
{
    DIR *d = opendir(root);
    struct dirent *de;
    int found = -1;

    if (d == NULL) {
        return -1;
    }
    while ((de = readdir(d)) != NULL) {
        char tpath[512];
        char type[32];

        if (strncmp(de->d_name, "thermal_zone", 12) != 0) {
            continue;
        }
        if (snprintf(tpath, sizeof(tpath), "%s/%s/type", root, de->d_name) >= (int)sizeof(tpath)) {
            continue;
        }
        if (lg_read_file(tpath, type, sizeof(type), NULL) != 0) {
            continue;
        }
        type[strcspn(type, "\r\n")] = '\0';
        if (strcmp(type, zone_name) == 0 &&
            snprintf(path, pathsz, "%s/%s/temp", root, de->d_name) < (int)pathsz) {
            found = 0;
            break;
        }
    }
    closedir(d);
    return found;
}

/* "mode=performance|silent" out of the config file; anything else - absent,
 * unreadable, a word the ladder does not know - is the default mode, which
 * the table decides (lg_fan_mode_offset returns 0 for it). */
static void read_mode(const char *conf, char *mode, size_t modesz)
{
    char buf[1024];
    size_t len = 0;
    char *line;

    snprintf(mode, modesz, "performance");
    if (conf == NULL || lg_read_file(conf, buf, sizeof(buf), &len) != 0) {
        return;
    }
    for (line = buf; line != NULL && *line != '\0';) {
        char *next = strchr(line, '\n');
        char *value = line;

        if (next != NULL) {
            *next++ = '\0';
        }
        while (*value == ' ' || *value == '\t') {
            value++;
        }
        if (strncmp(value, "mode=", 5) == 0) {
            value += 5;
            value[strcspn(value, " \t\r")] = '\0';
            if (strcmp(value, "silent") == 0 || strcmp(value, "performance") == 0) {
                snprintf(mode, modesz, "%s", value);
            }
            return;
        }
        line = next;
    }
}

static void pause_unless_stopped(unsigned long long ms)
{
    while (ms > 0 && !stop_requested) {
        const unsigned long long step = ms > 50 ? 50 : ms;
        struct timespec req = {0, (long)(step * 1000000)};

        nanosleep(&req, NULL);
        ms -= step;
    }
}

/* The level a duty on the fan means: what a restarted daemon reads back. A
 * duty that is no level of the ladder (the kernel's boot speed, a hand's
 * write) is -1, so the first pass puts the fan on the ladder. */
static int level_of_pwm(int duty, const lg_fan_table *t)
{
    int level;

    for (level = 0; level <= LG_FAN_TOP; level++) {
        if (t->pwm[level] == duty) {
            return level;
        }
    }
    return -1;
}

/* The liveness marker: created once, stamped every pass (the health plane
 * reads its age; the statistics daemon's beat is the same shape). */
static void touch_beat(const char *beat)
{
    const int fd = open(beat, O_WRONLY | O_CREAT, 0644);

    if (fd < 0) {
        return;
    }
    (void)close(fd);
    (void)utimensat(AT_FDCWD, beat, NULL, 0);
}

int main(int argc, char **argv)
{
    const char *thermal_root = "/sys/class/thermal";
    const char *hwmon_root = "/sys/class/hwmon";
    const char *state_dir = NULL;
    const char *state_socket = NULL;
    const char *log_socket = NULL;
    const char *conf_arg = NULL;
    const char *beat_arg = NULL;
    char conf[256] = "";
    char beat[256] = "";
    lg_sink_t sink = {0};
    int sink_ok = 0;
    const char *zone_name = "soc_max";
    unsigned long long interval_ms = 5000;
    int once = 0;
    const lg_fan_table *table = lg_fan_table_default();
    struct sigaction sa;
    char fan_dir[512];
    char pwm_path[600];
    char zone_path[512];
    char mode[16] = "performance";
    long long cur_level = -1;
    int mismatches = 0;
    int write_ok = 1;
    unsigned long long last_pass = 0;
    char msg[256];
    long long duty_read = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--thermal-root") == 0 && i + 1 < argc) {
            thermal_root = argv[++i];
        } else if (strcmp(argv[i], "--hwmon-root") == 0 && i + 1 < argc) {
            hwmon_root = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            state_socket = argv[++i];
        } else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc) {
            log_socket = argv[++i];
        } else if (strcmp(argv[i], "--conf") == 0 && i + 1 < argc) {
            conf_arg = argv[++i];
        } else if (strcmp(argv[i], "--beat") == 0 && i + 1 < argc) {
            beat_arg = argv[++i];
        } else if (strcmp(argv[i], "--zone") == 0 && i + 1 < argc) {
            zone_name = argv[++i];
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &interval_ms) != 0 || interval_ms < 1000 ||
                interval_ms > 600000) {
                fprintf(stderr, "lg6151m-fan: invalid --interval-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--once") == 0) {
            once = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("lg6151m-fan 0.1.0 (fan ladder)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "lg6151m-fan: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (!once) {
        if (lg_sink_init(&sink, state_socket, log_socket, state_dir, "lg6151m-fan") != 0) {
            fprintf(stderr, "lg6151m-fan: missing run directory (--state-dir or LG_RUN_DIR)\n");
            return 2;
        }
        if (lg_sink_resolve(beat, sizeof(beat), beat_arg, state_dir, "LG_RUN_DIR",
                            "fan.beat", LG_PATH_FAN_BEAT) != 0) {
            fprintf(stderr, "lg6151m-fan: missing beat path (--beat or --state-dir)\n");
            return 2;
        }
        sink_ok = 1;
    } else {
        sink_ok = (lg_sink_init(&sink, state_socket, log_socket, state_dir, "lg6151m-fan") == 0);
    }
    if (lg_sink_resolve(conf, sizeof(conf), conf_arg, NULL, "LG_DATA_DIR",
                        "etc/fan.conf", LG_PATH_FAN_CONF) != 0) {
        conf[0] = '\0';
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    if (find_fan(hwmon_root, fan_dir, sizeof(fan_dir)) != 0) {
        fprintf(stderr, "lg6151m-fan: no pwm-fan with a tachometer under %s; the fan stays at "
                        "its boot speed\n", hwmon_root);
        if (sink_ok) {
            (void)lg_sink_log(&sink, "error",
                              "no pwm-fan with a tachometer; not driving any fan", 400);
        }
        return 1;
    }
    if (snprintf(pwm_path, sizeof(pwm_path), "%s/pwm1", fan_dir) >= (int)sizeof(pwm_path)) {
        return 1;
    }
    if (find_zone(thermal_root, zone_name, zone_path, sizeof(zone_path)) != 0) {
        zone_path[0] = '\0';
    }
    printf("lg6151m-fan: fan=%s zone=%s interval=%llums\n", pwm_path,
           zone_path[0] ? zone_path : "(none)", interval_ms);
    fflush(stdout);

    /* A restarted daemon finds the level the fan is already at from its
     * duty, so the hysteresis carries over instead of starting from off. */
    if (read_int_file(pwm_path, &duty_read) == 0) {
        cur_level = level_of_pwm((int)duty_read, table);
    }

    while (!stop_requested) {
        unsigned long long now = lg_mono_ms();
        long long temp = -1;
        long long duty_now = -1;
        long long offset;
        int next;
        int wanted;
        int failed = 0;
        char text[48];

        if (!once) {
            if (last_pass != 0 && now - last_pass < interval_ms) {
                pause_unless_stopped(50);
                continue;
            }
            touch_beat(beat);
        }
        last_pass = now;

        (void)read_int_file(pwm_path, &duty_now);
        if (zone_path[0] == '\0' || read_int_file(zone_path, &temp) != 0) {
            temp = -1;
            /* the zone may have been re-enumerated or absent at start: retry */
            if (find_zone(thermal_root, zone_name, zone_path, sizeof(zone_path)) != 0) {
                zone_path[0] = '\0';
            } else {
                (void)read_int_file(zone_path, &temp);
            }
        }
        if (conf[0] != '\0') {
            read_mode(conf, mode, sizeof(mode));
        }
        offset = lg_fan_mode_offset(mode, table);
        next = lg_fan_level(temp, (int)cur_level, offset, table);
        wanted = lg_fan_pwm(next, table);

        /* Write when the level changes, and whenever the fan is not where
         * the ladder wants it: a duty that is no level of the ladder (the
         * boot speed after a restart, a hand's write) is put right too. */
        if (next != (int)cur_level || duty_now != wanted) {
            failed = write_duty(pwm_path, wanted) != 0;
            cur_level = next;
            if (temp < 0) {
                snprintf(text, sizeof(text), "unknown");
            } else {
                snprintf(text, sizeof(text), "%lld.%03lldC", temp / 1000, temp % 1000);
            }
            snprintf(msg, sizeof(msg), "level %d pwm %d temp %s mode %s%s", next, wanted, text,
                     mode, failed ? " WRITE FAILED" : "");
            if (sink_ok) {
                (void)lg_sink_log(&sink, failed ? "error" : "info", msg, 400);
            }
        }

        duty_read = -1;
        if (read_int_file(pwm_path, &duty_read) != 0 || duty_read != wanted) {
            mismatches++;
        } else {
            mismatches = 0;
        }
        {
            const int ok = lg_fan_write_ok(mismatches, WRITE_TOLERANCE);

            if (ok != write_ok) {
                if (ok) {
                    snprintf(msg, sizeof(msg), "pwm read-back agrees again: want %d read %lld",
                             wanted, duty_read);
                } else {
                    snprintf(msg, sizeof(msg), "pwm read-back disagrees %d passes: want %d "
                                               "read %lld level %d",
                             mismatches, wanted, duty_read, (int)cur_level);
                }
                if (sink_ok) {
                    (void)lg_sink_log(&sink, ok ? "info" : "warn", msg, 400);
                }
            }
            write_ok = ok;
        }

        if (sink_ok) {
            char lvl_text[16];
            char pwm_text[16];
            char ok_text[16];
            const char *keys[4] = { "fan.level", "fan.mode", "fan.pwm", "fan.write_ok" };
            const char *vals[4] = { lvl_text, mode, pwm_text, ok_text };

            snprintf(lvl_text, sizeof(lvl_text), "%d", (int)cur_level);
            snprintf(pwm_text, sizeof(pwm_text), "%d", wanted);
            snprintf(ok_text, sizeof(ok_text), "%d", write_ok);
            (void)lg_sink_state_push_many(&sink, keys, vals, 4, 400);
        }

        if (once) {
            printf("lg6151m-fan: temp=%lld level=%d pwm=%d read=%lld write_ok=%d mode=%s\n", temp,
                   (int)cur_level, wanted, duty_read, write_ok, mode);
            return write_ok ? 0 : 1;
        }
    }

    /* A clean stop leaves the fan at the speed the kernel boots it at, never
     * at a low level a stopped daemon would freeze in place. */
    if (write_duty(pwm_path, LG_FAN_STANDARD) == 0) {
        if (sink_ok) {
            (void)lg_sink_log(&sink, "info",
                              "stopped; fan back at the boot speed (100)", 400);
        }
    } else if (sink_ok) {
        (void)lg_sink_log(&sink, "warn",
                          "stopped but could not write the boot speed", 400);
    }
    return 0;
}
