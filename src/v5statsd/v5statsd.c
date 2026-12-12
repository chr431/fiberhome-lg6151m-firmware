/* v5statsd - the statistics reader plane: samples kernel counters, answers
 * queries over its own socket.
 *
 * Why a daemon and not a fact: ADR-0035 rule 4. A fact value is bounded to 192
 * bytes (v5state.h) and a week per device is three orders of magnitude past
 * that, so the answer is a document this plane assembles on demand - the same
 * conclusion v5qos reached for its per-device verdict, one level further: the
 * reader *is* the API, not a copy of one.
 *
 * What it counts: the egress interfaces' rx/tx bytes (down/up) from sysfs, and
 * the per-client counters of the nft sets clients4_up / clients4_down. Both are
 * kernel counters, both reset when their owner reloads a ruleset, so the delta
 * rule here is the only thing standing between a reload and a page that claims
 * a month of traffic happened in one minute.
 *
 * What it never does: write a counter it did not read. A missing nft, a missing
 * sysfs attribute or a full /data costs a log line and an ok=false STATUS, not
 * the process - the plane must be able to say "I cannot see" after the disk
 * filled, which is exactly when somebody is looking.
 *
 * The socket is the tree's house protocol (v5netd's STATUS, read by v5webd's
 * up_unix_json): a request line, then "OK <len>\n" and <len> bytes of JSON, or
 * "ERR <reason>\n" and close. It is created only after the first sample, so a
 * connect means "ready" (ADR-0036 probes by connect, not by stat).
 */
#define _GNU_SOURCE
#include "stats_core.h"
#include "lg_ipc.h"
#include "lg_json.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <linux/netlink.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SOL_NETLINK
#define SOL_NETLINK 270
#endif
#ifndef NETLINK_ADD_MEMBERSHIP
#define NETLINK_ADD_MEMBERSHIP 1
#endif
#ifndef NFNLGRP_CONNTRACK_DESTROY
#define NFNLGRP_CONNTRACK_DESTROY 3
#endif
#ifndef NFNETLINK_V0
#define NFNETLINK_V0 0
#endif

#define STATS_CT_DEFAULT_SUBNETS "192.168.9.0/24@192.168.9.1,192.168.10.0/24@192.168.10.1"
#define STATS_CT_ACCT_SYSCTL "/proc/sys/net/netfilter/nf_conntrack_acct"
#define STATS_CT_RCVBUF (512 * 1024)
#define STATS_CT_NLBUF 32768

#define STATS_SAMPLE_MIN_S 5
#define STATS_SAMPLE_MAX_S 3600
/* A periodic write, not a cadence of its own: the hour rollover and SIGTERM
 * flush too, so the store is never more than five minutes behind. */
#define STATS_FLUSH_S 300
#define STATS_REQUEST_MAX 512
#define STATS_REQUEST_WAIT_MS 1000
#define STATS_NFT_OUT_MAX (192 * 1024)
#define STATS_LABEL_TEXT_MAX (96 * 1024) /* the largest of the three label files */
#define STATS_BACKLOG 16

struct daemon {
    const char *stats_dir;
    const char *socket_path;
    const char *beat;
    const char *lease_file;   /* dnsmasq's v4 leases: a client's own hostname */
    const char *dhcp_conf;    /* its config: the devices the config named itself */
    const char *arp_file;     /* neighbour table: the MAC that answers for an IP */
    const char *nft;
    const char *egress;
    const char *sysfs_net;
    const char *log_socket;
    const char *device_source;
    const char *client_subnets;
    unsigned interval_s;
    unsigned top_devices;

    struct stats_delta_state last;
    struct stats_accum accum;
    struct stats_sample sample; /* the last reading: STATUS's key counts */
    struct stats_labels *labels;
    struct stats_ct_tracker *ct;
    char *answer;               /* STATS_ANSWER_MAX, one request at a time */
    char *nft_out;
    char *label_text;           /* one buffer: the three files are read in turn */

    unsigned long long samples;
    unsigned long long resets;
    long long last_sample_mono;
    long long last_flush_mono;
    int listen_fd;
    int ct_event_fd;
    int ct_active;
    int ok;
    char error[160];

    int warned_nft;
    int warned_ct;
    int warned_egress;
    int warned_beat;
    int warned_clock;
    long long last_beat_mono;
    int warned_store;
    int warned_socket;
    int warned_leases;
    int warned_hosts;
    int warned_arp;
    int logged_flush;
};

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s run [options]\n"
            "  samples kernel counters and answers queries over a UNIX socket\n"
            "options:\n"
            "  --stats-dir DIR      store, one TSV per UTC month (default /data/v5/stats)\n"
            "  --socket PATH        query socket (default /run/v5/stats.sock)\n"
            "  --beat PATH          liveness file, touched every sample\n"
            "                       (default /run/v5/stats.beat)\n"
            "  --lease-file PATH    dnsmasq's v4 leases: a client's hostname\n"
            "                       (default /data/v5/dnsmasq.leases)\n"
            "  --dhcp-conf PATH     dnsmasq config: the devices it named itself\n"
            "                       (default /data/v5/dnsmasq.conf)\n"
            "  --arp-file PATH      neighbour table: MAC for an address\n"
            "                       (default /proc/net/arp)\n"
            "  --nft PATH           nft binary (default /usr/sbin/nft)\n"
            "  --egress LIST        egress interfaces, comma separated\n"
            "                       (default eth1,wwan0)\n"
            "  --sysfs-net DIR      net class directory (default /sys/class/net)\n"
            "  --log-socket PATH    v5logd socket (default /run/v5/log.sock)\n"
            "  --device-source SRC  auto|conntrack|nft (default auto)\n"
            "  --client-subnets S   CIDR@router list for conntrack device counters\n"
            "  --interval-s N       sampling cadence, %d..%d (default 60)\n"
            "  --top-devices N      device series in an answer; the rest is \"other\"\n"
            "                       (default 12)\n"
            "  --version            print the version\n"
            "verbs on the socket: STATUS, QUERY range=week|month by=egress|device, PING\n",
            argv0, STATS_SAMPLE_MIN_S, STATS_SAMPLE_MAX_S);
}

static void log_msg(struct daemon *d, const char *level, const char *fmt, ...)
{
    char msg[512];
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (d->log_socket != NULL && d->log_socket[0] != '\0' &&
        lg_log_line(d->log_socket, "v5statsd", level, msg, 300) == 0) {
        return;
    }
    /* No bus (or nobody listening): the line goes to stderr, never stdout -
     * run mode's stdout is not a log. */
    fprintf(stderr, "v5statsd: %s: %s\n", level, msg);
}

/* One line per failure, not one per tick: a box with no nft would otherwise
 * write a line every interval until the log filesystem filled. */
static void warn_once(struct daemon *d, int *flag, const char *fmt, ...)
{
    char msg[320];
    va_list ap;

    if (*flag != 0) {
        return;
    }
    *flag = 1;
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    log_msg(d, "warn", "%s", msg);
}

static void warn_clear(struct daemon *d, int *flag, const char *what)
{
    if (*flag != 0) {
        *flag = 0;
        log_msg(d, "info", "recovered: %s", what);
    }
}

static void append_why(char *why, size_t cap, const char *fmt, ...)
{
    size_t used = strlen(why);
    va_list ap;

    if (used != 0) {
        if (used + 2 >= cap) {
            return;
        }
        why[used++] = ';';
        why[used++] = ' ';
        why[used] = '\0';
    }
    va_start(ap, fmt);
    (void)vsnprintf(why + used, cap - used, fmt, ap);
    va_end(ap);
}

static int read_u64(const char *path, unsigned long long *out)
{
    char buf[32];
    char *end = NULL;
    unsigned long long v;

    if (lg_read_file(path, buf, sizeof(buf), NULL) != 0) {
        return -1;
    }
    errno = 0;
    v = strtoull(buf, &end, 10);
    if (end == buf || errno != 0) {
        return -1;
    }
    *out = v;
    return 0;
}

/* Bounded fork/exec/read of a tool's whole stdout. lg_spawn_capture_rc stops at
 * the first line break by design (its callers judge one-line JSON); nft -j is
 * one line today, and a counters read that silently lost everything after the
 * first break would report zero traffic on a box that is moving megabytes. */
static int run_capture(const char *const *argv, char *out, size_t outsz, int *rc)
{
    int fds[2];
    pid_t pid;
    size_t used = 0;
    int status = 0;

    if (rc != NULL) {
        *rc = -1;
    }
    out[0] = '\0';
    if (pipe(fds) != 0) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        (void)close(fds[0]);
        (void)close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        (void)close(fds[0]);
        (void)dup2(fds[1], STDOUT_FILENO);
        (void)close(fds[1]);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    (void)close(fds[1]);
    for (;;) {
        ssize_t n;

        if (used + 1 >= outsz) {
            break;
        }
        n = read(fds[0], out + used, outsz - used - 1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
    }
    (void)close(fds[0]);
    out[used] = '\0';
    (void)waitpid(pid, &status, 0);
    if (rc != NULL) {
        if (WIFEXITED(status)) {
            *rc = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            *rc = 128 + WTERMSIG(status);
        }
    }
    return 0;
}

/* One reading of the egress interfaces: down is rx_bytes, up is tx_bytes.
 * Returns how many configured interfaces had no counter (0 = all read). */
static size_t sample_egress(struct daemon *d, struct stats_sample *s)
{
    char list[256];
    char *save = NULL;
    char *tok;
    size_t missing = 0;

    (void)snprintf(list, sizeof(list), "%s", d->egress);
    for (tok = strtok_r(list, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        char path[512];
        unsigned long long rx = 0;
        unsigned long long tx = 0;

        while (*tok == ' ') {
            tok++;
        }
        if (*tok == '\0' || strlen(tok) >= STATS_KEY_MAX) {
            continue;
        }
        if (snprintf(path, sizeof(path), "%s/%s/statistics/rx_bytes", d->sysfs_net, tok) >=
            (int)sizeof(path)) {
            missing++;
            continue;
        }
        if (read_u64(path, &rx) != 0) {
            missing++;
            continue;
        }
        if (snprintf(path, sizeof(path), "%s/%s/statistics/tx_bytes", d->sysfs_net, tok) >=
            (int)sizeof(path)) {
            missing++;
            continue;
        }
        if (read_u64(path, &tx) != 0) {
            missing++;
            continue;
        }
        if (s->n_egress < STATS_MAX_KEYS) {
            struct stats_counter *c = &s->egress[s->n_egress++];

            memset(c, 0, sizeof(*c));
            (void)snprintf(c->key, sizeof(c->key), "%s", tok);
            c->up = tx;
            c->down = rx;
        }
    }
    return missing;
}

/* One reading of the per-client counters. The sets' kernel counters are
 * absolute, so the delta rule upstream is what turns them into traffic. */
static int sample_device(struct daemon *d, struct stats_sample *s)
{
    const char *argv[7];
    char err[128];
    int rc = 0;

    if (access(d->nft, X_OK) != 0) {
        append_why(d->error, sizeof(d->error), "nft %s: %s", d->nft, strerror(errno));
        return -1;
    }
    /* Text, not -j: the nft in this image is built without JSON support
     * ("JSON support not compiled-in" on the box, 2026-11-22), and the text
     * rendering is what the parser reads. */
    argv[0] = d->nft;
    argv[1] = "list";
    argv[2] = "table";
    argv[3] = "inet";
    argv[4] = "v5";
    argv[5] = NULL;
    argv[6] = NULL;
    if (run_capture(argv, d->nft_out, STATS_NFT_OUT_MAX, &rc) != 0) {
        append_why(d->error, sizeof(d->error), "nft: cannot run %s", d->nft);
        return -1;
    }
    if (rc != 0) {
        /* nft exits non-zero for "no such table", which is a box before its
         * first ruleset: zero counters read, not a crash. */
        append_why(d->error, sizeof(d->error), "nft list: exit %d", rc);
        return -1;
    }
    if (stats_parse_nft_text(d->nft_out, s, err, sizeof(err)) != 0) {
        append_why(d->error, sizeof(d->error), "%s", err);
        return -1;
    }
    return 0;
}

static int ct_acct_enabled(void)
{
    char buf[32];

    if (lg_read_file(STATS_CT_ACCT_SYSCTL, buf, sizeof(buf), NULL) != 0) {
        return 0;
    }
    return buf[0] == '1';
}

static int want_conntrack(const struct daemon *d)
{
    if (strcmp(d->device_source, "conntrack") == 0) {
        return 1;
    }
    if (strcmp(d->device_source, "nft") == 0) {
        return 0;
    }
    return ct_acct_enabled();
}

static void close_ct_event(struct daemon *d)
{
    if (d->ct_event_fd >= 0) {
        (void)close(d->ct_event_fd);
        d->ct_event_fd = -1;
    }
}

static int ensure_ct_event(struct daemon *d)
{
    struct sockaddr_nl sa;
    int rcvbuf = STATS_CT_RCVBUF;
    int grp = NFNLGRP_CONNTRACK_DESTROY;
    int fd;

    if (d->ct_event_fd >= 0) {
        return 0;
    }
    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_NETFILTER);
    if (fd < 0) {
        append_why(d->error, sizeof(d->error), "ctnetlink socket: %s", strerror(errno));
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        append_why(d->error, sizeof(d->error), "ctnetlink bind: %s", strerror(errno));
        (void)close(fd);
        return -1;
    }
    if (setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &grp, sizeof(grp)) != 0) {
        append_why(d->error, sizeof(d->error), "ctnetlink membership: %s", strerror(errno));
        (void)close(fd);
        return -1;
    }
    d->ct_event_fd = fd;
    return 0;
}

static void handle_ct_msg(struct daemon *d, const struct nlmsghdr *nlh, size_t rem,
                          int from_dump)
{
    struct stats_ct_event ev;
    uint32_t client_ip = 0;
    uint64_t up = 0;
    uint64_t down = 0;

    if (stats_ct_parse_nlmsg(nlh, rem, &ev) != 1) {
        return;
    }
    if (stats_ct_classify(d->ct->subnets, d->ct->n_subnets,
                          ev.orig_src, ev.orig_dst, ev.reply_src, ev.reply_dst,
                          ev.orig_bytes, ev.reply_bytes,
                          &client_ip, &up, &down) != 1) {
        return;
    }
    if (from_dump) {
        if (!ev.is_delete) {
            stats_ct_on_dump(d->ct, ev.id, client_ip, up, down);
        }
    } else if (ev.is_delete) {
        stats_ct_on_destroy(d->ct, ev.id, client_ip, up, down);
    }
}

static void drain_ct_events(struct daemon *d)
{
    uint8_t buf[STATS_CT_NLBUF];

    if (d->ct_event_fd < 0) {
        return;
    }
    for (;;) {
        ssize_t n = recv(d->ct_event_fd, buf, sizeof(buf), 0);
        size_t rem;
        const struct nlmsghdr *nlh;

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == ENOBUFS) {
                warn_once(d, &d->warned_ct, "ctnetlink event buffer overflow (ENOBUFS)");
                continue;
            }
            warn_once(d, &d->warned_ct, "ctnetlink event recv: %s", strerror(errno));
            close_ct_event(d);
            break;
        }
        if (n == 0) {
            break;
        }
        rem = (size_t)n;
        for (nlh = (const struct nlmsghdr *)buf; NLMSG_OK(nlh, rem);
             nlh = NLMSG_NEXT(nlh, rem)) {
            handle_ct_msg(d, nlh, rem, 0);
        }
    }
}

static int sample_device_ct(struct daemon *d)
{
    struct {
        struct nlmsghdr nlh;
        struct nfgenmsg nfg;
    } req;
    struct sockaddr_nl sa;
    struct timeval tv;
    int rcvbuf = STATS_CT_RCVBUF;
    int fd;
    int done = 0;
    uint8_t buf[STATS_CT_NLBUF];

    if (ensure_ct_event(d) != 0) {
        return -1;
    }
    drain_ct_events(d);

    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
    if (fd < 0) {
        append_why(d->error, sizeof(d->error), "ctnetlink dump socket: %s", strerror(errno));
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        append_why(d->error, sizeof(d->error), "ctnetlink dump bind: %s", strerror(errno));
        (void)close(fd);
        return -1;
    }
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = sizeof(req);
    req.nlh.nlmsg_type = (uint16_t)((NFNL_SUBSYS_CTNETLINK << 8) | IPCTNL_MSG_CT_GET);
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    req.nlh.nlmsg_seq = 1;
    req.nfg.nfgen_family = AF_INET;
    req.nfg.version = NFNETLINK_V0;
    if (send(fd, &req, sizeof(req), 0) != (ssize_t)sizeof(req)) {
        append_why(d->error, sizeof(d->error), "ctnetlink dump send: %s", strerror(errno));
        (void)close(fd);
        return -1;
    }

    stats_ct_begin_dump(d->ct);
    while (!done) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        size_t rem;
        const struct nlmsghdr *nlh;

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            append_why(d->error, sizeof(d->error), "ctnetlink dump recv: %s", strerror(errno));
            (void)close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        rem = (size_t)n;
        for (nlh = (const struct nlmsghdr *)buf; NLMSG_OK(nlh, rem);
             nlh = NLMSG_NEXT(nlh, rem)) {
            if (nlh->nlmsg_type == NLMSG_DONE) {
                done = 1;
                break;
            }
            if (nlh->nlmsg_type == NLMSG_ERROR) {
                struct nlmsgerr nerr;
                if (nlh->nlmsg_len >= NLMSG_HDRLEN + sizeof(nerr)) {
                    memcpy(&nerr, (const uint8_t *)nlh + NLMSG_HDRLEN, sizeof(nerr));
                    if (nerr.error != 0) {
                        append_why(d->error, sizeof(d->error), "ctnetlink dump err=%d",
                                   nerr.error);
                        (void)close(fd);
                        return -1;
                    }
                }
                continue;
            }
            handle_ct_msg(d, nlh, rem, 1);
        }
    }
    (void)close(fd);
    stats_ct_end_dump(d->ct);
    return 0;
}

static void touch_beat(struct daemon *d)
{
    int fd;

    if (d->beat == NULL || d->beat[0] == '\0') {
        return;
    }
    fd = open(d->beat, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) {
        warn_once(d, &d->warned_beat, "cannot touch %s: %s", d->beat, strerror(errno));
        return;
    }
    (void)close(fd);
    d->last_beat_mono = lg_mono_ms();
    if (utimensat(AT_FDCWD, d->beat, NULL, 0) != 0) {
        warn_once(d, &d->warned_beat, "cannot stamp %s: %s", d->beat, strerror(errno));
        return;
    }
    warn_clear(d, &d->warned_beat, "beat file");
}

static void flush_store(struct daemon *d)
{
    char err[192];
    size_t rows = 0;

    if (stats_tsv_flush(d->stats_dir, &d->accum, &rows, err, sizeof(err)) != 0) {
        warn_once(d, &d->warned_store, "store: %s", err);
        return;
    }
    warn_clear(d, &d->warned_store, "store");
    d->last_flush_mono = lg_mono_ms();
    /* Once, not every five minutes: a line per flush is 288 lines a day in a
     * log whose job is to show transitions, and a store that quietly stopped
     * writing would still look busy in it. Failures keep their own line. */
    if (rows > 0 && d->logged_flush == 0) {
        d->logged_flush = 1;
        log_msg(d, "info", "store: first flush wrote %zu rows for hour=%lld", rows,
                d->accum.hour);
    }
}

static void tick(struct daemon *d)
{
    struct stats_sample now;
    struct stats_sample delta;
    unsigned long long resets_before = d->resets;
    long long hour;
    size_t missing = 0;
    char why[160] = "";

    int use_ct = want_conntrack(d);
    int dev_ok = 0;

    memset(&now, 0, sizeof(now));
    d->error[0] = '\0';
    missing = sample_egress(d, &now);
    if (missing > 0) {
        append_why(why, sizeof(why), "no counter for %zu egress interface(s)", missing);
        warn_once(d, &d->warned_egress, "%s under %s (is the interface up?)", d->egress,
                  d->sysfs_net);
    } else {
        warn_clear(d, &d->warned_egress, "egress counters");
    }
    if (use_ct) {
        if (sample_device_ct(d) == 0) {
            stats_ct_export(d->ct, &now);
            d->ct_active = 1;
            dev_ok = 1;
            warn_clear(d, &d->warned_ct, "ctnetlink counters");
        } else {
            append_why(why, sizeof(why), "%s", d->error);
            warn_once(d, &d->warned_ct, "device counters: %s", d->error);
        }
    } else {
        close_ct_event(d);
        d->ct_active = 0;
        if (sample_device(d, &now) == 0) {
            dev_ok = 1;
            warn_clear(d, &d->warned_nft, "nft counters");
        } else {
            append_why(why, sizeof(why), "%s", d->error);
            warn_once(d, &d->warned_nft, "device counters: %s", d->error);
        }
    }
    (void)snprintf(d->error, sizeof(d->error), "%s", why);
    d->ok = (why[0] == '\0');

    (void)stats_delta(&d->last, &now, &delta, &d->resets);
    if (use_ct && dev_ok) {
        stats_ct_consume_delta(d->ct, &delta);
    }
    if (d->resets != resets_before) {
        log_msg(d, "info", "counter reset seen: resets=%llu (a ruleset or driver reload)",
                d->resets);
    }
    d->sample = now;
    /* The clock is epoch-0 for the first minute of a boot (v5timed steps it
     * when NTP answers). A row stamped 1970 is not history - it is a lie the
     * storage budget would keep for a month - so the store waits for a real
     * clock, the liveness stamp does not. */
    if ((long long)time(NULL) < (long long)STATS_CLOCK_FLOOR) {
        warn_once(d, &d->warned_clock,
                  "clock unreal: samples are not stored until it is set");
        d->samples++;
        d->last_sample_mono = lg_mono_ms();
        touch_beat(d);
        return;
    }
    warn_clear(d, &d->warned_clock, "clock");
    hour = stats_hour_epoch((long long)time(NULL));
    if (d->accum.hour != hour) {
        /* The pending rows belong to the hour they were sampled in: flush them
         * tagged with that hour before the new hour starts accumulating. */
        flush_store(d);
        d->accum.hour = hour;
    }
    stats_accum_add(&d->accum, &delta);
    d->samples++;
    d->last_sample_mono = lg_mono_ms();
    touch_beat(d);
    if (d->last_flush_mono == 0 || d->last_sample_mono - d->last_flush_mono >= STATS_FLUSH_S * 1000) {
        flush_store(d);
    }
}

/* One label file. An absent file is not an error - a box whose clients all
 * hold static addresses has no leases, and the neighbours still name it - so
 * the lease file is read quietly and the two files that describe the running
 * config warn once, because a box that lost its dhcp.conf silently loses
 * every name it ever had. */
static void read_label_file(struct daemon *d, const char *path, int *warned,
                            void (*parse)(struct stats_labels *, const char *, size_t),
                            int quiet)
{
    size_t len = 0;

    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (lg_read_file(path, d->label_text, STATS_LABEL_TEXT_MAX, &len) != 0) {
        if (!quiet) {
            warn_once(d, warned, "cannot read %s: %s (that label source is missing)",
                      path, strerror(errno));
        }
        return;
    }
    warn_clear(d, warned, path);
    parse(d->labels, d->label_text, len);
}

/* All three, in the order the chain reads them. */
static void read_labels(struct daemon *d)
{
    stats_labels_reset(d->labels);
    read_label_file(d, d->lease_file, &d->warned_leases, stats_leases_parse, 1);
    read_label_file(d, d->dhcp_conf, &d->warned_hosts, stats_hosts_parse, 0);
    read_label_file(d, d->arp_file, &d->warned_arp, stats_arp_parse, 0);
}

static int parse_range(const char *text, enum stats_range *out)
{
    if (strcmp(text, "week") == 0) {
        *out = STATS_RANGE_WEEK;
        return 0;
    }
    if (strcmp(text, "month") == 0) {
        *out = STATS_RANGE_MONTH;
        return 0;
    }
    return -1;
}

static int parse_by(const char *text, enum stats_by *out)
{
    if (strcmp(text, "egress") == 0) {
        *out = STATS_BY_EGRESS;
        return 0;
    }
    if (strcmp(text, "device") == 0) {
        *out = STATS_BY_DEVICE;
        return 0;
    }
    return -1;
}

/* "QUERY range=month by=device" -> one stats_query. A parameter this plane does
 * not know is refused rather than ignored: a page that silently shows week when
 * the operator asked for month is wrong in a way nobody can see. */
static int query_answer(struct daemon *d, const char *params, char *out, size_t outsz,
                        char *err, size_t errsz)
{
    struct stats_query q;
    char buf[STATS_REQUEST_MAX];
    const char *params_text = params == NULL ? "" : params;
    char *save = NULL;
    char *tok;

    memset(&q, 0, sizeof(q));
    q.stats_dir = d->stats_dir;
    q.range = STATS_RANGE_WEEK;
    q.by = STATS_BY_EGRESS;
    q.top = d->top_devices;
    q.egress_order = d->egress;
    q.now_hour = stats_hour_epoch((long long)time(NULL));
    /* The hour the window ends at comes from the second-granularity clock the
     * store is bucketed in; freshness needs the millisecond the answer was
     * assembled, which is what a page stamps "as of". */
    q.as_of_ms = (long long)lg_now_ms();
    if (strlen(params_text) >= sizeof(buf)) {
        (void)snprintf(err, errsz, "request too long");
        return -1;
    }
    memcpy(buf, params_text, strlen(params_text) + 1);
    for (tok = strtok_r(buf, " ", &save); tok != NULL; tok = strtok_r(NULL, " ", &save)) {
        char *eq = strchr(tok, '=');

        if (eq == NULL) {
            (void)snprintf(err, errsz, "bad parameter %.32s", tok);
            return -1;
        }
        *eq = '\0';
        if (strcmp(tok, "range") == 0) {
            if (parse_range(eq + 1, &q.range) != 0) {
                (void)snprintf(err, errsz, "bad range %.16s", eq + 1);
                return -1;
            }
        } else if (strcmp(tok, "by") == 0) {
            if (parse_by(eq + 1, &q.by) != 0) {
                (void)snprintf(err, errsz, "bad by %.16s", eq + 1);
                return -1;
            }
        } else {
            (void)snprintf(err, errsz, "unknown parameter %.32s", tok);
            return -1;
        }
    }
    q.labels = d->labels;
    if (q.by == STATS_BY_DEVICE) {
        /* Labels are read at query time, not at sample time: a device renamed
         * an hour ago must show its new name for the whole window, which is
         * what a reader is for. */
        read_labels(d);
    }
    if (stats_query_json(&q, out, outsz, err, errsz) != 0) {
        return -1;
    }
    return 0;
}

static int status_answer(struct daemon *d, char *out, size_t outsz)
{
    struct lg_buf b;
    char names[STATS_MAX_FILES][32];
    size_t n = 0;
    long long age = 0;
    int rc = -1;

    if (d->last_sample_mono != 0) {
        age = ((long long)lg_mono_ms() - d->last_sample_mono) / 1000;
    }
    if (age < 0) {
        age = 0;
    }
    (void)stats_store_files(d->stats_dir, names, STATS_MAX_FILES, &n);
    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":\"v5.stats.status.v1\",\"ok\":");
    lg_buf_puts(&b, d->ok ? "true" : "false");
    if (!d->ok) {
        lg_buf_puts(&b, ",\"error\":");
        lg_buf_put_json_string(&b, d->error);
    }
    lg_buf_putf(&b, ",\"interval_s\":%u,\"samples\":%llu,\"last_sample_age_s\":%lld,\"resets\":%llu",
                d->interval_s, d->samples, age, d->resets);
    lg_buf_putf(&b, ",\"keys\":{\"egress\":%zu,\"device\":%zu},\"device_source\":\"%s\"",
                d->sample.n_egress, d->sample.n_device,
                d->ct_active ? "conntrack" : "nft");
    lg_buf_puts(&b, ",\"files\":[");
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            lg_buf_putc(&b, ',');
        }
        lg_buf_put_json_string(&b, names[i]);
    }
    lg_buf_puts(&b, "]}");
    if (!b.failed && b.len + 1 <= outsz) {
        memcpy(out, b.data, b.len);
        out[b.len] = '\0';
        rc = 0;
    }
    lg_buf_free(&b);
    return rc;
}

static void reply_err(int fd, const char *reason)
{
    char line[224];

    (void)snprintf(line, sizeof(line), "ERR %s\n", reason);
    (void)lg_write_all(fd, line, strlen(line));
}

/* "OK <len>\n" then exactly <len> bytes: the shape v5webd's up_unix_json and
 * v5ctl read. The body carries no trailing newline of its own. */
static void reply_json(int fd, const char *json)
{
    char head[64];
    size_t len = strlen(json);

    (void)snprintf(head, sizeof(head), "OK %zu\n", len);
    if (lg_write_all(fd, head, strlen(head)) != 0) {
        return;
    }
    (void)lg_write_all(fd, json, len);
}

static void serve_one(struct daemon *d)
{
    char req[STATS_REQUEST_MAX];
    char err[128];
    int fd;

    fd = accept4(d->listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
        return;
    }
    if (lg_recv_line(fd, req, sizeof(req), STATS_REQUEST_WAIT_MS) != 0) {
        reply_err(fd, "no request");
        (void)close(fd);
        return;
    }
    if (strcmp(req, "PING") == 0) {
        (void)lg_write_all(fd, "OK\n", 3);
    } else if (strcmp(req, "STATUS") == 0) {
        if (status_answer(d, d->answer, STATS_ANSWER_MAX) == 0) {
            reply_json(fd, d->answer);
        } else {
            reply_err(fd, "status too large");
        }
    } else if (strncmp(req, "QUERY", 5) == 0 && (req[5] == '\0' || req[5] == ' ')) {
        if (query_answer(d, req + 5, d->answer, STATS_ANSWER_MAX, err, sizeof(err)) == 0) {
            reply_json(fd, d->answer);
        } else {
            reply_err(fd, err);
        }
    } else {
        reply_err(fd, "unknown verb");
    }
    (void)close(fd);
}

/* A socket file left by a killed instance answers ECONNREFUSED on every
 * connect, so it must go; a live one belongs to another process and is left
 * alone (the supervisor's restart window can overlap two starts). */
static void clear_stale_socket(struct daemon *d)
{
    char err[128];

    if (d->socket_path == NULL || d->socket_path[0] == '\0') {
        return;
    }
    if (lg_unix_connect(d->socket_path, 100, err, sizeof(err)) >= 0) {
        warn_once(d, &d->warned_socket, "another instance answers on %s; leaving it", d->socket_path);
        return;
    }
    if (unlink(d->socket_path) != 0 && errno != ENOENT) {
        warn_once(d, &d->warned_socket, "cannot remove %s: %s", d->socket_path, strerror(errno));
    }
}

static void ensure_listener(struct daemon *d)
{
    char err[128];
    int fd;

    fd = lg_unix_listen(d->socket_path, STATS_BACKLOG, err, sizeof(err));
    if (fd < 0) {
        warn_once(d, &d->warned_socket, "listen %s: %s", d->socket_path, err);
        return;
    }
    d->listen_fd = fd;
    d->warned_socket = 0;
    log_msg(d, "info", "ready socket=%s stats=%s interval=%us top=%u", d->socket_path,
            d->stats_dir, d->interval_s, d->top_devices);
}

int main(int argc, char **argv)
{
    struct daemon d;
    struct sigaction sa;
    const char *command = "run";
    int argi = 1;

    memset(&d, 0, sizeof(d));
    d.stats_dir = "/data/v5/stats";
    d.socket_path = "/run/v5/stats.sock";
    d.beat = "/run/v5/stats.beat";
    d.lease_file = "/data/v5/dnsmasq.leases";
    d.dhcp_conf = "/data/v5/dnsmasq.conf";
    d.arp_file = "/proc/net/arp";
    d.nft = "/usr/sbin/nft";
    d.egress = "eth1,wwan0";
    d.sysfs_net = "/sys/class/net";
    d.log_socket = "/run/v5/log.sock";
    d.device_source = "auto";
    d.client_subnets = STATS_CT_DEFAULT_SUBNETS;
    d.interval_s = 60;
    d.top_devices = 12;
    d.listen_fd = -1;
    d.ct_event_fd = -1;

    if (argc > 1 && argv[1][0] != '-') {
        command = argv[1];
        argi = 2;
    }
    for (int i = argi; i < argc; i++) {
        const char *a = argv[i];

        if (strcmp(a, "--stats-dir") == 0 && i + 1 < argc) {
            d.stats_dir = argv[++i];
        } else if (strcmp(a, "--socket") == 0 && i + 1 < argc) {
            d.socket_path = argv[++i];
        } else if (strcmp(a, "--beat") == 0 && i + 1 < argc) {
            d.beat = argv[++i];
        } else if (strcmp(a, "--lease-file") == 0 && i + 1 < argc) {
            d.lease_file = argv[++i];
        } else if (strcmp(a, "--dhcp-conf") == 0 && i + 1 < argc) {
            d.dhcp_conf = argv[++i];
        } else if (strcmp(a, "--arp-file") == 0 && i + 1 < argc) {
            d.arp_file = argv[++i];
        } else if (strcmp(a, "--nft") == 0 && i + 1 < argc) {
            d.nft = argv[++i];
        } else if (strcmp(a, "--egress") == 0 && i + 1 < argc) {
            d.egress = argv[++i];
        } else if (strcmp(a, "--sysfs-net") == 0 && i + 1 < argc) {
            d.sysfs_net = argv[++i];
        } else if (strcmp(a, "--log-socket") == 0 && i + 1 < argc) {
            d.log_socket = argv[++i];
        } else if (strcmp(a, "--device-source") == 0 && i + 1 < argc) {
            const char *src = argv[++i];
            if (strcmp(src, "auto") != 0 && strcmp(src, "conntrack") != 0 &&
                strcmp(src, "nft") != 0) {
                fprintf(stderr, "v5statsd: invalid --device-source (auto|conntrack|nft)\n");
                return 2;
            }
            d.device_source = src;
        } else if (strcmp(a, "--client-subnets") == 0 && i + 1 < argc) {
            d.client_subnets = argv[++i];
        } else if (strcmp(a, "--interval-s") == 0 && i + 1 < argc) {
            unsigned long long v = 0;

            if (lg_parse_u64(argv[++i], &v) != 0 || v < STATS_SAMPLE_MIN_S ||
                v > STATS_SAMPLE_MAX_S) {
                fprintf(stderr, "v5statsd: invalid --interval-s (%d..%d)\n",
                        STATS_SAMPLE_MIN_S, STATS_SAMPLE_MAX_S);
                return 2;
            }
            d.interval_s = (unsigned)v;
        } else if (strcmp(a, "--top-devices") == 0 && i + 1 < argc) {
            unsigned long long v = 0;

            if (lg_parse_u64(argv[++i], &v) != 0 || v < 1 || v > STATS_MAX_SERIES) {
                fprintf(stderr, "v5statsd: invalid --top-devices (1..%d)\n", STATS_MAX_SERIES);
                return 2;
            }
            d.top_devices = (unsigned)v;
        } else if (strcmp(a, "--version") == 0) {
            puts("v5statsd 0.1.0 (statistics reader)");
            return 0;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5statsd: unknown argument %s\n", a);
            return 2;
        }
    }
    if (strcmp(command, "version") == 0) {
        puts("v5statsd 0.1.0 (statistics reader)");
        return 0;
    }
    if (strcmp(command, "run") != 0) {
        fprintf(stderr, "v5statsd: unknown command %s\n", command);
        usage(argv[0]);
        return 2;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    d.labels = calloc(1, sizeof(*d.labels));
    d.ct = calloc(1, sizeof(*d.ct));
    d.answer = malloc(STATS_ANSWER_MAX);
    d.nft_out = malloc(STATS_NFT_OUT_MAX);
    d.label_text = malloc(STATS_LABEL_TEXT_MAX);
    if (d.labels == NULL || d.ct == NULL || d.answer == NULL || d.nft_out == NULL ||
        d.label_text == NULL) {
        fprintf(stderr, "v5statsd: out of memory\n");
        return 1;
    }
    {
        struct stats_ct_subnet subs[STATS_CT_MAX_SUBNETS];
        size_t nsubs = 0;
        if (stats_ct_parse_subnets(d.client_subnets, subs, STATS_CT_MAX_SUBNETS, &nsubs) != 0) {
            fprintf(stderr, "v5statsd: invalid --client-subnets %s\n", d.client_subnets);
            return 2;
        }
        stats_ct_tracker_init(d.ct, subs, nsubs);
    }
    clear_stale_socket(&d);
    log_msg(&d, "info",
            "start stats=%s socket=%s beat=%s leases=%s conf=%s arp=%s nft=%s egress=%s "
            "sysfs=%s device_source=%s interval=%us top=%u",
            d.stats_dir, d.socket_path, d.beat, d.lease_file, d.dhcp_conf, d.arp_file, d.nft,
            d.egress, d.sysfs_net, d.device_source, d.interval_s, d.top_devices);

    /* The first sample decides whether the socket may exist at all: a connect
     * is the readiness probe (ADR-0036), so it must not succeed on a plane that
     * has not looked yet. */
    tick(&d);
    ensure_listener(&d);

    while (!stop_requested) {
        struct pollfd pfds[2];
        nfds_t npfds = 0;
        int listen_idx = -1;
        int ct_idx = -1;
        long long now = (long long)lg_mono_ms();
        long long due = d.last_sample_mono + (long long)d.interval_s * 1000;
        /* The beat is stamped on its own 10 s cadence, not only per sample: a
         * measured sample at 60 s meant the file's mtime could be 1970 until
         * the next sample, and the health row read the clock step as 56 years
         * of silence (2026-11-22, the traffic plane's first boot). */
        long long beat_due = d.last_beat_mono + 10000;
        long long next = due < beat_due ? due : beat_due;
        int timeout = (int)(next - now);

        if (timeout < 0) {
            timeout = 0;
        }
        if (d.listen_fd >= 0) {
            listen_idx = (int)npfds;
            pfds[npfds].fd = d.listen_fd;
            pfds[npfds].events = POLLIN;
            pfds[npfds].revents = 0;
            npfds++;
        }
        if (d.ct_event_fd >= 0) {
            ct_idx = (int)npfds;
            pfds[npfds].fd = d.ct_event_fd;
            pfds[npfds].events = POLLIN;
            pfds[npfds].revents = 0;
            npfds++;
        }
        if (poll(npfds > 0 ? pfds : NULL, npfds, timeout) < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_msg(&d, "error", "poll: %s", strerror(errno));
            break;
        }
        if (ct_idx >= 0 && (pfds[ct_idx].revents & POLLIN) != 0) {
            drain_ct_events(&d);
        }
        if (ct_idx >= 0 && (pfds[ct_idx].revents & (POLLERR | POLLHUP)) != 0) {
            close_ct_event(&d);
        }
        if (listen_idx >= 0 && (pfds[listen_idx].revents & POLLIN) != 0) {
            serve_one(&d);
            continue; /* the next pass re-checks the sample deadline at once */
        }
        now = (long long)lg_mono_ms();
        if (now >= d.last_beat_mono + 10000) {
            touch_beat(&d);
        }
        if (now >= d.last_sample_mono + (long long)d.interval_s * 1000) {
            tick(&d);
            if (d.listen_fd < 0) {
                ensure_listener(&d);
            }
        }
    }

    flush_store(&d);
    close_ct_event(&d);
    if (d.listen_fd >= 0) {
        (void)close(d.listen_fd);
        (void)unlink(d.socket_path);
    }
    log_msg(&d, "info", "stopped samples=%llu", d.samples);
    free(d.labels);
    free(d.ct);
    free(d.answer);
    free(d.nft_out);
    free(d.label_text);
    return 0;
}
