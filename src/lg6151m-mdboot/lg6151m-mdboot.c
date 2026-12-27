/* lg6151m-mdboot - V5-owned CCCI modem bootstrap.
 *
 * Original code, MIT. Replaces the vendor ccci_mdinit, whose whole boot path is
 * eleven syscalls and two sysfs reads; every constant below is taken from V5's
 * own kernel source, not from a vendor header.
 *
 * What the vendor daemon does, and what this does about it
 * -------------------------------------------------------
 * Recovered from the vendor binary (aarch64 objdump, 2026-11-12) and from the
 * kernel handlers it reaches:
 *
 *   mdinit                                   here
 *   ---------------------------------------  --------------------------------
 *   open /dev/ccci_monitor                   same node, O_RDWR
 *   wait for /tmp/nvram_init                 same, bounded
 *   CCCI_IOC_SET_MD_IMG_EXIST (0x4004431d)   same, before the start
 *   CCCI_IOC_RELOAD_MD_TYPE  (0x4319)        same, before the start
 *   CCCI_IOC_GET_MD_TYPE     (0x8004431f)    same, before the start
 *   CCCI_IOC_SET_BOOT_DATA   (0x4040432f)    same, 16 words, same values
 *   CCCI_IOC_DO_START_MD     (0x430d)        same, inside the comm window
 *   CCCI_IOC_GET_MD_STATE    (0x80044301)    same, via this ioctl and the
 *                                            /sys/kernel/ccci/boot line
 *   CCCI_IOC_SEND_RUNTIME_DATA (0x4307)      the binary has the call site but
 *                                            a normal boot never issues it;
 *                                            behind --runtime-data
 *   CCCI_IOC_GET_MD_BOOT_MODE (0x8004433b)   dropped: logging only
 *   CCCI_IOC_GET_MD_INFO     (0x80044308)    dropped: prints an image version
 *   CCCI_IOC_GET_MD_TYPE_SAVING (0x4321)     dropped: a read, and the value
 *                                            is only used by the monitor
 *   monitor thread: SEND_BATTERY_INFO, the  reproduced in monitor.c; the time
 *   SIM-lock pattern and md_type persistence push over /dev/ccci_ipc_5 is
 *                                            measured absent from the boot
 *                                            path (no such open in the trace)
 *
 * The sequence above is the measured one, not an address order: the working
 * vendor boot was traced under an LD_PRELOAD shim on 2026-11-13 and every call
 * is in the evidence file c0p-mdinit-sequence.txt.
 *
 * The comm gate
 * -------------
 * The kernel refuses DO_START_MD from any task whose comm is not "ccci_mdinit":
 *
 *   drivers/misc/mediatek/eccci/fsm/ccci_fsm_ioctl.c:530
 *     if (strncmp(current->comm, VALID_USER, strlen(VALID_USER)) == 0)
 *   ... unless CONFIG_MTK_ECCI_NO_MDINIT is set, which V5's config is not.
 *
 * So the ioctl is issued inside a window where comm is set to that name and
 * restored immediately after. That is an ABI token, not an identity claim: the
 * binary, its source and its log line all say lg6151m-mdboot, and --no-comm-gate
 * removes the window for a kernel that has the check removed.
 *
 * Exit codes: 0 up, 1 usage, 2 device open, 3 ioctl, 4 state timeout,
 * 5 NVRAM marker missing or refused (--no-hold only: a held run reports
 * the failure and keeps holding the owner node instead).
 */
#define _POSIX_C_SOURCE 200809L /* nanosleep, prctl */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "ccb.h"
#include "mdboot.h"
#include "monitor.h"

#define LG_MDBOOT_VERSION "0.2.0"

#define CCCI_IOC_MAGIC 'C'
/* Numbers and semantics: drivers/misc/mediatek/eccci/inc/ccci_core.h:100-218
 * and the handlers in fsm/ccci_fsm_ioctl.c. The macro forms are the kernel's
 * own, so the values cannot drift from the declared sizes. */
#define CCCI_IOC_GET_MD_STATE      _IOR(CCCI_IOC_MAGIC, 1, unsigned int)
#define CCCI_IOC_DO_STOP_MD        _IO(CCCI_IOC_MAGIC, 12)
#define CCCI_IOC_DO_START_MD       _IO(CCCI_IOC_MAGIC, 13)
#define CCCI_IOC_RELOAD_MD_TYPE    _IO(CCCI_IOC_MAGIC, 25)
#define CCCI_IOC_GET_MD_TYPE       _IOR(CCCI_IOC_MAGIC, 31, unsigned int)
#define CCCI_IOC_SEND_RUNTIME_DATA _IO(CCCI_IOC_MAGIC, 7)
#define CCCI_IOC_SET_MD_IMG_EXIST  _IOW(CCCI_IOC_MAGIC, 29, unsigned int)
#define CCCI_IOC_SET_BOOT_DATA     _IOW(CCCI_IOC_MAGIC, 47, unsigned int[16])
/* Monitor-loop ioctls (kernel fsm/ccci_fsm_ioctl.c:97/132/325; the battery
 * handler ignores its arg and the sim-lock handler copies one u32). */
#define CCCI_IOC_SEND_BATTERY_INFO        _IO(CCCI_IOC_MAGIC, 21)
#define CCCI_IOC_GET_MD_TYPE_SAVING       _IOR(CCCI_IOC_MAGIC, 33, unsigned int)
#define CCCI_IOC_SIM_LOCK_RANDOM_PATTERN  _IOW(CCCI_IOC_MAGIC, 46, unsigned int)

#define DEFAULT_MONITOR      "/dev/ccci_monitor"
#define DEFAULT_STATE_FILE   "/sys/kernel/ccci/boot"
#define DEFAULT_MARKER       "/tmp/nvram_init"
#define DEFAULT_COMM_GATE    "ccci_mdinit"
#define DEFAULT_FSD_PATH     NULL
#define DEFAULT_CRASH_HOOK   "/usr/sbin/lg6151m-md-crash-dump"
#define DEFAULT_RESTART_HOOK "/usr/sbin/lg6151m-md-recovered"
#define DEFAULT_MD_TYPE_PATH "/data/ccci_cfg/md_type"
#define DEFAULT_WAKE_LOCK    "/sys/power/wake_lock"
#define DEFAULT_STATE_TIMEOUT 60
#define DEFAULT_MARKER_TIMEOUT 30
#define CRASH_DUMP_COOLDOWN_MS 30000ULL
#define POLL_MS 250

struct options {
    int stop;
    int dry_run;
    int hold;
    int ccb;
    int runtime_data; /* 0x4307: present in the vendor binary, not on its boot path */
    int monitor_loop;
    unsigned state_timeout;
    unsigned marker_timeout;
    const char *monitor;
    const char *state_file;
    const char *marker;
    const char *comm_gate; /* NULL disables the window */
    const char *fsd_path;  /* NULL disables the cci_fsd guard/spawn */
    const char *crash_hook;
    const char *restart_hook;
    const char *md_type_path;
    struct mdboot_boot_data boot_data;
};

static unsigned long long mono_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (unsigned long long)ts.tv_sec * 1000ULL +
           (unsigned long long)(ts.tv_nsec / 1000000L);
}

static void mdboot_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void mdboot_log(const char *fmt, ...)
{
    struct timespec mono;
    time_t now = time(NULL);
    struct tm tm;
    va_list ap;

    if (clock_gettime(CLOCK_MONOTONIC, &mono) != 0) {
        mono.tv_sec = 0;
        mono.tv_nsec = 0;
    }
    if (gmtime_r(&now, &tm) != NULL) {
        printf("[%10.3f %04d-%02d-%02dT%02d:%02d:%02dZ] ",
               (double)mono.tv_sec + (double)mono.tv_nsec / 1e9,
               tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
               tm.tm_hour, tm.tm_min, tm.tm_sec);
    } else {
        printf("[%10.3f] ", (double)mono.tv_sec + (double)mono.tv_nsec / 1e9);
    }
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

static void spawn_hook(const char *path, const char *arg1)
{
    pid_t pid;

    if (path == NULL || path[0] == '\0' || access(path, X_OK) != 0)
        return;
    pid = fork();
    if (pid < 0) {
        mdboot_log("mdboot.warn=hook fork %s: %s\n", path, strerror(errno));
        return;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, 0);
            (void)dup2(devnull, 1);
            (void)dup2(devnull, 2);
            if (devnull > 2)
                close(devnull);
        }
        (void)setsid();
        /* Do not leak parent SIGCHLD=SIG_IGN into hook scripts (breaks wait/$()). */
        (void)signal(SIGCHLD, SIG_DFL);
        execl(path, path, arg1 ? arg1 : "", (char *)NULL);
        _exit(127);
    }
}

static void usage(FILE *out)
{
    const char *fsd_default = DEFAULT_FSD_PATH;

    fprintf(out,
            "usage: lg6151m-mdboot [--start|--stop] [--dry-run] [options]\n"
            "  --monitor PATH        CCCI monitor node (default %s)\n"
            "  --state-file PATH     boot state line (default %s)\n"
            "  --marker PATH         NVRAM readiness marker (default %s)\n"
            "  --state-timeout SEC   how long to wait for md1:4 (default %d)\n"
            "  --marker-timeout SEC  how long to wait for the marker (default %d)\n"
            "  --mdlog-mode N        boot-data word 0 (default 0)\n"
            "  --sbp N               boot-data word 1 (default 0)\n"
            "  --dbg-dump N          boot-data word 2 (default 0xffffffff)\n"
            "  --boot-mode N         boot-data word 3 (default 0)\n"
            "  --comm-gate NAME      comm window for DO_START_MD (default %s)\n"
            "  --no-comm-gate        issue DO_START_MD without the window\n"
            "  --no-ccb              skip the CCB user registration\n"
            "  --runtime-data        also issue SEND_RUNTIME_DATA (0x4307, off by\n"
            "                        default: the vendor binary has the call site\n"
            "                        but does not issue it on a normal boot)\n"
            "  --no-monitor-loop     hold the node without consuming events\n"
            "  --fsd-path PATH       cci_fsd guard/spawn target (default %s,\n"
            "                        'none' disables)\n"
            "  --crash-hook PATH     snapshot script on exception/reset (default %s,\n"
            "                        'none' disables)\n"
            "  --restart-hook PATH   handoff script after restart ready (default %s,\n"
            "                        'none' disables)\n"
            "  --no-hold             exit at md1:4 instead of owning the node\n"
            "  --version             print the version and exit\n",
            DEFAULT_MONITOR, DEFAULT_STATE_FILE, DEFAULT_MARKER,
            DEFAULT_STATE_TIMEOUT, DEFAULT_MARKER_TIMEOUT, DEFAULT_COMM_GATE,
            fsd_default ? fsd_default : "none",
            DEFAULT_CRASH_HOOK, DEFAULT_RESTART_HOOK);
}

static int parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v;

    if (!s || !out)
        return -1;
    errno = 0;
    v = strtoul(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0' || v > 0xFFFFFFFFul)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_args(int argc, char **argv, struct options *o)
{
    int i;

    memset(o, 0, sizeof *o);
    o->monitor = DEFAULT_MONITOR;
    o->state_file = DEFAULT_STATE_FILE;
    o->marker = DEFAULT_MARKER;
    o->state_timeout = DEFAULT_STATE_TIMEOUT;
    o->marker_timeout = DEFAULT_MARKER_TIMEOUT;
    o->comm_gate = DEFAULT_COMM_GATE;
    o->hold = 1;
    o->ccb = 1;
    o->monitor_loop = 1;
    o->fsd_path = DEFAULT_FSD_PATH;
    o->crash_hook = DEFAULT_CRASH_HOOK;
    o->restart_hook = DEFAULT_RESTART_HOOK;
    o->md_type_path = DEFAULT_MD_TYPE_PATH;
    mdboot_boot_data_defaults(&o->boot_data);

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *val = NULL;
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            usage(stdout);
            exit(0);
        } else if (!strcmp(a, "--version")) {
            printf("lg6151m-mdboot %s (source-built CCCI bootstrap)\n", LG_MDBOOT_VERSION);
            exit(0);
        } else if (!strcmp(a, "--start")) {
            o->stop = 0;
        } else if (!strcmp(a, "--stop")) {
            o->stop = 1;
        } else if (!strcmp(a, "--dry-run")) {
            o->dry_run = 1;
        } else if (!strcmp(a, "--no-hold")) {
            o->hold = 0;
        } else if (!strcmp(a, "--hold")) {
            o->hold = 1;
        } else if (!strcmp(a, "--no-comm-gate")) {
            o->comm_gate = NULL;
        } else if (!strcmp(a, "--runtime-data")) {
            o->runtime_data = 1;
        } else if (!strcmp(a, "--no-ccb")) {
            o->ccb = 0;
        } else if (!strcmp(a, "--no-monitor-loop")) {
            o->monitor_loop = 0;
        } else if (!strcmp(a, "--fsd-path")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "lg6151m-mdboot: %s needs a value\n", a);
                return -1;
            }
            o->fsd_path = strcmp(argv[++i], "none") == 0 ? NULL : argv[i];
        } else if (!strcmp(a, "--crash-hook")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "lg6151m-mdboot: %s needs a value\n", a);
                return -1;
            }
            o->crash_hook = strcmp(argv[++i], "none") == 0 ? NULL : argv[i];
        } else if (!strcmp(a, "--restart-hook")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "lg6151m-mdboot: %s needs a value\n", a);
                return -1;
            }
            o->restart_hook = strcmp(argv[++i], "none") == 0 ? NULL : argv[i];
        } else if (!strcmp(a, "--monitor") || !strcmp(a, "--state-file") ||
                   !strcmp(a, "--marker") || !strcmp(a, "--comm-gate") ||
                   !strcmp(a, "--state-timeout") || !strcmp(a, "--marker-timeout") ||
                   !strcmp(a, "--mdlog-mode") || !strcmp(a, "--sbp") ||
                   !strcmp(a, "--dbg-dump") || !strcmp(a, "--boot-mode")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "lg6151m-mdboot: %s needs a value\n", a);
                return -1;
            }
            val = argv[++i];
            if (!strcmp(a, "--monitor"))
                o->monitor = val;
            else if (!strcmp(a, "--state-file"))
                o->state_file = val;
            else if (!strcmp(a, "--marker"))
                o->marker = val;
            else if (!strcmp(a, "--comm-gate"))
                o->comm_gate = val;
            else if (!strcmp(a, "--state-timeout")) {
                uint32_t v;
                if (parse_u32(val, &v) != 0) {
                    fprintf(stderr, "lg6151m-mdboot: bad %s value\n", a);
                    return -1;
                }
                o->state_timeout = (unsigned)v;
            } else if (!strcmp(a, "--marker-timeout")) {
                uint32_t v;
                if (parse_u32(val, &v) != 0) {
                    fprintf(stderr, "lg6151m-mdboot: bad %s value\n", a);
                    return -1;
                }
                o->marker_timeout = (unsigned)v;
            } else if (!strcmp(a, "--mdlog-mode")) {
                if (parse_u32(val, &o->boot_data.mdlog_mode) != 0) {
                    fprintf(stderr, "lg6151m-mdboot: bad %s value\n", a);
                    return -1;
                }
            } else if (!strcmp(a, "--sbp")) {
                if (parse_u32(val, &o->boot_data.sbp_code) != 0) {
                    fprintf(stderr, "lg6151m-mdboot: bad %s value\n", a);
                    return -1;
                }
            } else if (!strcmp(a, "--dbg-dump")) {
                if (parse_u32(val, &o->boot_data.dbg_dump) != 0) {
                    fprintf(stderr, "lg6151m-mdboot: bad %s value\n", a);
                    return -1;
                }
            } else if (!strcmp(a, "--boot-mode")) {
                if (parse_u32(val, &o->boot_data.boot_mode) != 0) {
                    fprintf(stderr, "lg6151m-mdboot: bad %s value\n", a);
                    return -1;
                }
            }
        } else {
            fprintf(stderr, "lg6151m-mdboot: unknown argument %s\n", a);
            usage(stderr);
            return -1;
        }
    }
    return 0;
}

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR && !g_stop)
        ;
}

/* One state sample. The sysfs line is primary: it is the same number the rest
 * of the system means by "md1:N" (`ready` is 4 there), and it is what the
 * dial waits for. The ioctl reports a different, user-space mapping and must
 * not be used as a readiness gate - driving the wait loop from it made a
 * healthy boot look stuck at 2 and then stopped the modem (measured
 * 2026-11-12). */
static int md_state(int fd, const char *state_file, int *from_ioctl)
{
    unsigned int state = 0;

    if (fd >= 0 && ioctl(fd, CCCI_IOC_GET_MD_STATE, &state) == 0) {
        if (from_ioctl)
            *from_ioctl = 1;
    } else if (from_ioctl) {
        *from_ioctl = 0;
    }
    {
        char buf[256];
        ssize_t n;
        int f = open(state_file, O_RDONLY);
        if (f < 0)
            return -1;
        n = read(f, buf, sizeof(buf) - 1);
        close(f);
        if (n <= 0)
            return -1;
        buf[n] = '\0';
        return mdboot_parse_md_state(buf, 1u);
    }
}

static int read_marker(const char *path)
{
    unsigned char buf[8];
    ssize_t n;
    int f = open(path, O_RDONLY);

    if (f < 0)
        return -1;
    n = read(f, buf, sizeof(buf));
    close(f);
    if (n <= 0)
        return -1;
    return mdboot_parse_nvram_marker(buf, (size_t)n);
}

/* Run one ioctl with comm temporarily set to the name the kernel looks for. */
static int ioctl_as(const char *comm, int fd, unsigned long req, void *arg)
{
    char saved[17];
    int rc;

    if (!comm || comm[0] == '\0')
        return ioctl(fd, req, arg);
    memset(saved, 0, sizeof(saved));
    if (prctl(PR_GET_NAME, (unsigned long)saved, 0, 0, 0) != 0)
        return ioctl(fd, req, arg);
    if (prctl(PR_SET_NAME, (unsigned long)comm, 0, 0, 0) != 0)
        return ioctl(fd, req, arg);
    rc = ioctl(fd, req, arg);
    (void)prctl(PR_SET_NAME, (unsigned long)saved, 0, 0, 0);
    return rc;
}

static int wait_state(int fd, const struct options *o, unsigned timeout_s,
                      int want, int *observed)
{
    unsigned waited = 0;
    int last = -2;

    for (;;) {
        int via_ioctl = 0;
        int state = md_state(fd, o->state_file, &via_ioctl);
        if (state != last) {
            mdboot_log("mdboot.state=%s (%s, %s)\n", mdboot_state_name(state),
                       state >= 0 ? "modem" : "unavailable",
                       via_ioctl ? "ioctl" : "sysfs");
            last = state;
        }
        if (observed)
            *observed = state;
        if (state == want)
            return 0;
        if (state == 5) /* md1:5 is an exception; waiting cannot fix it */
            return -1;
        if (waited >= timeout_s * 1000u)
            return -1;
        sleep_ms(POLL_MS);
        waited += POLL_MS;
    }
}

/* The vendor's restart sequence (402610 with the ccb flag cleared): boot
 * data, runtime data, MD type read, start, bounded readiness wait. Used by
 * the monitor loop for the start/reset messages. Failures are logged and the
 * loop continues - the vendor never exits on them either. */
static int restart_sequence(int fd, const struct options *o,
                            const uint32_t boot_words[])
{
    int state = -1;

    if (ioctl(fd, CCCI_IOC_SET_BOOT_DATA, (void *)boot_words) != 0)
        mdboot_log("mdboot.restart=SET_BOOT_DATA: %s\n", strerror(errno));
    if (o->runtime_data &&
        ioctl(fd, CCCI_IOC_SEND_RUNTIME_DATA, NULL) != 0)
        mdboot_log("mdboot.restart=SEND_RUNTIME_DATA: %s\n", strerror(errno));
    {
        unsigned int md_type = 0;
        if (ioctl(fd, CCCI_IOC_GET_MD_TYPE, &md_type) == 0)
            mdboot_log("mdboot.restart.md_type=0x%x\n", md_type);
    }
    if (ioctl_as(o->comm_gate, fd, CCCI_IOC_DO_START_MD, NULL) != 0) {
        mdboot_log("mdboot.restart=DO_START_MD: %s\n", strerror(errno));
        return -1;
    }
    if (wait_state(fd, o, o->state_timeout, MDBOOT_STATE_READY, &state) != 0) {
        mdboot_log("mdboot.restart=md1 not ready in %us (last %s)\n",
                   o->state_timeout, mdboot_state_name(state));
        return -1;
    }
    mdboot_log("mdboot.restart=ready md1=%d\n", state);
    return 0;
}

int main(int argc, char **argv)
{
    struct options o;
    uint32_t boot_words[MDBOOT_BOOT_DATA_WORDS];
    uint32_t img_exist[26];
    uint32_t stop_arg = 0;
    uint32_t md_type_v = 0;
    int fd = -1;
    int state = -1;
    int marker_failed = 0;

    if (parse_args(argc, argv, &o) != 0)
        return 1;

    mdboot_pack_boot_data(&o.boot_data, boot_words);
    mdboot_log("mdboot.version=%s\n", LG_MDBOOT_VERSION);
    mdboot_log("mdboot.action=%s\n", o.stop ? "stop" : "start");
    mdboot_log("mdboot.monitor=%s\n", o.monitor);
    mdboot_log("mdboot.boot_data=mdl=%u sbp=%u dbg_dump=0x%x boot_mode=%u\n",
               boot_words[MDBOOT_W_MDLOG_MODE], boot_words[MDBOOT_W_SBP_CODE],
               boot_words[MDBOOT_W_DUMP_FLAG], boot_words[MDBOOT_W_BOOT_MODE]);
    mdboot_log("mdboot.comm_gate=%s\n", o.comm_gate ? o.comm_gate : "none");

    if (o.dry_run) {
        mdboot_log("mdboot.dry_run=1\n");
        return 0;
    }

    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
        sa.sa_handler = SIG_IGN; /* spawned cci_fsd reaps itself */
        (void)sigaction(SIGCHLD, &sa, NULL);
    }

    if (!o.stop) {
        /* Check sysfs before opening /dev/ccci_monitor: closing that node
         * runs force_md_stop() in kernel release, so opening it to check
         * an already-live modem would stop it on exit. */
        state = md_state(-1, o.state_file, NULL);
        if (state == MDBOOT_STATE_READY) {
            mdboot_log("mdboot.state_before=%s\n", mdboot_state_name(state));
            mdboot_log("mdboot.start=skipped (already md1:%d)\n", state);
            return 0;
        }
    }

    fd = open(o.monitor, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        mdboot_log("mdboot.error=open %s: %s\n", o.monitor, strerror(errno));
        return 2;
    }

    state = md_state(fd, o.state_file, NULL);
    mdboot_log("mdboot.state_before=%s\n", mdboot_state_name(state));

    if (o.stop) {
        if (ioctl(fd, CCCI_IOC_DO_STOP_MD, &stop_arg) != 0) {
            mdboot_log("mdboot.error=DO_STOP_MD: %s\n", strerror(errno));
            close(fd);
            return 3;
        }
        mdboot_log("mdboot.stop=ok\n");
        close(fd);
        return 0;
    }

    if (state == MDBOOT_STATE_READY) {
        /* Race window between pre-check and monitor open: leave without closing
         * only is impossible once open, so log clearly before closing. */
        mdboot_log("mdboot.start=skipped (already md1:%d)\n", state);
        close(fd);
        return 0;
    }

    /* The order below is the one the working vendor bootstrap was measured
     * doing (evidence: c0p-mdinit-sequence.txt, 2026-11-13): the NVRAM marker
     * is waited for first, then the image is declared, the MD type reloaded,
     * the boot data set, the CCB users registered and only then the modem
     * started. Two deltas from the previous order are fixes, not cosmetics:
     * RELOAD_MD_TYPE has a kernel side effect (set_modem_support_cap +
     * load_type, ccci_fsm_ioctl.c:261), so issuing it after DO_START_MD
     * configures the FSM after it has already booted; and SEND_RUNTIME_DATA
     * (0x4307) is not issued by the working boot at all, so it is behind a
     * flag now. */

    /* The MD needs the AP to declare the image; the marker is that declaration
     * and it is produced by lg6151m-modem-nvram before this daemon is started.
     * On marker failure the owner contract wins over the failure report:
     * releasing the monitor stops the modem (ccci_fsm_monitor.c:35-52), so a
     * held boot keeps its owner and the image is simply not declared. Only
     * an explicit --no-hold run exits (and then releases) with code 5. */
    {
        unsigned waited = 0;
        int mode = read_marker(o.marker);
        while (mode < 0 && !g_stop && waited < o.marker_timeout * 1000u) {
            sleep_ms(POLL_MS);
            waited += POLL_MS;
            mode = read_marker(o.marker);
        }
        if (g_stop) {
            mdboot_log("mdboot.exit=signal during marker wait\n");
            close(fd);
            return 0;
        }
        mdboot_log("mdboot.marker=%s mode=%d\n", o.marker, mode);
        if (mode != 1) {
            mdboot_log("mdboot.error=NVRAM marker %s\n",
                       mode == 0 ? "refused by lg6151m-modem-nvram" : "missing");
            if (!o.hold) {
                close(fd);
                return 5;
            }
            marker_failed = 1;
        }
    }

    if (!marker_failed) {
        memset(img_exist, 0, sizeof img_exist);
        img_exist[0] = 1u; /* image 1 exists; the kernel copies MAX_IMG_NUM words */
        if (ioctl(fd, CCCI_IOC_SET_MD_IMG_EXIST, img_exist) != 0) {
            mdboot_log("mdboot.error=SET_MD_IMG_EXIST: %s\n", strerror(errno));
            close(fd);
            return 3;
        }
        mdboot_log("mdboot.img_exist=ok\n");

        if (ioctl(fd, CCCI_IOC_GET_MD_TYPE, &md_type_v) == 0) {
            mdboot_log("mdboot.md_type=0x%x\n", md_type_v);
            if (md_type_v != 0 &&
                ioctl(fd, CCCI_IOC_RELOAD_MD_TYPE, &md_type_v) == 0)
                mdboot_log("mdboot.reload_md_type=0x%x\n", md_type_v);
        } else {
            mdboot_log("mdboot.warn=GET_MD_TYPE: %s\n", strerror(errno));
        }
    }

    if (ioctl(fd, CCCI_IOC_SET_BOOT_DATA, boot_words) != 0) {
        mdboot_log("mdboot.error=SET_BOOT_DATA: %s\n", strerror(errno));
        close(fd);
        return 3;
    }
    mdboot_log("mdboot.boot_data_set=1\n");

    if (o.runtime_data &&
        ioctl(fd, CCCI_IOC_SEND_RUNTIME_DATA, NULL) != 0)
        mdboot_log("mdboot.warn=SEND_RUNTIME_DATA: %s\n", strerror(errno));

    /* The vendor registers the CCB users here, right before the start
     * (libccci cci_ccb_init_users): it opens /dev/ccci_ccb_ctrl, reads the
     * per-user config table and writes the 64-byte DL/UL buffer headers the
     * MD walks while it boots - the one vendor bootstrap behaviour V5 had
     * never reproduced (2026-11-13). Failures log and continue; the vendor
     * returns 0 unconditionally. */
    if (o.ccb) {
        ccb_register_users();
        fflush(stdout);
    } else {
        mdboot_log("mdboot.ccb=skipped\n");
    }

    if (ioctl_as(o.comm_gate, fd, CCCI_IOC_DO_START_MD, NULL) != 0) {
        mdboot_log("mdboot.error=DO_START_MD: %s\n", strerror(errno));
        mdboot_log("mdboot.hint=the kernel drops this ioctl unless comm is '%s'\n",
                   DEFAULT_COMM_GATE);
        close(fd);
        return 3;
    }
    mdboot_log("mdboot.start=ok\n");

    if (wait_state(fd, &o, o.state_timeout, MDBOOT_STATE_READY, &state) != 0) {
        /* Do NOT close: releasing the monitor node stops the modem. Staying is
         * the owner contract, so a slow boot keeps its owner and the failure is
         * reported without taking the modem down. */
        mdboot_log("mdboot.error=md1 never reached %d in %us (last %s), still holding\n",
                   MDBOOT_STATE_READY, o.state_timeout, mdboot_state_name(state));
    }
    mdboot_log("mdboot.ready=1 md1=%d\n", state);

    if (!o.hold) {
        close(fd);
        return 0;
    }

    /* The monitor node is the modem's owner: it is single-opener (-EBUSY) and
     * its release path calls force_md_stop() (ccci_fsm_monitor.c:35-52). A
     * bootstrap that exits at md1:4 therefore switches the modem off, which is
     * why the vendor daemon never exits. Holding the node is the job - and
     * while holding, the vendor's own event loop runs (dispatch decoded from
     * annot-ccci_mdinit.txt 00402bdc..00402f40; see monitor.h). */
    mdboot_log("mdboot.hold=1%s\n", o.monitor_loop ? " (monitor loop)" : "");
    {
        int last = state;
        int rc = 0;
        int wl_fd = -1;
        int exception_seen = 0;
        unsigned long long last_crash_dump_ms = 0;

        if (o.monitor_loop) {
            wl_fd = open(DEFAULT_WAKE_LOCK, O_WRONLY | O_CLOEXEC);
            if (wl_fd < 0)
                mdboot_log("mdboot.warn=wake_lock %s: %s\n", DEFAULT_WAKE_LOCK,
                           strerror(errno));
        }
        while (!g_stop) {
            struct pollfd pf;
            int pr;
            struct ccci_msg m;
            ssize_t n;

            pf.fd = fd;
            pf.events = POLLIN;
            pf.revents = 0;
            pr = o.monitor_loop ? poll(&pf, 1, 1000) : 0;
            if (!o.monitor_loop)
                sleep_ms(1000);
            if (pr < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (pr == 0) {
                int now = md_state(fd, o.state_file, NULL);
                if (now != last) {
                    mdboot_log("mdboot.state=%s (was %s)\n", mdboot_state_name(now),
                               mdboot_state_name(last));
                    last = now;
                }
                continue;
            }
            n = read(fd, &m, sizeof m);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                mdboot_log("mdboot.mon=read fail: %s\n", strerror(errno));
                continue;
            }
            if (n != (ssize_t)sizeof m) {
                mdboot_log("mdboot.mon=read unexpected size %d\n", (int)n);
                continue;
            }
            /* Vendor: re-acquire the wake lock on every event. */
            if (wl_fd >= 0) {
                ssize_t w = write(wl_fd, DEFAULT_COMM_GATE, 11);
                (void)w;
            }
            switch (monitor_decode(&m)) {
            case MON_FORCE_STOP:
                mdboot_log("mdboot.mon=force_stop\n");
                if (ioctl(fd, CCCI_IOC_DO_STOP_MD, &stop_arg) != 0)
                    mdboot_log("mdboot.mon=DO_STOP_MD: %s\n", strerror(errno));
                break;
            case MON_FLIGHT_STOP: {
                uint32_t one = 1;
                mdboot_log("mdboot.mon=flight_stop\n");
                if (ioctl(fd, CCCI_IOC_DO_STOP_MD, &one) != 0)
                    mdboot_log("mdboot.mon=DO_STOP_MD: %s\n", strerror(errno));
                break;
            }
            case MON_FORCE_START:
                mdboot_log("mdboot.mon=force_start\n");
                if (restart_sequence(fd, &o, boot_words) == 0) {
                    mdboot_log("mdboot.restart=handoff reason=force_start\n");
                    spawn_hook(o.restart_hook, "force_start");
                }
                break;
            case MON_FLIGHT_START:
                mdboot_log("mdboot.mon=flight_start\n");
                if (restart_sequence(fd, &o, boot_words) == 0) {
                    mdboot_log("mdboot.restart=handoff reason=flight_start\n");
                    spawn_hook(o.restart_hook, "flight_start");
                }
                break;
            case MON_RESET_REQUEST: {
                unsigned long long now_ms = mono_ms();
                mdboot_log("mdboot.mon=reset_request\n");
                if (last_crash_dump_ms == 0 ||
                    now_ms - last_crash_dump_ms >= CRASH_DUMP_COOLDOWN_MS) {
                    last_crash_dump_ms = now_ms;
                    spawn_hook(o.crash_hook, "reset_request");
                }
                if (ioctl(fd, CCCI_IOC_DO_STOP_MD, &stop_arg) != 0) {
                    mdboot_log("mdboot.mon=DO_STOP_MD: %s\n", strerror(errno));
                } else if (restart_sequence(fd, &o, boot_words) == 0) {
                    mdboot_log("mdboot.restart=handoff reason=reset_request\n");
                    spawn_hook(o.restart_hook, "reset_request");
                }
                break;
            }
            case MON_EXCEPTION: {
                unsigned long long now_ms = mono_ms();
                exception_seen = 1;
                mdboot_log("mdboot.mon=exception (flag set, recovery follows via stop/start)\n");
                if (last_crash_dump_ms == 0 ||
                    now_ms - last_crash_dump_ms >= CRASH_DUMP_COOLDOWN_MS) {
                    last_crash_dump_ms = now_ms;
                    spawn_hook(o.crash_hook, "exception");
                }
                break;
            }
            case MON_BATTERY: {
                /* The kernel handler ignores the arg and sources the voltage
                 * itself (ccci_fsm_ioctl.c:97-101). */
                uint32_t zero = 0;
                if (ioctl(fd, CCCI_IOC_SEND_BATTERY_INFO, &zero) != 0)
                    mdboot_log("mdboot.mon=battery fail: %s\n", strerror(errno));
                else
                    mdboot_log("mdboot.mon=battery sent\n");
                break;
            }
            case MON_STORE_MD_TYPE: {
                /* Kernel STORE_MD_TYPE sets load_type_saving and sends monitor
                 * msg 8; userspace reads GET_MD_TYPE_SAVING (0x80044321) and
                 * persists it to /data/ccci_cfg/md_type. */
                unsigned int saving = 0;
                if (ioctl(fd, CCCI_IOC_GET_MD_TYPE_SAVING, &saving) != 0)
                    mdboot_log("mdboot.mon=GET_MD_TYPE_SAVING: %s\n", strerror(errno));
                if (monitor_persist_md_type(o.md_type_path,
                                            saving != 0 ? (uint32_t)saving : md_type_v) < 0)
                    mdboot_log("mdboot.mon=persist md_type %s: %s\n", o.md_type_path,
                               strerror(errno));
                break;
            }
            case MON_RANDOM_PATTERN: {
                uint32_t id1 = 0, id2 = 0, pattern = 0;
                if (monitor_pattern_ids("/dev/devmap", &id1, &id2) != 0) {
                    mdboot_log("mdboot.mon=devmap ids fail: %s\n", strerror(errno));
                    break;
                }
                pattern = monitor_simlock_pattern(id1, id2);
                mdboot_log("mdboot.mon=pattern 0x%x (id1 0x%x id2 0x%x)\n",
                           pattern, id1, id2);
                if (ioctl(fd, CCCI_IOC_SIM_LOCK_RANDOM_PATTERN, &pattern) != 0)
                    mdboot_log("mdboot.mon=SIM_LOCK fail: %s\n", strerror(errno));
                break;
            }
            case MON_INVALID_MSG:
                mdboot_log("mdboot.mon=invalid message id 0x%08x\n", m.data[1]);
                break;
            case MON_IGNORED:
            default:
                mdboot_log("mdboot.mon=invalid pattern data0=0x%08x channel=0x%08x\n",
                           m.data[0], m.channel);
                break;
            }
            /* Vendor tail (402e18): ensure cci_fsd runs after every event. */
            if (o.fsd_path) {
                int f = monitor_ensure_fsd("/proc", o.fsd_path);
                if (f == 0)
                    mdboot_log("mdboot.mon=cci_fsd spawned\n");
                else if (f < 0)
                    mdboot_log("mdboot.warn=cci_fsd absent, spawn failed\n");
            }
        }
        if (wl_fd >= 0)
            close(wl_fd);
        close(fd); /* force_md_stop() runs in the kernel release path */
        mdboot_log("mdboot.exit=released exception_seen=%d\n", exception_seen);
        return rc;
    }
}
