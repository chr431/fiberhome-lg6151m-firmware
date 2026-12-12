/* v5wdog - the hardware watchdog feeder (mtk-wdt /dev/watchdog), in two stages.
 *
 * Boot stage - `v5wdog --boot-stage`, started by rcS as soon as /dev exists.
 * Until rcS returns there is no supervisor, no SSH and no v5wdog.svc, so one
 * line that blocks in an rc.d script is a box with no net but the mains
 * socket. This stage opens /dev/watchdog and kicks it while rcS runs, and
 * lets go when rcS exits (it asks the kernel for its parent's death) or when
 * its budget (180 s) is spent. It then closes the device WITHOUT the magic
 * character, which leaves the dog armed: a hung rcS is reset 31 s later,
 * Preloader spends one TRY, and the fourth TRY falls back to the peer slot
 * (ADR-0050). The kernel's watchdog device is single-open, and it keeps a
 * dog armed on a plain close when the driver reports WDIOF_MAGICCLOSE - both
 * read in the g26 core, and what the on-box drill showed.
 *
 * Supervised stage - v5wdog.svc, started by v5super after rcS. Takes the
 * device (retrying while the boot stage still holds it) and, every interval
 * (default 10 s), probes three liveness signals:
 *   1. v5super control socket (/run/v5/super.sock)
 *   2. v5netd status socket (/run/v5netd.sock)
 *   3. Dropbear SSH listener, on the port S40ssh serves (127.0.0.1:22 unless
 *      the operator moved it; /run/v5/ssh.port)
 * After the 120 s boot grace window, 3 consecutive failed intervals (30 s)
 * withhold kicks so hardware TOPRGU resets the SoC. On SIGTERM it writes the
 * magic close 'V' before closing, so a graceful stop or reboot disarms the
 * dog. Once uptime >= 600 s with all signals healthy, it resets
 * /data/v5/logs/panic-streak.
 *
 * What it decides also goes to the kernel log: this board gives mtk_wdt no
 * pretimeout interrupt, so a withheld kick is a bare reset with no panic
 * behind it, and the ramoops console is the one record that survives.
 *
 * Original code, MIT.
 */
#define _GNU_SOURCE
#include "wdog_core.h"
#include "lg_util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/watchdog.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define WDOG_TIMEOUT_SEC 31      /* mtk-wdt's maximum */

static volatile sig_atomic_t g_stop;
static const char *g_kmsg = "/dev/kmsg";

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* One record, two places: the supervisor's log (stderr) and the kernel log.
 * prio is a kernel log level (3 = err, 6 = info). The kernel log is the one
 * a watchdog reset leaves behind, in the ramoops console - so the lines that
 * explain a reset go in at 3, where the console loglevel lets them through. */
static void logmsg(int prio, const char *fmt, ...)
{
    char text[256];
    va_list ap;
    int n, fd, cut;

    va_start(ap, fmt);
    fprintf(stderr, "v5wdog: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);

    va_start(ap, fmt);
    n = vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (n < 0 || g_kmsg[0] == '\0') {
        return;
    }
    if (n >= (int)sizeof(text)) {
        n = (int)sizeof(text) - 1;
    }
    /* one kernel record per line: a message that carries a newline ends there */
    for (cut = 0; cut < n; cut++) {
        if (text[cut] == '\n') {
            n = cut;
            break;
        }
    }
    /* O_APPEND: the kernel log appends whatever the offset says, and a file
     * standing in for it (the host tests') must read the same way. */
    fd = open(g_kmsg, O_WRONLY | O_CLOEXEC | O_APPEND);
    if (fd < 0) {
        return;
    }
    (void)dprintf(fd, "<%d>v5wdog: %.*s\n", prio, n, text);
    close(fd);
}

static unsigned long long uptime_sec(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (unsigned long long)ts.tv_sec;
}

static int probe_unix_sock(const char *path)
{
    struct sockaddr_un sa;
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    int fd;
    int rc;

    if (path == NULL || path[0] == '\0' || strlen(path) >= sizeof(sa.sun_path)) {
        return 0;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return 0;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, strlen(path) + 1);
    rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    close(fd);
    return rc == 0 ? 1 : 0;
}

static int probe_tcp_local(int port)
{
    struct sockaddr_in sa;
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    int fd;
    int rc;

    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return 0;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    close(fd);
    return rc == 0 ? 1 : 0;
}

static void clear_panic_streak_file(const char *path)
{
    FILE *fp;
    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (access(path, F_OK) != 0) {
        return;
    }
    fp = fopen(path, "w");
    if (fp != NULL) {
        fputs("0\n", fp);
        fclose(fp);
        logmsg(6, "uptime >= %llus with healthy signals; cleared %s",
               (unsigned long long)WDOG_STABLE_SEC, path);
    }
}

/* Open the watchdog and ask for its longest timeout. Returns the fd, or -1. */
static int arm_device(const char *dev)
{
    int fd;
    int timeout = WDOG_TIMEOUT_SEC;

    fd = open(dev, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ioctl(fd, WDIOC_SETTIMEOUT, &timeout) == 0) {
        logmsg(6, "armed %s (timeout %d s)", dev, timeout);
    } else {
        logmsg(3, "armed %s (timeout unverified: %s)", dev, strerror(errno));
    }
    return fd;
}

/* rcS is this stage's parent: when it exits - finished, crashed or killed -
 * the kernel sends SIGTERM and sleep() returns early. The second test covers
 * a parent that died between the two calls. Returns 1 once rcS is gone. A
 * kernel that refuses the request keeps the stage on its budget alone: rcS's
 * exit then goes unnoticed, and the budget releases the dog into the next
 * stage's retry. */
static int parent_is_gone(void)
{
    pid_t parent = getppid();

    if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0) {
        logmsg(3, "boot stage: cannot follow rcS (%s); the budget alone ends this stage",
               strerror(errno));
    }
    return getppid() != parent;
}

/* Exit codes of the boot stage: 0 the handover (rcS finished), 3 the budget. */
static int run_boot_stage(const char *dev, int interval, unsigned long long budget)
{
    unsigned long long started, now, elapsed;
    int fd;

    if (parent_is_gone()) {
        /* rcS is already gone: nothing left to guard, and v5wdog.svc is next. */
        return 0;
    }
    fd = arm_device(dev);
    if (fd < 0) {
        logmsg(3, "boot stage: cannot arm %s (%s); rcS runs unguarded", dev, strerror(errno));
        return 0;
    }
    logmsg(6, "boot stage: rcS runs under the dog (interval %ds, budget %llus)",
           interval, budget);
    started = uptime_sec();
    while (!g_stop) {
        const char *reason = NULL;

        now = uptime_sec();
        elapsed = now >= started ? now - started : 0;
        if (wdog_boot_eval(elapsed, budget, &reason) == WDOG_BOOT_RELEASE) {
            logmsg(3, "boot stage: %s after %llus; releasing the dog, it stays armed",
                   reason, elapsed);
            close(fd); /* no magic close: an armed dog is what resets the hang */
            return 3;
        }
        (void)ioctl(fd, WDIOC_KEEPALIVE, 0);
        for (int s = 0; s < interval && !g_stop; s++) {
            sleep(1);
        }
    }
    logmsg(6, "boot stage: rcS finished; handing the dog over, it stays armed");
    close(fd); /* no magic close: v5wdog.svc takes an armed device */
    return 0;
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/watchdog";
    const char *super_sock = "/run/v5/super.sock";
    const char *netd_sock = "/run/v5netd.sock";
    const char *panic_streak = "/data/v5/logs/panic-streak";
    const char *ssh_port_file = "/run/v5/ssh.port";
    int ssh_port_default = 22;
    int ssh_port = 0;
    int interval = 0;
    int boot_stage = 0;
    unsigned long long budget = WDOG_BOOT_BUDGET_SEC;
    int fd = -1;
    int withheld = 0;
    struct wdog_state st;
    struct sigaction sa;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            dev = argv[++i];
        } else if (strcmp(argv[i], "--kmsg") == 0 && i + 1 < argc) {
            g_kmsg = argv[++i];
        } else if (strcmp(argv[i], "--boot-stage") == 0) {
            boot_stage = 1;
        } else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
            interval = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--budget") == 0 && i + 1 < argc) {
            budget = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--super-sock") == 0 && i + 1 < argc) {
            super_sock = argv[++i];
        } else if (strcmp(argv[i], "--netd-sock") == 0 && i + 1 < argc) {
            netd_sock = argv[++i];
        } else if (strcmp(argv[i], "--ssh-port") == 0 && i + 1 < argc) {
            ssh_port_default = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--ssh-port-file") == 0 && i + 1 < argc) {
            ssh_port_file = argv[++i];
        } else if (strcmp(argv[i], "--panic-streak") == 0 && i + 1 < argc) {
            panic_streak = argv[++i];
        }
    }
    if (interval < 1 || interval > 25) {
        interval = boot_stage ? WDOG_BOOT_INTERVAL_SEC : 10;
    }
    if (budget < 1 || budget > 3600) {
        budget = WDOG_BOOT_BUDGET_SEC;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    if (boot_stage) {
        return run_boot_stage(dev, interval, budget);
    }

    wdog_state_init(&st);

    /* The boot stage holds the device until rcS returns, and the kernel's
     * watchdog device is single-open: a refused first open is the handover
     * still in flight, so it is retried every interval instead of leaving
     * this stage a feeder without a dog. */
    if (dev[0] != '\0') {
        fd = arm_device(dev);
        if (fd < 0) {
            logmsg(3, "cannot open %s (%s); retrying every %ds", dev, strerror(errno), interval);
        }
    }

    while (!g_stop) {
        struct wdog_signals sig;
        int clear_panic = 0;
        int port;
        enum wdog_decision dec;
        unsigned long long up = uptime_sec();

        if (fd < 0 && dev[0] != '\0') {
            fd = arm_device(dev);
        }

        /* Where dropbear listens is S40ssh's to decide (ssh.conf); a probe
         * fixed to 22 withholds the dog on a box that serves another port. */
        port = lg_ssh_port(ssh_port_file, ssh_port_default);
        if (port != ssh_port) {
            logmsg(6, "ssh probe on port %d", port);
            ssh_port = port;
        }

        sig.super_ok = probe_unix_sock(super_sock);
        sig.netd_ok = probe_unix_sock(netd_sock);
        sig.ssh_ok = probe_tcp_local(ssh_port);

        dec = wdog_eval(&st, up, &sig, &clear_panic);
        if (clear_panic) {
            clear_panic_streak_file(panic_streak);
        }
        if (dec == WDOG_FEED) {
            if (withheld) {
                logmsg(6, "signals recovered; resuming watchdog kicks");
                withheld = 0;
            }
            if (fd >= 0) {
                (void)ioctl(fd, WDIOC_KEEPALIVE, 0);
            }
        } else {
            if (!withheld) {
                logmsg(3, "critical signal failed (super=%d netd=%d ssh=%d, streak=%d); "
                       "withholding watchdog kick",
                       sig.super_ok, sig.netd_ok, sig.ssh_ok, st.fail_streak);
                withheld = 1;
            }
        }
        for (int s = 0; s < interval && !g_stop; s++) {
            sleep(1);
            /* the handover's other half: take the device as soon as the boot
             * stage lets go, not a whole interval later */
            if (fd < 0 && dev[0] != '\0' && !g_stop) {
                fd = arm_device(dev);
            }
        }
    }

    if (fd >= 0) {
        /* Magic close so a graceful reboot/stop disarms mtk-wdt cleanly. */
        if (write(fd, "V", 1) < 0) {
            /* best effort */
        }
        close(fd);
    }
    return 0;
}
