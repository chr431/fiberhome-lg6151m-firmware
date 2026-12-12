/* v5netd - V5 network single writer.
 *
 * Reconciles interfaces, addresses, routes and rules from a declarative
 * JSON model over raw rtnetlink. It is the only process that writes those
 * objects; v5wan publishes intent as an atomic plan file and v5nft owns the
 * nftables ruleset. Original code, MIT.
 */
#define _GNU_SOURCE
#include "eth_heal.h"
#include "netjson.h"
#include "netmodel.h"
#include "nl.h"
#include "lg_util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <fcntl.h>
#include <linux/if_addr.h>
#include <linux/rtnetlink.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define V5NETD_VERSION "0.1.0"
#define MAX_CLIENTS 16
#define MAX_LINE 512
#define JSON_MAX 65536
/* One command per connection, and a connection that never sends one is
 * closed. A client that connects and then stops reading must not be able to
 * hold a slot - or, worse, to be mistaken for a resident instance by a health
 * row that only reads argv[0] (measured 2026-11-17 on the box). */
#define CLIENT_IDLE_MS 5000
#define CLIENT_IO_MS 2000
#define CLI_WAIT_MS 5000
/* ADR-0035 rule 2: every kernel-network writer - this daemon's two
 * identities and the sanctioned boot scripts - holds flock(2) on one lock
 * file, so a one-shot apply (a mode switch re-running S36wan's acquirer)
 * and the resident reconcile cannot interleave their writes. A held lock is
 * waited for, bounded: a live stuck holder fails this pass (the next tick
 * retries) rather than blocking the event loop forever. */
#define NET_LOCK_WAIT_MS 3000
#define NET_LOCK_WAIT_CLI_MS 10000

struct apply_result {
    int attempted;
    int ok;
    int failed;
    char errors[4][512];
    size_t nerrors;
};

struct client {
    int fd;
    char buf[MAX_LINE];
    size_t len;
    unsigned long long deadline_ms; /* close when it passes without a line */
};

static struct nm_model g_model;
static struct nm_plan *g_plan;
static int g_have_model;
static unsigned long long g_generation;
static unsigned long long g_started_ms;
static char g_last_apply[40];
static struct apply_result g_last;
static int g_converged = -1;
static size_t g_residual;
static size_t g_actual_links, g_actual_addrs, g_actual_routes, g_actual_rules;
static char g_last_error[640];
/* The image ships the models under /etc/v5/net (rootfs_release.py copies the
 * configs/net documents there); the first device run of this binary found the
 * older flat default /etc/v5/net.json, failed to load and kept S35lan's
 * fallback, so the default now names the real path (measured 2026-11-17). */
static char g_config_path[256] = "/etc/v5/net/net.json";
static char g_socket_path[256] = "/run/v5netd.sock";
static char g_state_dir[256] = "/data/v5/state";
static char g_state_socket[256] = "";
static char g_wan_plan[256] = "";
/* The boot path's WAN address plan (ADR-0035 rule 3): S36wan and the udhcpc
 * handler render it (static facts or a lease), and this daemon - either
 * identity - merges and applies it, so the acquirer never writes the kernel
 * and the reaper never fights it. A compiled default, not a svc flag: the
 * manifest keeps a 128-byte budget and every identity wants it. */
static char g_addr_plan[256] = "/run/v5/wan.addr.json";
/* The uplink links' plans (ADR-0054): every <link>.plan.json under one
 * directory, v5uplink's per-link files, merged in name order. Empty = none. */
static char g_uplink_dir[256] = "";
static char g_netid_path[256] = "/run/v5/netid.env";
/* The default-path policy S36wan writes (ADR-0020), and the bearer it names.
 * With no file, or prefer=bearer, the modem's default route stands untouched. */
static char g_wan_policy[256] = "/run/v5/wan.policy";
static char g_bearer_dev[16] = "wwan0";
/* The bearer gateway an "only" mode removed (ethernet_only). Kept across model
 * reloads, because the model is rebuilt from the document and the kernel no
 * longer holds the route to copy a gateway from. */
static char g_bearer_gw_saved[64];
static int g_bearer_onlink_saved;
#define BEARER_STANDBY_METRIC 1000
/* Which path won the last arbiter pass: "wire" when the policy asked for the
 * wire and it is live, "bearer" otherwise. Published as network.path so the
 * plane can say which uplink carries the box, not just that it converged. */
static const char *g_path = "bearer";

/* The arbiter's probe (ADR-0021). The socket is non-blocking and its fd rides
 * the poll set, so a probe never stalls a status client: an answer that has
 * not arrived by the deadline is folded as a loss on the next wake, and the
 * loop's poll timeout is clamped to the next probe event so the cadence holds
 * without a thread. */
static struct probe_state g_probe;
static int g_probe_fd = -1;
static char g_probe_dev[IF_NAMESIZE] = "";
static char g_probe_gw[64] = "";
static struct in_addr g_probe_gw_addr;
static unsigned short g_probe_seq;
static unsigned short g_probe_pending_seq;
static int g_probe_pending;
static unsigned long long g_probe_deadline_ms;
static unsigned long long g_probe_next_ms;
static char g_probe_note[128] = "not configured";
static char g_sysctl_root[128] = "/proc/sys";
/* ADR-0035 rule 2. "" disables the lock (host tests of the model path). */
static char g_net_lock[256] = "/run/v5/net.lock";
static int g_net_lock_wait_ms = NET_LOCK_WAIT_MS;
static struct nm_sysctl_result g_sysctl;
/* Runtime eth0 carrier self-heal (ADR-0050 / hardware-driver-gaps row 18). */
static struct eth_heal_state g_eth_heal;
static unsigned long long g_eth_heal_next_ms;
static char g_eth_heal_dev[IF_NAMESIZE] = "eth0";
static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_reload;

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
    fprintf(stderr, "v5netd: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_hup(int sig)
{
    (void)sig;
    g_reload = 1;
}

static void read_boot_id(char *out, size_t outsz)
{
    FILE *fp = fopen("/proc/sys/kernel/random/boot_id", "r");
    if (fp == NULL) {
        snprintf(out, outsz, "unknown");
        return;
    }
    if (fgets(out, (int)outsz, fp) == NULL) {
        snprintf(out, outsz, "unknown");
    }
    fclose(fp);
    out[strcspn(out, "\r\n")] = '\0';
}

/* ---- apply ------------------------------------------------------------ */

static int resolve_ifindex(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return 0;
    }
    return (int)if_nametoindex(name);
}

static void apply_note(struct apply_result *res, const char *what, const char *detail)
{
    if (res->nerrors < 4) {
        snprintf(res->errors[res->nerrors], sizeof(res->errors[0]), "%.300s: %.180s", what,
                 detail != NULL ? detail : "failed");
        res->nerrors++;
    }
}

static int apply_op(struct nl_sock *s, const struct nm_op *op, struct apply_result *res)
{
    char err[NL_ERRLEN];
    int rc = 0;
    int ifindex;

    err[0] = '\0';
    res->attempted++;
    switch (op->kind) {
    case NM_OP_LINK_ADD:
        switch (op->link.kind) {
        case NM_KIND_DUMMY:
            rc = nl_link_add_dummy(s, op->link.name, err, sizeof(err));
            break;
        case NM_KIND_BRIDGE:
            rc = nl_link_add_bridge(s, op->link.name, err, sizeof(err));
            break;
        case NM_KIND_VETH:
            rc = nl_link_add_veth(s, op->link.name, op->link.peer, err, sizeof(err));
            break;
        case NM_KIND_VLAN: {
            int parent = resolve_ifindex(op->link.parent);
            if (parent <= 0) {
                snprintf(err, sizeof(err), "vlan parent %s not found", op->link.parent);
                rc = -ENODEV;
                break;
            }
            rc = nl_link_add_vlan(s, op->link.name, parent, op->link.vid, err, sizeof(err));
            break;
        }
        default:
            snprintf(err, sizeof(err), "refusing to create %s", nm_kind_name(op->link.kind));
            rc = -EINVAL;
            break;
        }
        break;
    case NM_OP_LINK_DEL:
        ifindex = op->ifindex > 0 ? op->ifindex : resolve_ifindex(op->link.name);
        if (ifindex <= 0) {
            snprintf(err, sizeof(err), "device %s not found", op->link.name);
            rc = -ENODEV;
            break;
        }
        rc = nl_link_del(s, ifindex, err, sizeof(err));
        break;
    case NM_OP_LINK_MAC: {
        unsigned char raw[6];
        ifindex = resolve_ifindex(op->link.name);
        if (ifindex <= 0) {
            snprintf(err, sizeof(err), "device %s not found", op->link.name);
            rc = -ENODEV;
            break;
        }
        if (nm_mac_parse(op->link.mac, raw) != 0) {
            snprintf(err, sizeof(err), "mac %s is not six unicast octets", op->link.mac);
            rc = -EINVAL;
            break;
        }
        /* EBUSY while administratively up (measured 2026-11-13), so the link is
         * taken down for the write and the model's own up state is restored. */
        if (nl_link_set(s, ifindex, 0, 0, -1, err, sizeof(err)) != 0) {
            rc = -1;
            break;
        }
        rc = nl_link_set_mac(s, ifindex, raw, err, sizeof(err));
        if (rc == 0 && op->link.up) {
            rc = nl_link_set(s, ifindex, 1, 0, -1, err, sizeof(err));
        }
        break;
    }
    case NM_OP_LINK_SET:
        ifindex = resolve_ifindex(op->link.name);
        if (ifindex <= 0) {
            snprintf(err, sizeof(err), "device %s not found", op->link.name);
            rc = -ENODEV;
            break;
        }
        rc = nl_link_set(s, ifindex, op->link.up, op->link.mtu, -1, err, sizeof(err));
        break;
    case NM_OP_LINK_MASTER: {
        int master = resolve_ifindex(op->link.master);
        ifindex = resolve_ifindex(op->link.name);
        if (ifindex <= 0) {
            snprintf(err, sizeof(err), "device %s not found", op->link.name);
            rc = -ENODEV;
            break;
        }
        if (master <= 0) {
            snprintf(err, sizeof(err), "master %s not found", op->link.master);
            rc = -ENODEV;
            break;
        }
        rc = nl_link_set(s, ifindex, -1, 0, master, err, sizeof(err));
        break;
    }
    case NM_OP_ADDR_ADD: {
        unsigned flags = IFA_F_PERMANENT;
        ifindex = resolve_ifindex(op->addr.ifname);
        if (ifindex <= 0) {
            snprintf(err, sizeof(err), "device %s not found", op->addr.ifname);
            rc = -ENODEV;
            break;
        }
        if (!op->addr.prefix_route) {
            flags |= IFA_F_NOPREFIXROUTE;
        }
        rc = nl_addr_add(s, ifindex, op->addr.family, op->addr.addr, op->addr.prefix, flags,
                         err, sizeof(err));
        break;
    }
    case NM_OP_ADDR_DEL:
        ifindex = resolve_ifindex(op->addr.ifname);
        if (ifindex <= 0) {
            snprintf(err, sizeof(err), "device %s not found", op->addr.ifname);
            rc = -ENODEV;
            break;
        }
        rc = nl_addr_del(s, ifindex, op->addr.family, op->addr.addr, op->addr.prefix, err,
                         sizeof(err));
        break;
    case NM_OP_ROUTE_SET:
        ifindex = resolve_ifindex(op->route.dev);
        rc = nl_route_replace(s, op->route.family, op->route.dst, op->route.dst_len,
                              op->route.gw, ifindex, op->route.table, op->route.metric,
                              op->route.onlink, err, sizeof(err));
        break;
    case NM_OP_ROUTE_DEL:
        ifindex = resolve_ifindex(op->route.dev);
        rc = nl_route_del(s, op->route.family, op->route.dst, op->route.dst_len,
                          op->route.gw, ifindex, op->route.table, op->route.metric, err,
                          sizeof(err));
        break;
    case NM_OP_ROUTE_MP:
        rc = nl_route_replace_mp(s, op->route.family, op->route.dst, op->route.dst_len,
                                 op->route.table, op->route.metric, op->nh, op->nnh, err,
                                 sizeof(err));
        break;
    case NM_OP_RULE_ADD:
        rc = nl_rule_add(s, op->rule.family, op->rule.priority, op->rule.table, op->rule.mark,
                         op->rule.mask, err, sizeof(err));
        break;
    case NM_OP_RULE_DEL:
        rc = nl_rule_del(s, op->rule.family, op->rule.priority, op->rule.table, op->rule.mark,
                         op->rule.mask, err, sizeof(err));
        break;
    default:
        snprintf(err, sizeof(err), "unknown op");
        rc = -EINVAL;
        break;
    }
    /* A delete that found nothing is converged, not failed: the plan was built
     * from a dump a moment older, and a route that vanished in between (the
     * modem re-dialling its default) is the state the op wanted. Counting it
     * as a failure would keep a healthy box from reporting converged. */
    if (rc == 0 || (op->kind == NM_OP_ROUTE_DEL && rc == -ENOENT)) {
        res->ok++;
    } else {
        res->failed++;
        apply_note(res, op->text, err[0] != '\0' ? err : "error");
        logmsg("op failed: %s (%s)", op->text, err[0] != '\0' ? err : "error");
    }
    return rc;
}

static int read_state(struct nl_state *st, char *err, size_t errsz)
{
    struct nl_sock s;
    int rc = nl_open(&s, err, errsz);
    if (rc != 0) {
        return rc;
    }
    rc = nl_state_read(&s, st, err, errsz);
    nl_close(&s);
    return rc;
}

static void note_actual(const struct nl_state *st)
{
    g_actual_links = st->nlinks;
    g_actual_addrs = st->naddrs;
    g_actual_routes = st->nroutes;
    g_actual_rules = st->nrules;
}

/* ADR-0035 rule 2's lock, held across the write section of a reconcile (and
 * by the boot scripts' writer sections as flock(1)). LOCK_NB + bounded retry
 * instead of a blocking flock so a wedged holder costs one failed pass, not
 * the event loop. The kernel releases the lock when the holder dies, so a
 * crashed writer never wedges the survivor. */
static int net_lock_acquire(int *fd, int wait_ms)
{
    char dir[256];
    unsigned long long deadline = now_ms() + (unsigned long long)wait_ms;

    if (g_net_lock[0] == '\0') {
        return 0; /* disabled: nothing held, nothing to release */
    }
    snprintf(dir, sizeof(dir), "%s", g_net_lock);
    char *slash = strrchr(dir, '/');
    if (slash != NULL) {
        *slash = '\0';
        mkdir(dir, 0755); /* /run/v5 before S15netid has run; EEXIST is fine */
    }
    for (;;) {
        int lfd = open(g_net_lock, O_RDWR | O_CREAT | O_CLOEXEC, 0644);

        if (lfd >= 0 && flock(lfd, LOCK_EX | LOCK_NB) == 0) {
            *fd = lfd;
            return 0;
        }
        if (lfd >= 0) {
            close(lfd);
        }
        if (now_ms() >= deadline) {
            logmsg("net lock %s not acquired in %d ms; deferring this pass",
                   g_net_lock, wait_ms);
            return -1;
        }
        usleep(50000);
    }
}

static void net_lock_release(int *fd)
{
    if (*fd >= 0) {
        flock(*fd, LOCK_UN);
        close(*fd);
        *fd = -1;
    }
}

/* Reconcile once. Returns 0 when the kernel matches the model. */
static int reconcile(int dry_run, struct apply_result *res)
{
    struct nl_state st;
    char err[NL_ERRLEN];
    struct nl_sock sock;
    int rc;
    int lock_fd = -1;

    memset(res, 0, sizeof(*res));
    if (!g_have_model) {
        snprintf(g_last_error, sizeof(g_last_error), "no model loaded");
        g_converged = 0;
        return -1;
    }
    rc = read_state(&st, err, sizeof(err));
    if (rc != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "state read: %s", err);
        g_converged = 0;
        return rc;
    }
    note_actual(&st);
    /* The bearer gateway an "only" mode deleted is remembered here so the next
     * mode can put the route back without waiting for a redial: the plan
     * builder is pure and never sees the history. */
    if (g_model.wan_suppress_bearer) {
        for (size_t k = 0; k < st.nroutes; k++) {
            const struct nl_route *sr = &st.routes[k];
            if (sr->family == AF_INET && sr->dst_len == 0 && sr->table == 254 &&
                sr->type == RTN_UNICAST && !sr->multipath && sr->gw[0] != '\0' &&
                strcmp(sr->dev, g_model.bearer_dev) == 0) {
                snprintf(g_bearer_gw_saved, sizeof(g_bearer_gw_saved), "%s", sr->gw);
                g_bearer_onlink_saved = sr->onlink;
                break;
            }
        }
    }
    if (nm_plan_build(&g_model, &st, g_plan) != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "plan: %s", g_plan->err);
        nl_state_free(&st);
        g_converged = 0;
        return -1;
    }
    g_residual = g_plan->nops;
    /* ADR-0035 rule 2: from here to the last write, this pass holds the
     * cross-applier lock. A dry run writes nothing and takes nothing. */
    if (!dry_run && net_lock_acquire(&lock_fd, g_net_lock_wait_ms) != 0) {
        nl_state_free(&st);
        snprintf(g_last_error, sizeof(g_last_error), "net lock busy");
        g_converged = 0;
        return -1;
    }
    /* Sysctls are not netlink objects; apply them alongside the plan. The
     * dry-run flag keeps "plan" read-only, and a second read-only pass makes
     * "drift" describe the state after the write rather than before it. */
    {
        struct nm_sysctl_result applied_res;
        struct nm_sysctl_result verify;
        (void)nm_sysctl_apply(&g_model, g_sysctl_root, dry_run, &applied_res, err, sizeof(err));
        if (dry_run) {
            g_sysctl = applied_res;
        } else {
            (void)nm_sysctl_apply(&g_model, g_sysctl_root, 1, &verify, err, sizeof(err));
            g_sysctl = verify;
            g_sysctl.applied = applied_res.applied;
            /* One key must not be counted twice when both passes fail on it. */
            if (applied_res.failed > g_sysctl.failed) {
                g_sysctl.failed = applied_res.failed;
            }
        }
    }
    if (g_plan->nops == 0) {
        g_converged = (g_plan->conflicts == 0 && g_sysctl.drift == 0 && g_sysctl.failed == 0) ? 1 : 0;
        if (g_plan->conflicts != 0) {
            snprintf(g_last_error, sizeof(g_last_error), "plan conflicts: %s", g_plan->warnings[0]);
        } else if (g_sysctl.failed != 0) {
            snprintf(g_last_error, sizeof(g_last_error), "sysctl: %.200s", g_sysctl.errors[0]);
        } else if (g_sysctl.drift != 0) {
            snprintf(g_last_error, sizeof(g_last_error), "sysctl drift on %d key(s)", g_sysctl.drift);
        }
        nl_state_free(&st);
        /* The churn rule (ADR-0035 phase 0): a no-op pass stamps the time
         * only when it repaired a sysctl or has never stamped one - an idle
         * box republishes the same updated_at forever, so the fact stays
         * fresh without moving v5state's generation (ADR-0033 semantics:
         * content changes count, traffic does not). */
        if (g_sysctl.applied > 0 || g_last_apply[0] == '\0') {
            lg_iso8601(g_last_apply, sizeof(g_last_apply));
        }
        net_lock_release(&lock_fd);
        return 0;
    }
    if (dry_run) {
        nl_state_free(&st);
        g_converged = 0;
        return 0;
    }
    rc = nl_open(&sock, err, sizeof(err));
    if (rc != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "netlink open: %s", err);
        nl_state_free(&st);
        net_lock_release(&lock_fd);
        g_converged = 0;
        return rc;
    }
    for (size_t i = 0; i < g_plan->nops; i++) {
        (void)apply_op(&sock, &g_plan->ops[i], res);
    }
    nl_close(&sock);
    nl_state_free(&st);
    net_lock_release(&lock_fd);
    lg_iso8601(g_last_apply, sizeof(g_last_apply));
    /* Verify against the kernel instead of trusting the op result. */
    memset(&st, 0, sizeof(st));
    if (read_state(&st, err, sizeof(err)) == 0) {
        note_actual(&st);
        if (nm_plan_build(&g_model, &st, g_plan) == 0) {
            g_residual = g_plan->nops;
        }
        nl_state_free(&st);
    }
    if (res->failed == 0 && g_residual == 0 && g_plan->conflicts == 0 &&
        g_sysctl.drift == 0 && g_sysctl.failed == 0) {
        g_last_error[0] = '\0';
        g_converged = 1;
        return 0;
    }
    g_converged = 0;
    if (res->failed != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "%s", res->errors[0]);
    } else if (g_sysctl.failed != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "sysctl failed: %.190s", g_sysctl.errors[0]);
    } else if (g_plan->conflicts != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "conflict: %s", g_plan->warnings[0]);
    } else if (g_sysctl.drift != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "sysctl drift on %d key(s)", g_sysctl.drift);
    } else {
        snprintf(g_last_error, sizeof(g_last_error), "residual ops after apply: %zu", g_residual);
    }
    return -1;
}

static void publish_facts(void)
{
    struct sockaddr_un sa;
    int fd;
    struct timeval tv;
    char line[512];

    if (g_state_socket[0] == '\0') {
        return;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return;
    }
    if (strlen(g_state_socket) >= sizeof(sa.sun_path)) {
        close(fd);
        return;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, g_state_socket, strlen(g_state_socket) + 1);
    tv.tv_sec = 0;
    tv.tv_usec = 300000;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return;
    }
    snprintf(line, sizeof(line), "SET network.converged=%s\n", g_converged == 1 ? "true" : "false");
    if (lg_write_all(fd, line, strlen(line)) != 0) {
        close(fd);
        return;
    }
    snprintf(line, sizeof(line), "SET network.generation=%llu\n", g_generation);
    (void)lg_write_all(fd, line, strlen(line));
    snprintf(line, sizeof(line), "SET network.ops_last=%zu\n", g_residual);
    (void)lg_write_all(fd, line, strlen(line));
    snprintf(line, sizeof(line), "SET network.links=%zu\n", g_actual_links);
    (void)lg_write_all(fd, line, strlen(line));
    snprintf(line, sizeof(line), "SET network.updated_at=%s\n", g_last_apply);
    (void)lg_write_all(fd, line, strlen(line));
    /* Which path carries the box and whether the wire's first hop answers
     * (ADR-0021). Both are published on every tick so a stale fact means the
     * daemon stopped, not that the path was never chosen. */
    snprintf(line, sizeof(line), "SET network.path=%s\n", g_path);
    (void)lg_write_all(fd, line, strlen(line));
    snprintf(line, sizeof(line), "SET network.wire_probe=%s\n", probe_verdict_name(g_probe.verdict));
    (void)lg_write_all(fd, line, strlen(line));
    snprintf(line, sizeof(line), "SET network.eth0_heals=%llu\n", g_eth_heal.total_heals);
    (void)lg_write_all(fd, line, strlen(line));
    /* v5state replies to every SET line and closes the connection when a reply
     * cannot be written, so a client that writes five lines and closes at once
     * loses all but the first (measured 2026-11-17 on the box: only
     * network.converged landed). Signal EOF, then drain the replies. */
    (void)shutdown(fd, SHUT_WR);
    for (;;) {
        ssize_t drained = read(fd, line, sizeof(line));
        if (drained <= 0) {
            break;
        }
    }
    close(fd);
}

/* A plan is merged into a scratch copy, so a refused one leaves the model
 * exactly as it was: half a plan would be worse than none. */
static void merge_one_plan(struct nm_model *m, const char *path, int uplink)
{
    struct nm_model *scratch;

    if (path[0] == '\0' || access(path, R_OK) != 0) {
        return;
    }
    scratch = malloc(sizeof(*scratch));
    if (scratch == NULL) {
        return;
    }
    *scratch = *m;
    if ((uplink ? nm_merge_uplink_plan(scratch, path) : nm_merge_wan_plan(scratch, path)) != 0) {
        logmsg("%s plan ignored: %s", uplink ? "uplink" : "wan", scratch->err);
    } else {
        *m = *scratch;
    }
    free(scratch);
}

static void merge_plan_files(struct nm_model *m)
{
    merge_one_plan(m, g_wan_plan, 0);
    /* The boot path's address plan (ADR-0035 rule 3) merges before the
     * links' plans: when both name eth1, the login's plan is the authority,
     * exactly as S36wan's section 5 always promised. */
    merge_one_plan(m, g_addr_plan, 1);
    {
        struct nm_link_plan files[NM_LINK_PLANS_MAX];
        int n = nm_link_plans(g_uplink_dir, files, NM_LINK_PLANS_MAX);

        for (int i = 0; i < n; i++) {
            char path[512];

            snprintf(path, sizeof(path), "%.254s/%.63s", g_uplink_dir, files[i].name);
            merge_one_plan(m, path, 1);
        }
    }
}

/* A plan file is the interface, so writing one has to be enough. Until this
 * existed only SIGHUP and the socket's RELOAD re-read the plans, which meant a
 * plan written while the box was up waited for a human - and `v5uplink
 * supervise`, whose whole job is to publish a fresh plan on a timer, cannot
 * ask for a human (measured 2026-11-17: a plan written after boot sat
 * unapplied until kill -HUP). The mark is the file's identity, not its
 * content: a writer that rewrites the same plan still reloads once, and the
 * reconcile then finds nothing to do, which is the converged state. */
struct plan_mark {
    int seen;
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtime;
};

static int plan_changed(const char *path, struct plan_mark *m)
{
    struct stat st;

    if (path[0] == '\0') {
        return 0;
    }
    if (stat(path, &st) != 0) {
        if (m->seen) {
            m->seen = 0;
            return 1; /* the plan went away: the model must drop what it asked for */
        }
        return 0;
    }
    if (m->seen && m->dev == st.st_dev && m->ino == st.st_ino && m->size == st.st_size &&
        m->mtime.tv_sec == st.st_mtim.tv_sec && m->mtime.tv_nsec == st.st_mtim.tv_nsec) {
        return 0;
    }
    m->seen = 1;
    m->dev = st.st_dev;
    m->ino = st.st_ino;
    m->size = st.st_size;
    m->mtime = st.st_mtim;
    return 1;
}

static int plans_changed(void)
{
    static struct plan_mark wan;
    static struct plan_mark addr;
    static struct plan_mark policy;
    static struct nm_link_plan uplink[NM_LINK_PLANS_MAX];
    static int uplink_n = -1;
    int changed = 0;

    if (plan_changed(g_wan_plan, &wan)) {
        changed = 1;
    }
    if (plan_changed(g_addr_plan, &addr)) {
        changed = 1;
    }
    /* A link's plan is a file in a directory, so the mark is the set: one
     * written, replaced or removed is a change, whatever the others say. */
    {
        struct nm_link_plan now[NM_LINK_PLANS_MAX];
        int n = nm_link_plans(g_uplink_dir, now, NM_LINK_PLANS_MAX);

        if (!nm_link_plans_same(now, n, uplink, uplink_n)) {
            memcpy(uplink, now, sizeof(now));
            uplink_n = n;
            changed = 1;
        }
    }
    /* The policy is an input like a plan (ADR-0021 closes the hole ADR-0020
     * left): an operator's WAN_PREFER lands in this file, and until it was
     * watched here a live edit waited for the next boot or a plan write.
     * Measured on the alpha.27 release image. */
    if (plan_changed(g_wan_policy, &policy)) {
        changed = 1;
    }
    return changed;
}

/* Whether the merged model holds an address on an interface a plan owns. That
 * is the uplink being live: the plan says so, and nothing else has to probe a
 * wire nobody can see from here. */
static int uplink_address_live(const struct nm_model *m)
{
    for (size_t i = 0; i < m->naddrs; i++) {
        if (m->addrs[i].family != AF_INET) {
            continue;
        }
        for (size_t k = 0; k < m->nown_addrs; k++) {
            if (strcmp(m->addrs[i].ifname, m->own_addrs[k]) == 0) {
                return 1;
            }
        }
    }
    return 0;
}


/* ---- runtime eth0 carrier self-heal ----------------------------------- */

static int read_sysfs_uint(const char *path, unsigned long *out)
{
    FILE *fp = fopen(path, "r");
    char buf[64];
    char *end = NULL;
    unsigned long v;

    if (fp == NULL) {
        return -1;
    }
    if (fgets(buf, (int)sizeof(buf), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    v = strtoul(buf, &end, 0);
    if (end == buf) {
        return -1;
    }
    *out = v;
    return 0;
}

static void eth_heal_reset_link(const char *dev)
{
    int lock_fd = -1;
    int ifindex;
    struct nl_sock sock;
    char err[NL_ERRLEN];

    ifindex = resolve_ifindex(dev);
    if (ifindex <= 0) {
        return;
    }
    if (net_lock_acquire(&lock_fd, g_net_lock_wait_ms) != 0) {
        logmsg("netd.eth0_carrier_heal: deferred, net lock busy");
        return;
    }
    if (nl_open(&sock, err, sizeof(err)) != 0) {
        logmsg("netd.eth0_carrier_heal: nl_open failed: %s", err);
        net_lock_release(&lock_fd);
        return;
    }
    if (nl_link_set(&sock, ifindex, 0, 0, -1, err, sizeof(err)) != 0) {
        logmsg("netd.eth0_carrier_heal: link down failed: %s", err);
    } else {
        usleep(500000);
        if (nl_link_set(&sock, ifindex, 1, 0, -1, err, sizeof(err)) != 0) {
            logmsg("netd.eth0_carrier_heal: link up failed: %s", err);
        }
    }
    nl_close(&sock);
    net_lock_release(&lock_fd);
}

static void eth_heal_tick(unsigned long long now)
{
    char flags_path[128];
    char carrier_path[128];
    unsigned long flags = 0;
    unsigned long carrier = 0;
    enum eth_heal_action act;

    if (g_eth_heal_dev[0] == '\0' || now < g_eth_heal_next_ms) {
        return;
    }
    g_eth_heal_next_ms = now + ETH_HEAL_POLL_MS;
    snprintf(flags_path, sizeof(flags_path), "/sys/class/net/%s/flags", g_eth_heal_dev);
    snprintf(carrier_path, sizeof(carrier_path), "/sys/class/net/%s/carrier", g_eth_heal_dev);
    if (read_sysfs_uint(flags_path, &flags) != 0) {
        return;
    }
    if (read_sysfs_uint(carrier_path, &carrier) != 0) {
        carrier = 0;
    }
    act = eth_heal_step(&g_eth_heal, now, (flags & IFF_UP) != 0, carrier != 0 ? 1 : 0);
    if (act == ETH_HEAL_RESET) {
        logmsg("netd.eth0_carrier_heal: %s NO-CARRIER while UP; cycling link (#%llu)",
               g_eth_heal_dev, g_eth_heal.total_heals);
        eth_heal_reset_link(g_eth_heal_dev);
        publish_facts();
    } else if (act == ETH_HEAL_RATE_LIMITED) {
        logmsg("netd.eth0_carrier_heal: %s rate-limited (total=%llu limited=%llu)",
               g_eth_heal_dev, g_eth_heal.total_heals, g_eth_heal.rate_limited);
    }
}

/* ---- the arbiter's probe (ADR-0021) ----------------------------------- */

static int reload_model(void);

static unsigned short probe_ident(void)
{
    /* One identity per process: a reply to somebody else's echo - the
     * operator's ping, another daemon's - must not read as an answer here. */
    return (unsigned short)(getpid() & 0xffff);
}

/* Forget the target and the verdict. Used when the wire has no next hop to
 * probe any more, and when the target moves. */
static void probe_forget_target(void)
{
    if (g_probe_fd >= 0) {
        close(g_probe_fd);
        g_probe_fd = -1;
    }
    g_probe_pending = 0;
    g_probe_dev[0] = '\0';
    g_probe_gw[0] = '\0';
    g_probe.verdict = PROBE_UNKNOWN;
    g_probe.ok_streak = 0;
    g_probe.fail_streak = 0;
}

/* Configure the probe from the model that was just merged. The target is the
 * wire's own next hop, so it appears with the uplink plan's default route and
 * disappears with it. A reload keeps a verdict it already measured for the
 * same target: every plan write reloads, and a verdict that reset to unknown
 * on each one would re-promote a dead wire for a moment. */
static void probe_configure(const struct nm_model *m)
{
    char dev[IF_NAMESIZE] = "";
    char gw[64] = "";
    struct in_addr addr;

    if (!m->probe.enabled) {
        probe_forget_target();
        snprintf(g_probe_note, sizeof(g_probe_note), "disabled by the model");
        return;
    }
    if (!nm_probe_target(m, dev, sizeof(dev), gw, sizeof(gw)) ||
        inet_pton(AF_INET, gw, &addr) != 1) {
        probe_forget_target();
        snprintf(g_probe_note, sizeof(g_probe_note), "no uplink default route to probe");
        return;
    }
    if (strcmp(dev, g_probe_dev) != 0 || strcmp(gw, g_probe_gw) != 0) {
        probe_forget_target();
        snprintf(g_probe_dev, sizeof(g_probe_dev), "%s", dev);
        snprintf(g_probe_gw, sizeof(g_probe_gw), "%s", gw);
        g_probe_gw_addr = addr;
        g_probe_next_ms = now_ms();
        logmsg("probe: %s via %s every %d ms, %d losses demote, %d answers promote", g_probe_gw,
               g_probe_dev, m->probe.interval_ms, m->probe.fail_threshold,
               m->probe.rise_threshold);
    }
    snprintf(g_probe_note, sizeof(g_probe_note), "target %s via %s", g_probe_gw, g_probe_dev);
}

static int probe_open(void)
{
    int fd;

    if (g_probe_fd >= 0) {
        return 0;
    }
    fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_ICMP);
    if (fd < 0) {
        /* No CAP_NET_RAW: the observation is unavailable, and that is
         * published as unknown - never as a dead wire. */
        snprintf(g_probe_note, sizeof(g_probe_note), "socket: %s", strerror(errno));
        return -1;
    }
    /* Bound to the device, so the echo leaves by the wire even while the
     * bearer holds the default route; a probe that could leave by the winner
     * would only ever confirm the winner. */
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, g_probe_dev,
                   (socklen_t)(strlen(g_probe_dev) + 1)) != 0) {
        snprintf(g_probe_note, sizeof(g_probe_note), "bind %s: %s", g_probe_dev, strerror(errno));
        close(fd);
        return -1;
    }
    g_probe_fd = fd;
    return 0;
}

/* The verdict moved: apply it now. A reload re-reads the policy, the plans and
 * the model - the same path a plan write takes - so a demote and a promote
 * ride the code the drills already trust instead of a second apply path. */
static void probe_apply(unsigned long long now)
{
    struct apply_result res;

    (void)now;
    logmsg("probe: %s is %s (ok %d / fail %d), applying the default path", g_probe_gw,
           probe_verdict_name(g_probe.verdict), g_probe.ok_streak, g_probe.fail_streak);
    if (reload_model() == 0) {
        (void)reconcile(0, &res);
        if (res.attempted > 0) {
            g_last = res;
        }
        publish_facts();
    }
}

static void probe_send(unsigned long long now)
{
    struct sockaddr_in sa;
    unsigned char pkt[64];
    size_t len;

    g_probe_next_ms = now + (unsigned long long)g_model.probe.interval_ms;
    if (probe_open() != 0) {
        return;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr = g_probe_gw_addr;
    len = probe_build_echo(pkt, sizeof(pkt), probe_ident(), g_probe_seq);
    if (len == 0) {
        return;
    }
    if (sendto(g_probe_fd, pkt, len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        /* No route through the device (a plan withdrew it between ticks) or a
         * refused write: one lost probe, folded by the same thresholds as a
         * timeout. */
        if (probe_fold(&g_probe, 0, &g_model.probe, now)) {
            probe_apply(now);
        }
        return;
    }
    g_probe_pending = 1;
    g_probe_pending_seq = g_probe_seq++;
    g_probe.sent++;
    g_probe_deadline_ms = now + (unsigned long long)g_model.probe.timeout_ms;
}

/* One pass of the state machine: fold a deadline that passed, then send the
 * next echo when it is due. Returns 1 when the verdict moved. */
static int probe_tick(unsigned long long now)
{
    if (g_probe_dev[0] == '\0' || g_probe_gw[0] == '\0') {
        return 0;
    }
    if (g_probe_pending && now >= g_probe_deadline_ms) {
        g_probe_pending = 0;
        if (probe_fold(&g_probe, 0, &g_model.probe, now)) {
            probe_apply(now);
            return 1;
        }
    }
    if (!g_probe_pending && now >= g_probe_next_ms) {
        probe_send(now);
    }
    return 0;
}

/* Read every answer that is queued. The reply must come from the probed
 * gateway and carry this process's echo identity, so a stray echo reply - the
 * operator's own ping, a second instance's - cannot pass for the wire. */
static int probe_drain(unsigned long long now)
{
    if (g_probe_fd < 0) {
        return 0;
    }
    for (;;) {
        unsigned char buf[512];
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        ssize_t n = recvfrom(g_probe_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fromlen);

        if (n <= 0) {
            break;
        }
        if (!g_probe_pending || from.sin_family != AF_INET ||
            from.sin_addr.s_addr != g_probe_gw_addr.s_addr) {
            continue;
        }
        if (!probe_parse_reply(buf, (size_t)n, probe_ident(), g_probe_pending_seq)) {
            continue;
        }
        g_probe_pending = 0;
        if (probe_fold(&g_probe, 1, &g_model.probe, now)) {
            probe_apply(now);
            return 1;
        }
    }
    return 0;
}

/* The default-path policy (ADR-0020). Two WANs, one default: the modem's route
 * is installed by the bring-up at metric 0 and the uplink's carries the plan's
 * metric, so the bearer wins by default. prefer=wire hands this daemon the
 * bearer's default route, and then its metric follows the plan: high while the
 * plan carries an address (the uplink wins), 0 when it does not (the bearer is
 * the only path again). A metric is not a probe, and since ADR-0021 the wire
 * has one: a wire that is plugged in but no longer forwarding keeps its plan,
 * so the first hop's verdict joins the test - DOWN counts as the plan's
 * absence, UNKNOWN does not (a path that has not been measured yet must not
 * be demoted for it). */
/* Whether the wired uplink holds an IPv4 address right now. The model's own
 * plan is the first answer (a plugin's plan is the authority), and the kernel
 * is the second: this venue's cable is addressed by S36wan, not by a plan, and
 * a mode that asked for the wire on plan evidence alone would never see it. */
static int wire_address_live(const struct nm_model *m, const char *dev)
{
    struct ifaddrs *list = NULL;
    struct ifaddrs *ifa;
    int found = 0;

    if (uplink_address_live(m)) {
        return 1;
    }
    if (dev == NULL || dev[0] == '\0' || getifaddrs(&list) != 0) {
        return 0;
    }
    for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr != NULL && ifa->ifa_name != NULL &&
            ifa->ifa_addr->sa_family == AF_INET && strcmp(ifa->ifa_name, dev) == 0) {
            found = 1;
            break;
        }
    }
    freeifaddrs(list);
    return found;
}

/* The egress mode in force (ADR-0032), for the status and the log. */
static int g_mode_weight = NM_WAN_WEIGHT_DEFAULT;
static int g_split_in_force;

/* The default-path policy. The document is the only writer's: five modes over
 * the same two devices, with the boot script and the GUI both bound by it.
 * "prefer=" (ADR-0020) is still read as the two modes it could express, so an
 * image whose wan.env predates this page behaves exactly as it did. */
static void apply_default_path(struct nm_model *m)
{
    struct nm_wan_policy pol;
    int live;

    m->bearer_metric_set = 0;
    m->bearer_dev[0] = '\0';
    m->wire_dev[0] = '\0';
    m->wan_split = 0;
    m->wan_suppress_wire = 0;
    m->wan_suppress_bearer = 0;
    memset(&m->wan, 0, sizeof(m->wan));
    g_path = "cellular";
    g_split_in_force = 0;
    if (g_wan_policy[0] == '\0') {
        return;
    }
    if (nm_wan_policy_read(g_wan_policy, &pol) != 0) {
        logmsg("default path: the policy is refused (%s); the modem's route stands",
               pol.err);
        return;
    }
    if (!pol.present) {
        return;
    }
    m->wan = pol;
    if (pol.bearer[0] != '\0') {
        snprintf(g_bearer_dev, sizeof(g_bearer_dev), "%s", pol.bearer);
    }
    /* The file exists, so the arbiter owns the bearer's default route in both
     * directions: cellular modes declare metric 0, which is exactly where the
     * modem left it (no ops in the steady state) and what a revert from a
     * demotion has to restore. A revert that only withdrew netd's own route
     * left the box with no bearer default until the next dial - measured on
     * alpha.27.dev.13. */
    snprintf(m->bearer_dev, sizeof(m->bearer_dev), "%s", g_bearer_dev);
    snprintf(m->wire_dev, sizeof(m->wire_dev), "%s", pol.wire);
    if (g_bearer_gw_saved[0] != '\0') {
        snprintf(m->bearer_gw_saved, sizeof(m->bearer_gw_saved), "%s", g_bearer_gw_saved);
        m->bearer_onlink_saved = g_bearer_onlink_saved;
    }
    m->bearer_metric_set = 1;
    live = wire_address_live(m, m->wire_dev) && g_probe.verdict != PROBE_DOWN;

    switch (pol.mode) {
    case NM_WAN_CELLULAR_ONLY:
        m->bearer_metric = 0;
        m->wan_suppress_wire = (m->wire_dev[0] != '\0');
        g_path = "cellular";
        break;
    case NM_WAN_CELLULAR_PREFERRED:
        m->bearer_metric = 0;
        g_path = "cellular";
        break;
    case NM_WAN_ETHERNET_ONLY:
        m->bearer_metric_set = 0;
        m->wan_suppress_bearer = 1;
        g_path = "ethernet";
        break;
    case NM_WAN_ETHERNET_PREFERRED:
        m->bearer_metric = live ? BEARER_STANDBY_METRIC : 0;
        g_path = live ? "ethernet" : "cellular";
        break;
    case NM_WAN_SPLIT:
        if (live && m->wire_dev[0] != '\0') {
            m->bearer_metric = BEARER_STANDBY_METRIC;
            m->wan_split = 1;
            g_split_in_force = 1;
            g_path = "split";
        } else {
            /* The wire is not there: a split over one path is that path, so
             * the bearer carries everything until the wire answers again. */
            m->bearer_metric = 0;
            g_path = "cellular";
        }
        break;
    }
    g_mode_weight = pol.weight;
    logmsg("egress mode: %s (wire %s %s, weight %d, bearer %s metric %d, probe %s)",
           nm_wan_mode_name(pol.mode), m->wire_dev[0] != '\0' ? m->wire_dev : "-",
           live ? "live" : "idle", pol.weight, m->bearer_dev, m->bearer_metric,
           probe_verdict_name(g_probe.verdict));
    if (pol.mode == NM_WAN_ETHERNET_ONLY || pol.mode == NM_WAN_CELLULAR_ONLY) {
        logmsg("egress mode: %s removes the %s default route while it holds", nm_wan_mode_name(pol.mode),
               pol.mode == NM_WAN_CELLULAR_ONLY ? "wired" : "bearer");
    }
}

static int load_model(void)
{
    int rc;
    nm_init(&g_model);
    rc = nm_parse_file(&g_model, g_config_path);
    if (rc != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "config: %s", g_model.err);
        g_have_model = 0;
        return rc;
    }
    merge_plan_files(&g_model);
    {
        char warn[192];
        if (nm_resolve_macs(&g_model, g_netid_path, warn, sizeof(warn)) > 0) {
            logmsg("mac: %s", warn);
        }
    }
    apply_default_path(&g_model);
    probe_configure(&g_model);
    g_have_model = 1;
    return 0;
}

static int reload_model(void)
{
    struct nm_model *next = calloc(1, sizeof(*next));
    int rc;
    if (next == NULL) {
        return -1;
    }
    rc = nm_parse_file(next, g_config_path);
    if (rc != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "reload rejected: %s", next->err);
        logmsg("reload rejected: %s", next->err);
        free(next);
        return -1;
    }
    merge_plan_files(next);
    {
        char warn[192];
        if (nm_resolve_macs(next, g_netid_path, warn, sizeof(warn)) > 0) {
            logmsg("mac: %s", warn);
        }
    }
    apply_default_path(next);
    probe_configure(next);
    g_model = *next;
    free(next);
    g_have_model = 1;
    g_generation++;
    g_last_error[0] = '\0';
    logmsg("config reloaded generation=%llu", g_generation);
    return 0;
}

/* ---- JSON status ------------------------------------------------------ */

static int status_json(char *out, size_t outsz)
{
    struct jbuf b;
    char boot_id[64];
    int rc = 0;

    read_boot_id(boot_id, sizeof(boot_id));
    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.netd.status.v1") != 0 ||
        jb_kv_str(&b, "version", V5NETD_VERSION) != 0 ||
        jb_kv_int(&b, "pid", (long long)getpid()) != 0 ||
        jb_kv_str(&b, "boot_id", boot_id) != 0 ||
        jb_kv_int(&b, "uptime_ms", (long long)(now_ms() - g_started_ms)) != 0 ||
        jb_kv_int(&b, "generation", (long long)g_generation) != 0 ||
        jb_kv_str(&b, "config", g_config_path) != 0 ||
        jb_kv_bool(&b, "model_loaded", g_have_model) != 0 ||
        jb_kv_str(&b, "last_apply", g_last_apply) != 0 ||
        jb_kv_bool(&b, "converged", g_converged == 1) != 0 ||
        jb_kv_int(&b, "residual_ops", (long long)g_residual) != 0 ||
        jb_kv_int(&b, "ops_last_attempted", g_last.attempted) != 0 ||
        jb_kv_int(&b, "ops_last_ok", g_last.ok) != 0 ||
        jb_kv_int(&b, "ops_last_failed", g_last.failed) != 0 ||
        jb_kv_str(&b, "error", g_last_error) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "actual") == 0 && jb_obj(&b) == 0) {
        if (jb_kv_int(&b, "links", (long long)g_actual_links) != 0 ||
            jb_kv_int(&b, "addresses", (long long)g_actual_addrs) != 0 ||
            jb_kv_int(&b, "routes", (long long)g_actual_routes) != 0 ||
            jb_kv_int(&b, "rules", (long long)g_actual_rules) != 0 ||
            jb_obj_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "desired") == 0 && jb_obj(&b) == 0) {
        if (jb_kv_int(&b, "interfaces", (long long)g_model.nlinks) != 0 ||
            jb_kv_int(&b, "addresses", (long long)g_model.naddrs) != 0 ||
            jb_kv_int(&b, "routes", (long long)g_model.nroutes) != 0 ||
            jb_kv_int(&b, "rules", (long long)g_model.nrules) != 0 ||
            jb_obj_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "ownership") == 0 && jb_obj(&b) == 0) {
        if (jb_kv_bool(&b, "addresses", g_model.reconcile_addresses) != 0 ||
            jb_kv_bool(&b, "links", g_model.delete_stale_links) != 0 ||
            jb_kv_int(&b, "rule_priority_min", (long long)g_model.rule_prio_min) != 0 ||
            jb_kv_int(&b, "rule_priority_max", (long long)g_model.rule_prio_max) != 0 ||
            jb_obj_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "probe") == 0 && jb_obj(&b) == 0) {
        /* The arbiter's own observation (ADR-0021): three values, the streaks
         * behind them, and the target it is measuring. A reader can tell "not
         * configured", "nothing to probe" and "measured and dead" apart. */
        if (jb_kv_str(&b, "state", probe_verdict_name(g_probe.verdict)) != 0 ||
            jb_kv_bool(&b, "enabled", g_model.probe.enabled) != 0 ||
            jb_kv_str(&b, "target", g_probe_gw) != 0 ||
            jb_kv_str(&b, "device", g_probe_dev) != 0 ||
            jb_kv_int(&b, "interval_ms", g_model.probe.interval_ms) != 0 ||
            jb_kv_int(&b, "timeout_ms", g_model.probe.timeout_ms) != 0 ||
            jb_kv_int(&b, "fail_threshold", g_model.probe.fail_threshold) != 0 ||
            jb_kv_int(&b, "rise_threshold", g_model.probe.rise_threshold) != 0 ||
            jb_kv_int(&b, "fail_streak", g_probe.fail_streak) != 0 ||
            jb_kv_int(&b, "ok_streak", g_probe.ok_streak) != 0 ||
            jb_kv_int(&b, "sent", (long long)g_probe.sent) != 0 ||
            jb_kv_int(&b, "answered", (long long)g_probe.answered) != 0 ||
            jb_kv_str(&b, "path", g_path) != 0 ||
            jb_kv_str(&b, "note", g_probe_note) != 0 ||
            jb_obj_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "egress") == 0 && jb_obj(&b) == 0) {
        /* The five-mode egress plan (ADR-0032): the mode the document asks for,
         * the split's weights, and what the daemon is actually doing about it.
         * A reader can tell "asked for split, the wire is gone" from "split". */
        if (jb_kv_str(&b, "mode", nm_wan_mode_name(g_model.wan.mode)) != 0 ||
            jb_kv_bool(&b, "document", g_model.wan.present) != 0 ||
            jb_kv_int(&b, "weight", g_mode_weight) != 0 ||
            jb_kv_bool(&b, "split", g_split_in_force) != 0 ||
            jb_kv_str(&b, "wire", g_model.wire_dev) != 0 ||
            jb_kv_str(&b, "bearer", g_model.bearer_dev) != 0 ||
            jb_kv_bool(&b, "suppress_wire", g_model.wan_suppress_wire) != 0 ||
            jb_kv_bool(&b, "suppress_bearer", g_model.wan_suppress_bearer) != 0 ||
            jb_obj_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "sysctls") == 0 && jb_obj(&b) == 0) {
        if (jb_kv_int(&b, "total", g_sysctl.total) != 0 ||
            jb_kv_int(&b, "drift", g_sysctl.drift) != 0 ||
            jb_kv_int(&b, "applied", g_sysctl.applied) != 0 ||
            jb_kv_int(&b, "failed", g_sysctl.failed) != 0 ||
            jb_obj_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_kv_int(&b, "eth0_heals", (long long)g_eth_heal.total_heals) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "errors") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < g_last.nerrors; i++) {
            if (jb_comma(&b) != 0 || jb_str(&b, g_last.errors[i]) != 0) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_obj_end(&b) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_lit(&b, "\n") != 0) {
        rc = -1;
    }
    if (rc == 0) {
        if (strlen(jb_cstr(&b)) + 1 > outsz) {
            rc = -1;
        } else {
            snprintf(out, outsz, "%s", jb_cstr(&b));
        }
    }
    jb_free(&b);
    return rc;
}

/* ---- socket server ---------------------------------------------------- */

static int send_all(int fd, const char *text)
{
    return lg_write_all(fd, text, strlen(text));
}

static int send_json(int fd, const char *json)
{
    char head[64];
    snprintf(head, sizeof(head), "OK %zu\n", strlen(json));
    if (send_all(fd, head) != 0) {
        return -1;
    }
    return send_all(fd, json);
}

static int handle_command(int fd, const char *line, char *json)
{
    if (strcmp(line, "PING") == 0) {
        return send_all(fd, "OK\n");
    }
    if (strcmp(line, "QUIT") == 0) {
        (void)send_all(fd, "BYE\n");
        return 1;
    }
    if (strcmp(line, "VERSION") == 0) {
        char reply[64];
        snprintf(reply, sizeof(reply), "OK v5netd %s\n", V5NETD_VERSION);
        return send_all(fd, reply);
    }
    if (strcmp(line, "STATUS") == 0) {
        if (status_json(json, JSON_MAX) != 0) {
            return send_all(fd, "ERR json\n");
        }
        return send_json(fd, json);
    }
    if (strcmp(line, "DUMP") == 0) {
        struct nl_state st;
        char err[NL_ERRLEN];
        if (read_state(&st, err, sizeof(err)) != 0) {
            char reply[320];
            snprintf(reply, sizeof(reply), "ERR state: %s\n", err);
            return send_all(fd, reply);
        }
        note_actual(&st);
        if (nm_state_json(&st, json, JSON_MAX) != 0) {
            nl_state_free(&st);
            return send_all(fd, "ERR json\n");
        }
        nl_state_free(&st);
        return send_json(fd, json);
    }
    if (strcmp(line, "PLAN") == 0) {
        struct apply_result res;
        if (reconcile(1, &res) != 0) {
            char reply[320];
            snprintf(reply, sizeof(reply), "ERR plan: %.200s\n", g_last_error);
            return send_all(fd, reply);
        }
        if (nm_plan_json(g_plan, json, JSON_MAX) != 0) {
            return send_all(fd, "ERR json\n");
        }
        return send_json(fd, json);
    }
    if (strcmp(line, "APPLY") == 0) {
        struct apply_result res;
        char reply[160];
        (void)reconcile(0, &res);
        g_last = res;
        publish_facts();
        snprintf(reply, sizeof(reply), "OK applied=%d failed=%d\n", res.ok, res.failed);
        return send_all(fd, reply);
    }
    if (strcmp(line, "RELOAD") == 0) {
        char reply[256];
        if (reload_model() != 0) {
            snprintf(reply, sizeof(reply), "ERR reload: %.160s\n", g_last_error);
            return send_all(fd, reply);
        }
        snprintf(reply, sizeof(reply), "OK generation=%llu\n", g_generation);
        return send_all(fd, reply);
    }
    return send_all(fd, "ERR command\n");
}

static void close_client(struct client *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->len = 0;
    c->deadline_ms = 0;
}

/* A peer that stops reading must not stall the reconciler in write(): the
 * socket is blocking, so both directions carry a deadline of their own. */
static void set_client_timeouts(int fd)
{
    struct timeval tv;

    tv.tv_sec = CLIENT_IO_MS / 1000;
    tv.tv_usec = (CLIENT_IO_MS % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static int serve(void)
{
    struct sockaddr_un sa;
    struct client clients[MAX_CLIENTS];
    char *json = malloc(JSON_MAX);
    int listen_fd = -1;
    int rc = 1;

    if (json == NULL) {
        return 1;
    }
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].len = 0;
    }
    listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        logmsg("socket: %s", strerror(errno));
        free(json);
        return 1;
    }
    {
        char dir[256];
        char *slash = strrchr(g_socket_path, '/');
        if (slash != NULL) {
            size_t n = (size_t)(slash - g_socket_path);
            if (n >= sizeof(dir)) {
                n = sizeof(dir) - 1;
            }
            memcpy(dir, g_socket_path, n);
            dir[n] = '\0';
            (void)lg_mkdir_p(dir, 0755);
        }
    }
    if (strlen(g_socket_path) >= sizeof(sa.sun_path)) {
        logmsg("socket path too long: %s", g_socket_path);
        close(listen_fd);
        free(json);
        return 1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, g_socket_path, strlen(g_socket_path) + 1);
    (void)unlink(g_socket_path);
    if (bind(listen_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        logmsg("bind %s: %s", g_socket_path, strerror(errno));
        close(listen_fd);
        free(json);
        return 1;
    }
    (void)chmod(g_socket_path, 0660);
    if (listen(listen_fd, 8) != 0) {
        logmsg("listen: %s", strerror(errno));
        close(listen_fd);
        unlink(g_socket_path);
        free(json);
        return 1;
    }
    logmsg("listening on %s (config %s)", g_socket_path, g_config_path);

    while (!g_stop) {
        struct pollfd fds[MAX_CLIENTS + 2];
        int nfds = 0;
        int timeout = g_model.reconcile_interval_ms;
        unsigned long long now = now_ms();
        int prc;
        int probe_slot;

        /* Every accepted connection has a deadline, and the poll wakes for the
         * nearest one: a client that sends no line is closed instead of
         * holding a slot until the peer goes away. */
        for (size_t i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0) {
                continue;
            }
            if (now >= clients[i].deadline_ms) {
                logmsg("client: no command in %d ms, closed", CLIENT_IDLE_MS);
                close_client(&clients[i]);
                continue;
            }
            if ((int)(clients[i].deadline_ms - now) < timeout) {
                timeout = (int)(clients[i].deadline_ms - now);
            }
        }
        fds[nfds].fd = listen_fd;
        fds[nfds].events = POLLIN;
        nfds++;
        for (size_t i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                fds[nfds].fd = clients[i].fd;
                fds[nfds].events = POLLIN;
                nfds++;
            }
        }
        /* The probe socket rides the same poll (ADR-0021): its slot is
         * appended after the clients, and it is found by fd below rather than
         * by position, so client churn cannot shift it. The timeout is
         * clamped to the next probe event, which is what keeps the 2 s
         * cadence while the loop sleeps for the 15 s reconcile. */
        probe_slot = -1;
        if (g_probe_fd >= 0) {
            fds[nfds].fd = g_probe_fd;
            fds[nfds].events = POLLIN;
            probe_slot = nfds;
            nfds++;
        }
        if (g_probe_dev[0] != '\0' && g_probe_gw[0] != '\0') {
            unsigned long long due = g_probe_pending ? g_probe_deadline_ms : g_probe_next_ms;
            int wait = due > now ? (int)(due - now) : 0;

            if (wait < 10) {
                wait = 10;
            }
            if (wait < timeout) {
                timeout = wait;
            }
        }
        if (g_eth_heal_dev[0] != '\0') {
            int wait = g_eth_heal_next_ms > now ? (int)(g_eth_heal_next_ms - now) : 0;

            if (wait < 10) {
                wait = 10;
            }
            if (wait < timeout) {
                timeout = wait;
            }
        }
        prc = poll(fds, (nfds_t)nfds, timeout);
        if (prc < 0) {
            if (errno == EINTR) {
                if (g_reload) {
                    g_reload = 0;
                    if (reload_model() == 0) {
                        struct apply_result res;
                        (void)reconcile(0, &res);
                        g_last = res;
                        publish_facts();
                    }
                }
                continue;
            }
            logmsg("poll: %s", strerror(errno));
            break;
        }
        /* The probe runs on its own cadence whatever woke the loop: a deadline
         * that passed is a loss even while a client is talking, and an answer
         * is folded before the reconcile that would use it. */
        now = now_ms();
        (void)probe_tick(now);
        eth_heal_tick(now);
        if (probe_slot >= 0 && (fds[probe_slot].revents & POLLIN) != 0) {
            (void)probe_drain(now);
        }
        if (prc == 0) {
            struct apply_result res;
            if (plans_changed() && reload_model() == 0) {
                logmsg("a plan file changed; model reloaded generation=%llu", g_generation);
            }
            (void)reconcile(0, &res);
            if (res.attempted > 0) {
                g_last = res;
            }
            /* Republished every tick, not only when an op ran: network.converged
             * is a health row, and a fact published only on change goes stale on
             * an idle but healthy box - the plane would read unknown where the
             * truth is "nothing to do". */
            publish_facts();
            continue;
        }
        if (fds[0].revents & POLLIN) {
            int cfd = accept(listen_fd, NULL, NULL);
            if (cfd >= 0) {
                int placed = 0;
                set_client_timeouts(cfd);
                for (size_t i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].fd < 0) {
                        clients[i].fd = cfd;
                        clients[i].len = 0;
                        clients[i].deadline_ms = now_ms() + CLIENT_IDLE_MS;
                        placed = 1;
                        break;
                    }
                }
                if (!placed) {
                    close(cfd);
                }
            }
        }
        {
            int idx = 1;
            for (size_t i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i].fd < 0) {
                    continue;
                }
                if (idx < nfds && fds[idx].fd == clients[i].fd) {
                    short rev = fds[idx].revents;
                    idx++;
                    if (rev & (POLLHUP | POLLERR | POLLNVAL)) {
                        close_client(&clients[i]);
                        continue;
                    }
                    if (rev & POLLIN) {
                        ssize_t n = read(clients[i].fd, clients[i].buf + clients[i].len,
                                         sizeof(clients[i].buf) - clients[i].len - 1);
                        if (n <= 0) {
                            close_client(&clients[i]);
                            continue;
                        }
                        clients[i].len += (size_t)n;
                        clients[i].buf[clients[i].len] = '\0';
                        for (;;) {
                            char *nl = strchr(clients[i].buf, '\n');
                            size_t linelen;
                            if (nl == NULL) {
                                break;
                            }
                            linelen = (size_t)(nl - clients[i].buf);
                            if (linelen > 0 && clients[i].buf[linelen - 1] == '\r') {
                                linelen--;
                            }
                            clients[i].buf[linelen] = '\0';
                            /* Serve or close: the reply is the whole answer, so
                             * the peer's read() ends in EOF instead of waiting
                             * for a conversation the daemon never hosts. */
                            (void)handle_command(clients[i].fd, clients[i].buf, json);
                            close_client(&clients[i]);
                            break;
                        }
                        if (clients[i].len + 1 >= sizeof(clients[i].buf)) {
                            close_client(&clients[i]);
                        }
                    }
                }
            }
        }
    }
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        close_client(&clients[i]);
    }
    close(listen_fd);
    unlink(g_socket_path);
    free(json);
    rc = 0;
    return rc;
}

/* ---- CLI -------------------------------------------------------------- */

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s <command> [options]\n"
            "commands:\n"
            "  run        daemon: apply, keep converged, serve the status socket\n"
            "  apply      reconcile once against the running kernel\n"
            "  plan       print the reconcile plan as JSON (no writes)\n"
            "  dump       print current link/addr/route/rule state as JSON\n"
            "  status     query a running daemon over its socket\n"
            "  validate   parse and validate the config, no kernel access\n"
            "  check-policy FILE\n"
            "             validate an egress-mode document (ADR-0032); 0 when it\n"
            "             is acceptable, else the reason on stdout, exit 2\n"
            "  version    print version\n"
            "options:\n"
            "  --config PATH       declarative model (default /etc/v5/net/net.json)\n"
            "  --socket PATH       status socket (default /run/v5netd.sock)\n"
            "  --state-dir DIR     persistent state (default /data/v5/state)\n"
            "  --state-socket PATH v5state socket to publish facts to\n"
            "  --wan-plan PATH     v5wan active-uplink plan merged into the model\n"
            "  --addr-plan PATH    the boot path's WAN address plan (S36wan's\n"
            "                      static facts or the udhcpc lease; ADR-0035)\n"
            "  --uplink-dir DIR    the uplink links' plans, <link>.plan.json each\n"
            "                      (v5uplink's files), merged in name order\n"
            "  --netid PATH        per-unit MAC facts for \"netid:\" references\n"
            "                      (default /run/v5/netid.env)\n"
            "  --sysctl-root DIR   sysctl tree (default /proc/sys; tests use a temp dir)\n"
            "  --net-lock PATH     cross-applier write lock (ADR-0035; default\n"
            "                      /run/v5/net.lock, \"\" disables - host tests)\n",
            argv0);
}

static int print_plan_json(void)
{
    char err[NL_ERRLEN];
    struct nl_state st;
    struct nm_plan *plan = nm_plan_new();
    char *json = malloc(JSON_MAX);
    int rc = 1;

    if (plan == NULL || json == NULL) {
        free(plan);
        free(json);
        return 1;
    }
    if (read_state(&st, err, sizeof(err)) != 0) {
        fprintf(stderr, "v5netd: state read: %s\n", err);
        free(plan);
        free(json);
        return 1;
    }
    if (nm_plan_build(&g_model, &st, plan) != 0) {
        fprintf(stderr, "v5netd: plan: %s\n", plan->err);
        nl_state_free(&st);
        free(plan);
        free(json);
        return 1;
    }
    if (nm_plan_json(plan, json, JSON_MAX) == 0) {
        fputs(json, stdout);
        rc = 0;
    }
    nl_state_free(&st);
    nm_plan_free(plan);
    free(json);
    return rc;
}

int main(int argc, char **argv)
{
    const char *command = "run";
    const char *check_file = NULL;
    int argi = 1;
    struct sigaction sa;

    if (argc > 1 && argv[1][0] != '-') {
        command = argv[1];
        argi = 2;
    }
    for (int i = argi; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            snprintf(g_config_path, sizeof(g_config_path), "%s", argv[++i]);
        } else if (strcmp(a, "--socket") == 0 && i + 1 < argc) {
            snprintf(g_socket_path, sizeof(g_socket_path), "%s", argv[++i]);
        } else if (strcmp(a, "--state-dir") == 0 && i + 1 < argc) {
            snprintf(g_state_dir, sizeof(g_state_dir), "%s", argv[++i]);
        } else if (strcmp(a, "--state-socket") == 0 && i + 1 < argc) {
            snprintf(g_state_socket, sizeof(g_state_socket), "%s", argv[++i]);
        } else if (strcmp(a, "--wan-plan") == 0 && i + 1 < argc) {
            snprintf(g_wan_plan, sizeof(g_wan_plan), "%s", argv[++i]);
        } else if (strcmp(a, "--addr-plan") == 0 && i + 1 < argc) {
            snprintf(g_addr_plan, sizeof(g_addr_plan), "%s", argv[++i]);
        } else if (strcmp(a, "--uplink-dir") == 0 && i + 1 < argc) {
            snprintf(g_uplink_dir, sizeof(g_uplink_dir), "%s", argv[++i]);
        } else if (strcmp(a, "--wan-policy") == 0 && i + 1 < argc) {
            snprintf(g_wan_policy, sizeof(g_wan_policy), "%s", argv[++i]);
        } else if (strcmp(a, "--bearer-device") == 0 && i + 1 < argc) {
            snprintf(g_bearer_dev, sizeof(g_bearer_dev), "%s", argv[++i]);
        } else if (strcmp(a, "--netid") == 0 && i + 1 < argc) {
            snprintf(g_netid_path, sizeof(g_netid_path), "%s", argv[++i]);
        } else if (strcmp(a, "--sysctl-root") == 0 && i + 1 < argc) {
            snprintf(g_sysctl_root, sizeof(g_sysctl_root), "%s", argv[++i]);
        } else if (strcmp(a, "--net-lock") == 0 && i + 1 < argc) {
            snprintf(g_net_lock, sizeof(g_net_lock), "%s", argv[++i]);
        } else if (strcmp(command, "check-policy") == 0 && a[0] != '-') {
            check_file = a;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5netd: unknown option %s\n", a);
            usage(argv[0]);
            return 2;
        }
    }
    g_started_ms = now_ms();
    eth_heal_init(&g_eth_heal);
    g_eth_heal_next_ms = g_started_ms + ETH_HEAL_POLL_MS;
    g_plan = nm_plan_new();
    if (g_plan == NULL) {
        return 1;
    }
    memset(&g_last, 0, sizeof(g_last));
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_hup;
    sigaction(SIGHUP, &sa, NULL);
    (void)lg_mkdir_p(g_state_dir, 0755);

    if (strcmp(command, "version") == 0) {
        printf("v5netd %s\n", V5NETD_VERSION);
        return 0;
    }
    if (strcmp(command, "validate") == 0) {
        char *json = malloc(JSON_MAX);
        int rc = load_model();
        if (json == NULL) {
            return 1;
        }
        if (rc == 0) {
            if (nm_model_json(&g_model, json, JSON_MAX) != 0) {
                free(json);
                return 1;
            }
            fputs(json, stdout);
            free(json);
            return 0;
        }
        {
            char out[768];
            snprintf(out, sizeof(out), "{\"schema\":\"v5.net.validate.v1\",\"ok\":false,\"error\":\"%s\"}\n",
                     g_model.err);
            fputs(out, stdout);
        }
        free(json);
        return 2;
    }
    if (strcmp(command, "help") == 0) {
        usage(argv[0]);
        return 0;
    }
    if (strcmp(command, "check-policy") == 0) {
        /* The control plane's checker for the "wan" domain: the document is
         * parsed by the same code the daemon runs, so a page cannot save
         * something the arbiter would refuse at the next reconcile. */
        struct nm_wan_policy pol;
        char json[512];
        const char *file = check_file;

        if (file == NULL) {
            fprintf(stderr, "v5netd: check-policy needs a file path\n");
            return 2;
        }
        if (nm_wan_policy_read(file, &pol) != 0) {
            printf("{\"ok\":false,\"error\":\"%s\"}\n", pol.err);
            return 2;
        }
        (void)nm_wan_policy_json(&pol, json, sizeof(json));
        printf("{\"ok\":true,\"policy\":%s}\n", json);
        return 0;
    }
    /* status answers over the running daemon's socket, so a missing or broken
     * model on this host must not stop an operator (or a probe) from asking. */
    if (strcmp(command, "status") == 0) {
        /* no model needed */
    } else if (load_model() != 0) {
        fprintf(stderr, "v5netd: %s\n", g_last_error);
        if (strcmp(command, "run") != 0) {
            return 2;
        }
    }
    /* Take the plan-file marks now: the model was just loaded from disk, so
     * the first tick must not reload for a change this process already has. */
    (void)plans_changed();
    if (strcmp(command, "dump") == 0) {
        struct nl_state st;
        char err[NL_ERRLEN];
        char *json = malloc(JSON_MAX);
        int rc = 1;
        if (json != NULL && read_state(&st, err, sizeof(err)) == 0) {
            if (nm_state_json(&st, json, JSON_MAX) == 0) {
                fputs(json, stdout);
                rc = 0;
            }
            nl_state_free(&st);
        } else {
            fprintf(stderr, "v5netd: state read: %s\n", err);
        }
        free(json);
        return rc;
    }
    if (strcmp(command, "plan") == 0) {
        return print_plan_json();
    }
    if (strcmp(command, "apply") == 0) {
        struct apply_result res;
        char *json = malloc(JSON_MAX);
        /* A one-shot apply is the boot or a mode switch: it waits longer
         * than a resident tick for the lock, because failing here means a
         * boot log line and no convergence, not a retry in 15 s. */
        g_net_lock_wait_ms = NET_LOCK_WAIT_CLI_MS;
        int rc = reconcile(0, &res);
        g_last = res;
        if (json != NULL) {
            if (status_json(json, JSON_MAX) == 0) {
                fputs(json, stdout);
            }
            free(json);
        }
        publish_facts();
        return rc == 0 ? 0 : 1;
    }
    if (strcmp(command, "status") == 0) {
        struct sockaddr_un sa2;
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        char buf[JSON_MAX + 128];
        size_t used = 0;
        if (fd < 0) {
            fprintf(stderr, "v5netd: socket: %s\n", strerror(errno));
            return 1;
        }
        if (strlen(g_socket_path) >= sizeof(sa2.sun_path)) {
            fprintf(stderr, "v5netd: socket path too long\n");
            close(fd);
            return 2;
        }
        memset(&sa2, 0, sizeof(sa2));
        sa2.sun_family = AF_UNIX;
        memcpy(sa2.sun_path, g_socket_path, strlen(g_socket_path) + 1);
        if (connect(fd, (struct sockaddr *)&sa2, sizeof(sa2)) != 0) {
            fprintf(stderr, "v5netd: %s: %s\n", g_socket_path, strerror(errno));
            close(fd);
            return 3;
        }
        {
            struct timeval tv;

            tv.tv_sec = CLI_WAIT_MS / 1000;
            tv.tv_usec = (CLI_WAIT_MS % 1000) * 1000;
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        }
        if (send_all(fd, "STATUS\n") != 0) {
            close(fd);
            return 1;
        }
        /* The daemon closes after the reply, so EOF ends the answer. The read
         * deadline is the fallback for a daemon that is wedged or stopped
         * mid-reply: an operator's probe must fail, never hang (measured
         * 2026-11-17: a client blocked in unix_stream_read_generic for good). */
        for (;;) {
            ssize_t n = read(fd, buf + used, sizeof(buf) - used - 1);
            if (n == 0) {
                break;
            }
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fprintf(stderr, "v5netd: status: %s after %d ms\n",
                        (errno == EAGAIN || errno == EWOULDBLOCK) ? "no reply"
                                                                  : strerror(errno),
                        CLI_WAIT_MS);
                close(fd);
                return 4;
            }
            used += (size_t)n;
            if (used + 1 >= sizeof(buf)) {
                break;
            }
        }
        close(fd);
        buf[used] = '\0';
        if (strncmp(buf, "OK ", 3) == 0) {
            char *body = strchr(buf, '\n');
            fputs(body != NULL ? body + 1 : buf, stdout);
            return 0;
        }
        fputs(buf, stdout);
        return 1;
    }
    if (strcmp(command, "run") != 0) {
        fprintf(stderr, "v5netd: unknown command %s\n", command);
        usage(argv[0]);
        return 2;
    }
    g_generation = 1;
    if (g_have_model) {
        struct apply_result res;
        (void)reconcile(0, &res);
        g_last = res;
        logmsg("initial reconcile: attempted=%d ok=%d failed=%d converged=%d", res.attempted,
               res.ok, res.failed, g_converged);
        publish_facts();
    }
    {
        int rc = serve();
        nm_plan_free(g_plan);
        return rc;
    }
}
