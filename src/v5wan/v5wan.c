/* v5wan - multi-WAN policy and health probing.
 *
 * Probes uplinks, runs the failover state machine, and publishes the active
 * uplink as an atomic plan file. It never writes netlink: v5netd consumes the
 * plan (--wan-plan) and remains the single writer of routes and rules.
 * Original code, MIT.
 */
#define _GNU_SOURCE
#include "netjson.h"
#include "lg_util.h"
#include "wanplan.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define V5WAN_VERSION "0.1.0"
#define PLAN_MAX 8192

static char g_config_path[256] = "/etc/v5/wan.json";
static char g_plan_override[256] = "";
static volatile sig_atomic_t g_stop;

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

static unsigned long long now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)(ts.tv_nsec / 1000000);
}

static void logmsg(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "v5wan: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ---- probes ----------------------------------------------------------- */

static int probe_dns(const char *target, int timeout_ms)
{
    int fd;
    struct sockaddr_in sa;
    unsigned char q[96];
    size_t qlen = 0;
    struct pollfd pfd;
    ssize_t n;
    const char *name = "example.com";

    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return 0;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(53);
    if (inet_pton(AF_INET, target, &sa.sin_addr) != 1) {
        close(fd);
        return 0;
    }
    memset(q, 0, sizeof(q));
    q[0] = 0x5a;
    q[1] = 0x5a;
    q[2] = 0x01;    /* recursion desired */
    q[5] = 0x01;    /* qdcount = 1 */
    qlen = 12;
    {
        const char *p = name;
        while (*p != '\0') {
            const char *dot = strchr(p, '.');
            size_t len = dot != NULL ? (size_t)(dot - p) : strlen(p);
            if (len == 0 || len > 63 || qlen + len + 2 >= sizeof(q)) {
                close(fd);
                return 0;
            }
            q[qlen++] = (unsigned char)len;
            memcpy(q + qlen, p, len);
            qlen += len;
            p += len;
            if (*p == '.') {
                p++;
            }
        }
        q[qlen++] = 0;
        q[qlen++] = 0;
        q[qlen++] = 1;  /* type A */
        q[qlen++] = 0;
        q[qlen++] = 1;  /* class IN */
    }
    if (sendto(fd, q, qlen, 0, (struct sockaddr *)&sa, sizeof(sa)) != (ssize_t)qlen) {
        close(fd);
        return 0;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    if (poll(&pfd, 1, timeout_ms) <= 0) {
        close(fd);
        return 0;
    }
    n = recv(fd, q, sizeof(q), 0);
    close(fd);
    if (n < 12) {
        return 0;
    }
    return (q[0] == 0x5a && q[1] == 0x5a && (q[2] & 0x80) != 0) ? 1 : 0;
}

static int probe_tcp(const char *target, int port, int timeout_ms)
{
    int fd;
    struct sockaddr_in sa;
    struct pollfd pfd;
    int err = 0;
    socklen_t elen = sizeof(err);
    int rc;

    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return 0;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, target, &sa.sin_addr) != 1) {
        close(fd);
        return 0;
    }
    (void)fcntl(fd, F_SETFL, O_NONBLOCK);
    rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc != 0 && errno != EINPROGRESS) {
        close(fd);
        return 0;
    }
    pfd.fd = fd;
    pfd.events = POLLOUT;
    if (poll(&pfd, 1, timeout_ms) <= 0) {
        close(fd);
        return 0;
    }
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0) {
        close(fd);
        return 0;
    }
    close(fd);
    return err == 0 ? 1 : 0;
}

static int probe_icmp(const char *target, int timeout_ms)
{
    int fd;
    struct sockaddr_in sa;
    unsigned char pkt[64];
    size_t len = 20;   /* ip header filler for the checksum */
    struct pollfd pfd;
    int got = 0;

    fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMP);
    if (fd < 0) {
        return -2;  /* unsupported without CAP_NET_RAW */
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    if (inet_pton(AF_INET, target, &sa.sin_addr) != 1) {
        close(fd);
        return 0;
    }
    memset(pkt, 0, sizeof(pkt));
    pkt[len++] = 8;     /* echo request */
    pkt[len++] = 0;
    pkt[len++] = 0;
    pkt[len++] = 0;
    pkt[len++] = 0x12;
    pkt[len++] = 0x34;
    pkt[len++] = 0x00;
    pkt[len++] = 0x01;
    {
        unsigned sum = 0;
        for (size_t i = 20; i < len; i += 2) {
            sum += (unsigned)((pkt[i] << 8) | (i + 1 < len ? pkt[i + 1] : 0));
        }
        while (sum >> 16) {
            sum = (sum & 0xffff) + (sum >> 16);
        }
        sum = ~sum & 0xffff;
        pkt[22] = (unsigned char)(sum >> 8);
        pkt[23] = (unsigned char)(sum & 0xff);
    }
    if (sendto(fd, pkt + 20, len - 20, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return 0;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    if (poll(&pfd, 1, timeout_ms) > 0) {
        got = 1;
    }
    close(fd);
    return got;
}

static int probe_profile(const struct wan_profile *p, int verbose)
{
    for (size_t i = 0; i < p->probe.ntargets; i++) {
        const char *t = p->probe.targets[i];
        int ok;
        if (strcmp(p->probe.type, "dns") == 0) {
            ok = probe_dns(t, p->probe.timeout_ms);
        } else if (strcmp(p->probe.type, "tcp") == 0) {
            ok = probe_tcp(t, p->probe.port, p->probe.timeout_ms);
        } else {
            ok = probe_icmp(t, p->probe.timeout_ms);
            if (ok == -2) {
                if (verbose) {
                    logmsg("%s: icmp probe unsupported (no CAP_NET_RAW), treating as down",
                           p->name);
                }
                return 0;
            }
        }
        if (ok == 1) {
            return 1;
        }
    }
    return 0;
}

/* ---- plan output ------------------------------------------------------ */

static int write_atomic(const char *path, const char *data, char *err, size_t errsz)
{
    char dir[256];
    char tmp[300];
    const char *slash = strrchr(path, '/');
    size_t n;
    int fd;

    if (slash == NULL) {
        snprintf(err, errsz, "%s: needs an absolute path", path);
        return -1;
    }
    n = (size_t)(slash - path);
    if (n >= sizeof(dir)) {
        snprintf(err, errsz, "path too long");
        return -1;
    }
    memcpy(dir, path, n);
    dir[n] = '\0';
    if (lg_mkdir_p(dir, 0755) != 0) {
        snprintf(err, errsz, "%s: %s", dir, strerror(errno));
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        snprintf(err, errsz, "%s: %s", tmp, strerror(errno));
        return -1;
    }
    if (lg_write_all(fd, data, strlen(data)) != 0 || fsync(fd) != 0) {
        snprintf(err, errsz, "write %s: %s", tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, path) != 0) {
        snprintf(err, errsz, "rename %s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int plan_path(const struct wan_model *m, char *out, size_t outsz)
{
    snprintf(out, outsz, "%s", g_plan_override[0] != '\0' ? g_plan_override : m->plan_path);
    return 0;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s <command> [options]\n"
            "commands:\n"
            "  check              parse and validate the model\n"
            "  plan --active NAME render the routing plan for one profile (no probes)\n"
            "  probe              probe every profile once and print the result\n"
            "  run                probe, fail over, and publish the plan (--once for one round)\n"
            "  status             print the published plan\n"
            "  version            print version\n"
            "options:\n"
            "  --config PATH   WAN model (default /etc/v5/wan.json)\n"
            "  --plan PATH     override the plan output path\n"
            "  --active NAME   profile to treat as up for 'plan'\n"
            "  --once          single evaluation round for 'run'\n",
            argv0);
}

int main(int argc, char **argv)
{
    const char *command = "check";
    const char *active_name = NULL;
    struct wan_model m;
    struct wan_profile_state states[WAN_MAX_PROFILES];
    struct wan_decision decision;
    char *plan = NULL;
    char err[512];
    int argi = 1;
    int once = 0;

    if (argc > 1 && argv[1][0] != '-') {
        command = argv[1];
        argi = 2;
    }
    for (int i = argi; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            snprintf(g_config_path, sizeof(g_config_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--plan") == 0 && i + 1 < argc) {
            snprintf(g_plan_override, sizeof(g_plan_override), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--active") == 0 && i + 1 < argc) {
            active_name = argv[++i];
        } else if (strcmp(argv[i], "--once") == 0) {
            once = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5wan: unknown option %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }
    if (strcmp(command, "version") == 0) {
        printf("v5wan %s\n", V5WAN_VERSION);
        return 0;
    }
    if (strcmp(command, "help") == 0) {
        usage(argv[0]);
        return 0;
    }
    if (wan_parse_file(&m, g_config_path) != 0) {
        fprintf(stderr, "v5wan: %s\n", m.err);
        if (strcmp(command, "check") == 0) {
            printf("{\"schema\":\"v5.wan.check.v1\",\"ok\":false,\"error\":\"%.400s\"}\n", m.err);
        }
        return 2;
    }
    if (strcmp(command, "check") == 0) {
        char model_json[4096];
        if (wan_model_json(&m, model_json, sizeof(model_json)) != 0) {
            return 1;
        }
        fputs(model_json, stdout);
        return 0;
    }
    memset(states, 0, sizeof(states));
    memset(&decision, 0, sizeof(decision));
    decision.active = -1;
    plan = malloc(PLAN_MAX);
    if (plan == NULL) {
        return 1;
    }
    if (strcmp(command, "plan") == 0) {
        char ts[40];
        lg_iso8601(ts, sizeof(ts));
        if (active_name == NULL) {
            fprintf(stderr, "v5wan: plan needs --active NAME\n");
            free(plan);
            return 2;
        }
        for (size_t i = 0; i < m.nprofiles; i++) {
            if (strcmp(m.profiles[i].name, active_name) == 0) {
                decision.active = (int)i;
                states[i].up = 1;
                states[i].last_change_ms = now_ms();
                snprintf(decision.name, sizeof(decision.name), "%s", m.profiles[i].name);
                snprintf(decision.reason, sizeof(decision.reason), "%s forced up for plan",
                         m.profiles[i].name);
            }
        }
        if (decision.active < 0) {
            fprintf(stderr, "v5wan: no profile named %s\n", active_name);
            free(plan);
            return 2;
        }
        if (wan_plan_render(&m, &decision, states, ts, plan, PLAN_MAX) != 0) {
            fprintf(stderr, "v5wan: plan too large\n");
            free(plan);
            return 1;
        }
        fputs(plan, stdout);
        free(plan);
        return 0;
    }
    if (strcmp(command, "probe") == 0) {
        int reachable[WAN_MAX_PROFILES] = { 0 };
        char ts[40];
        lg_iso8601(ts, sizeof(ts));
        for (size_t i = 0; i < m.nprofiles; i++) {
            reachable[i] = probe_profile(&m.profiles[i], 1);
            printf("%s: %s (%s)\n", m.profiles[i].name, reachable[i] ? "reachable" : "unreachable",
                   m.profiles[i].probe.type);
        }
        free(plan);
        return 0;
    }
    if (strcmp(command, "status") == 0) {
        char path[256];
        FILE *fp;
        char buf[PLAN_MAX];
        size_t n;
        plan_path(&m, path, sizeof(path));
        fp = fopen(path, "r");
        if (fp == NULL) {
            fprintf(stderr, "v5wan: %s: %s\n", path, strerror(errno));
            free(plan);
            return 3;
        }
        n = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
        buf[n] = '\0';
        fputs(buf, stdout);
        free(plan);
        return 0;
    }
    if (strcmp(command, "run") == 0) {
        struct sigaction sa;
        int reachable[WAN_MAX_PROFILES] = { 0 };
        int ticks = 0;
        int last_written = -2;
        int min_interval = 5000;
        char path[256];

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_term;
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
        plan_path(&m, path, sizeof(path));
        for (size_t i = 0; i < m.nprofiles; i++) {
            if (m.profiles[i].probe.interval_ms < min_interval) {
                min_interval = m.profiles[i].probe.interval_ms;
            }
        }
        if (min_interval < 500) {
            min_interval = 500;
        }
        for (;;) {
            char ts[40];
            for (size_t i = 0; i < m.nprofiles; i++) {
                reachable[i] = probe_profile(&m.profiles[i], 0);
            }
            (void)wan_evaluate(&m, reachable, now_ms(), states, &decision);
            lg_iso8601(ts, sizeof(ts));
            if (decision.active != last_written || ticks % 12 == 0) {
                if (wan_plan_render(&m, &decision, states, ts, plan, PLAN_MAX) != 0) {
                    logmsg("plan too large");
                } else if (write_atomic(path, plan, err, sizeof(err)) != 0) {
                    logmsg("plan write: %s", err);
                } else {
                    logmsg("active=%s changed=%d reason=%s", decision.name[0] != '\0' ? decision.name : "none",
                           decision.changed, decision.reason);
                    last_written = decision.active;
                }
            }
            ticks++;
            if (once) {
                fputs(plan, stdout);
                break;
            }
            for (int slept = 0; slept < min_interval && !g_stop; slept += 100) {
                struct timespec ts_sleep = { 0, 100 * 1000 * 1000 };
                nanosleep(&ts_sleep, NULL);
            }
            if (g_stop) {
                break;
            }
        }
        free(plan);
        return 0;
    }
    fprintf(stderr, "v5wan: unknown command %s\n", command);
    usage(argv[0]);
    free(plan);
    return 2;
}
