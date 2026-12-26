/* Event-driven multi-WAN active probe daemon for LG6151M.
 *
 * Uses RTNETLINK for instant carrier-down failover, SOCK_RAW ICMP / UDP:53
 * bound with SO_BINDTODEVICE for zero-fork probing, and NETLINK_NETFILTER
 * (CTNETLINK) for native dead-WAN conntrack flushing.
 *
 * MIT License.
 */
#define _GNU_SOURCE

#include "wanprobe_core.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef IFF_LOWER_UP
#define IFF_LOWER_UP 0x10000
#endif

#ifndef NFNETLINK_V0
#define NFNETLINK_V0 0
#endif

#ifndef IPCTNL_MSG_CT_NEW
#define IPCTNL_MSG_CT_NEW 0
#define IPCTNL_MSG_CT_GET 1
#define IPCTNL_MSG_CT_DELETE 2
#endif

#define WP_EXIT_RELOAD 75
#define WP_MAX_TARGETS 8
#define WP_MAX_CT_DEL 4096

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;

static void on_sig(int sig)
{
    if (sig == SIGHUP)
        g_reload = 1;
    else
        g_stop = 1;
}

static uint64_t now_mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int parse_uint(const char *s, unsigned *out)
{
    char *end = NULL;
    unsigned long v;

    if (!s || !*s)
        return -1;
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0')
        return -1;
    *out = (unsigned)v;
    return 0;
}

struct wp_cfg {
    const char *primary_iface;
    const char *primary_dev;
    const char *primary_gw;
    const char *primary_ip;
    int primary_up;
    unsigned primary_metric;
    unsigned demote_metric;
    const char *backup_iface;
    const char *backup_dev;
    const char *backup_ip;
    int backup_up;
    const char *target;
    unsigned interval_ms;
    unsigned timeout_ms;
    unsigned fail_thresh;
    unsigned recover_thresh;
    const char *state_file;
    const char *resolv_file;
    const char *hook;
    const char *flush_ct_ip;
    const char *mode;
    struct wp_member_spec members[WP_MAX_MEMBERS];
    size_t member_count;
};

struct ct_entry {
    uint8_t *tuple;
    size_t tuple_len;
    uint32_t id_be;
    int has_id;
};

static const struct nlattr *nla_next_safe(const struct nlattr *nla, size_t *rem)
{
    size_t step;
    if (*rem < sizeof(*nla) || nla->nla_len < sizeof(*nla) || nla->nla_len > *rem)
        return NULL;
    step = (size_t)NLMSG_ALIGN(nla->nla_len);
    if (step > *rem)
        step = *rem;
    *rem -= step;
    return (const struct nlattr *)((const uint8_t *)nla + step);
}

static int nla_tuple_match_ip(const void *data, size_t len, uint16_t ip_attr, uint32_t target_be)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t rem = len;

    while (rem >= sizeof(struct nlattr)) {
        const struct nlattr *a = (const struct nlattr *)p;
        size_t alen, payload_len;
        if (a->nla_len < sizeof(struct nlattr) || a->nla_len > rem)
            break;
        payload_len = (size_t)a->nla_len - sizeof(struct nlattr);
        if ((a->nla_type & 0x3fffU) == CTA_TUPLE_IP) {
            const uint8_t *ip_p = p + sizeof(struct nlattr);
            size_t ip_rem = payload_len;
            while (ip_rem >= sizeof(struct nlattr)) {
                const struct nlattr *ia = (const struct nlattr *)ip_p;
                size_t ialen, ip_plen;
                if (ia->nla_len < sizeof(struct nlattr) || ia->nla_len > ip_rem)
                    break;
                ip_plen = (size_t)ia->nla_len - sizeof(struct nlattr);
                if ((ia->nla_type & 0x3fffU) == ip_attr && ip_plen == 4) {
                    uint32_t got;
                    memcpy(&got, ip_p + sizeof(struct nlattr), 4);
                    if (got == target_be)
                        return 1;
                }
                ialen = (size_t)NLMSG_ALIGN(ia->nla_len);
                if (ialen > ip_rem)
                    break;
                ip_p += ialen;
                ip_rem -= ialen;
            }
        }
        alen = (size_t)NLMSG_ALIGN(a->nla_len);
        if (alen > rem)
            break;
        p += alen;
        rem -= alen;
    }
    return 0;
}

static size_t nla_put(uint8_t *buf, size_t off, size_t cap, uint16_t type,
                      const void *data, size_t len)
{
    size_t total = (size_t)NLMSG_ALIGN(sizeof(struct nlattr) + len);
    struct nlattr *a;

    if (off + total > cap)
        return 0;
    a = (struct nlattr *)(buf + off);
    a->nla_len = (uint16_t)(sizeof(struct nlattr) + len);
    a->nla_type = type;
    if (len > 0 && data)
        memcpy(buf + off + sizeof(struct nlattr), data, len);
    if (total > sizeof(struct nlattr) + len)
        memset(buf + off + sizeof(struct nlattr) + len, 0,
               total - (sizeof(struct nlattr) + len));
    return off + total;
}

static int ct_delete_one(int fd, uint32_t seq, const struct ct_entry *e)
{
    uint8_t req[1024];
    struct nlmsghdr *nlh = (struct nlmsghdr *)req;
    struct nfgenmsg *nfg = (struct nfgenmsg *)(req + sizeof(*nlh));
    size_t off = sizeof(*nlh) + sizeof(*nfg);
    struct sockaddr_nl dst;
    uint8_t resp[256];
    ssize_t n;

    memset(req, 0, sizeof(*nlh) + sizeof(*nfg));
    nfg->nfgen_family = AF_INET;
    nfg->version = NFNETLINK_V0;
    nfg->res_id = 0;

    off = nla_put(req, off, sizeof req, (uint16_t)(CTA_TUPLE_ORIG | NLA_F_NESTED),
                  e->tuple, e->tuple_len);
    if (off == 0)
        return -1;
    if (e->has_id) {
        uint32_t id_net = e->id_be;
        off = nla_put(req, off, sizeof req, CTA_ID, &id_net, sizeof id_net);
        if (off == 0)
            return -1;
    }

    nlh->nlmsg_len = (uint32_t)off;
    nlh->nlmsg_type = (uint16_t)((NFNL_SUBSYS_CTNETLINK << 8) | IPCTNL_MSG_CT_DELETE);
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    nlh->nlmsg_seq = seq;

    memset(&dst, 0, sizeof dst);
    dst.nl_family = AF_NETLINK;
    if (sendto(fd, req, off, 0, (struct sockaddr *)&dst, sizeof dst) < 0)
        return -1;

    while ((n = recv(fd, resp, sizeof resp, 0)) > 0) {
        const struct nlmsghdr *rh = (const struct nlmsghdr *)resp;
        if (n < (ssize_t)sizeof(*rh))
            break;
        if (rh->nlmsg_type == NLMSG_ERROR && n >= (ssize_t)(sizeof(*rh) + sizeof(struct nlmsgerr))) {
            const struct nlmsgerr *err = (const struct nlmsgerr *)(resp + sizeof(*rh));
            return err->error == 0 ? 1 : (err->error == -ENOENT ? 0 : -1);
        }
    }
    return 0;
}

static int wp_flush_conntrack_v4(const char *ip_str)
{
    struct in_addr addr;
    uint32_t target_be;
    int dump_fd = -1, del_fd = -1;
    struct sockaddr_nl dst;
    uint8_t req[64];
    struct nlmsghdr *nlh = (struct nlmsghdr *)req;
    struct nfgenmsg *nfg = (struct nfgenmsg *)(req + sizeof(*nlh));
    struct ct_entry *list = NULL;
    size_t count = 0, cap = 0, i;
    uint8_t buf[32768];
    int flushed = 0;
    int done = 0;
    struct timeval tv;

    if (!ip_str || !*ip_str || inet_pton(AF_INET, ip_str, &addr) != 1)
        return 0;
    target_be = addr.s_addr;

    dump_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
    if (dump_fd < 0)
        return -1;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    (void)setsockopt(dump_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    memset(req, 0, sizeof req);
    nlh->nlmsg_len = (uint32_t)(sizeof(*nlh) + sizeof(*nfg));
    nlh->nlmsg_type = (uint16_t)((NFNL_SUBSYS_CTNETLINK << 8) | IPCTNL_MSG_CT_GET);
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    nlh->nlmsg_seq = 1;
    nfg->nfgen_family = AF_INET;
    nfg->version = NFNETLINK_V0;
    nfg->res_id = 0;

    memset(&dst, 0, sizeof dst);
    dst.nl_family = AF_NETLINK;
    if (sendto(dump_fd, req, nlh->nlmsg_len, 0, (struct sockaddr *)&dst, sizeof dst) < 0) {
        close(dump_fd);
        return -1;
    }

    while (!done) {
        ssize_t n = recv(dump_fd, buf, sizeof buf, 0);
        const struct nlmsghdr *h;
        size_t rem;

        if (n <= 0)
            break;
        rem = (size_t)n;
        for (h = (const struct nlmsghdr *)buf; rem >= sizeof(*h); ) {
            size_t mlen = (size_t)h->nlmsg_len;
            if (mlen < sizeof(*h) || mlen > rem)
                break;
            if (h->nlmsg_type == NLMSG_DONE) {
                done = 1;
                break;
            }
            if (h->nlmsg_type == NLMSG_ERROR) {
                done = 1;
                break;
            }
            if (h->nlmsg_type == (uint16_t)((NFNL_SUBSYS_CTNETLINK << 8) | IPCTNL_MSG_CT_NEW) &&
                mlen > sizeof(*h) + sizeof(struct nfgenmsg)) {
                const uint8_t *ap = (const uint8_t *)h + sizeof(*h) + sizeof(struct nfgenmsg);
                size_t arem = mlen - sizeof(*h) - sizeof(struct nfgenmsg);
                const struct nlattr *a = (const struct nlattr *)ap;
                const void *orig_ptr = NULL;
                size_t orig_len = 0;
                uint32_t id_be = 0;
                int has_id = 0;
                int match = 0;

                while (a && arem >= sizeof(*a)) {
                    size_t plen;
                    const struct nlattr *next;
                    if (a->nla_len < sizeof(*a) || a->nla_len > arem)
                        break;
                    plen = (size_t)a->nla_len - sizeof(*a);
                    uint16_t t = (uint16_t)(a->nla_type & 0x3fffU);
                    if (t == CTA_TUPLE_ORIG) {
                        orig_ptr = (const uint8_t *)a + sizeof(*a);
                        orig_len = plen;
                        if (nla_tuple_match_ip(orig_ptr, orig_len, CTA_IP_V4_SRC, target_be))
                            match = 1;
                    } else if (t == CTA_TUPLE_REPLY) {
                        if (nla_tuple_match_ip((const uint8_t *)a + sizeof(*a), plen, CTA_IP_V4_DST, target_be))
                            match = 1;
                    } else if (t == CTA_ID && plen == 4) {
                        memcpy(&id_be, (const uint8_t *)a + sizeof(*a), 4);
                        has_id = 1;
                    }
                    next = nla_next_safe(a, &arem);
                    a = next;
                }

                if (match && orig_ptr && orig_len > 0 && count < WP_MAX_CT_DEL) {
                    if (count == cap) {
                        size_t ncap = cap ? cap * 2 : 64;
                        struct ct_entry *nlist;
                        if (ncap > WP_MAX_CT_DEL)
                            ncap = WP_MAX_CT_DEL;
                        nlist = (struct ct_entry *)realloc(list, ncap * sizeof(*list));
                        if (!nlist)
                            break;
                        list = nlist;
                        cap = ncap;
                    }
                    list[count].tuple = (uint8_t *)malloc(orig_len);
                    if (list[count].tuple) {
                        memcpy(list[count].tuple, orig_ptr, orig_len);
                        list[count].tuple_len = orig_len;
                        list[count].id_be = id_be;
                        list[count].has_id = has_id;
                        count++;
                    }
                }
            }
            mlen = (size_t)NLMSG_ALIGN(mlen);
            if (mlen > rem)
                break;
            h = (const struct nlmsghdr *)((const uint8_t *)h + mlen);
            rem -= mlen;
        }
    }
    close(dump_fd);

    if (count > 0) {
        del_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
        if (del_fd >= 0) {
            (void)setsockopt(del_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            for (i = 0; i < count; i++) {
                int r = ct_delete_one(del_fd, (uint32_t)(i + 10), &list[i]);
                if (r > 0)
                    flushed += r;
            }
            close(del_fd);
        }
    }

    for (i = 0; i < count; i++)
        free(list[i].tuple);
    free(list);
    return flushed;
}

static int run_cmd(char *const argv[])
{
    pid_t pid;
    int status = 0;

    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > 2)
                close(devnull);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void apply_default_route(const struct wp_cfg *cfg, unsigned new_metric, unsigned old_metric)
{
    char new_m[16], old_m[16];
    snprintf(new_m, sizeof new_m, "%u", new_metric);
    snprintf(old_m, sizeof old_m, "%u", old_metric);

    if (cfg->primary_gw && cfg->primary_gw[0]) {
        char *rep[] = { "ip", "route", "replace", "default", "via", (char *)cfg->primary_gw,
                        "dev", (char *)cfg->primary_dev, "metric", new_m, NULL };
        char *del[] = { "ip", "route", "del", "default", "via", (char *)cfg->primary_gw,
                        "dev", (char *)cfg->primary_dev, "metric", old_m, NULL };
        (void)run_cmd(rep);
        if (old_metric != new_metric)
            (void)run_cmd(del);
    } else if (cfg->primary_ip && cfg->primary_ip[0]) {
        char *rep[] = { "ip", "route", "replace", "default", "dev", (char *)cfg->primary_dev,
                        "scope", "link", "src", (char *)cfg->primary_ip, "metric", new_m, NULL };
        char *del[] = { "ip", "route", "del", "default", "dev", (char *)cfg->primary_dev,
                        "scope", "link", "src", (char *)cfg->primary_ip, "metric", old_m, NULL };
        (void)run_cmd(rep);
        if (old_metric != new_metric)
            (void)run_cmd(del);
    } else {
        char *rep[] = { "ip", "route", "replace", "default", "dev", (char *)cfg->primary_dev,
                        "scope", "link", "metric", new_m, NULL };
        char *del[] = { "ip", "route", "del", "default", "dev", (char *)cfg->primary_dev,
                        "scope", "link", "metric", old_m, NULL };
        (void)run_cmd(rep);
        if (old_metric != new_metric)
            (void)run_cmd(del);
    }
}

static enum wp_state load_initial_state(const struct wp_cfg *cfg)
{
    FILE *fp = fopen(cfg->state_file, "r");
    char line[256];
    char seen_iface[64] = "";
    enum wp_state st = WP_DOWN;

    if (!fp)
        return WP_DOWN;

    while (fgets(line, sizeof line, fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (strncmp(line, "primary_iface=", 14) == 0) {
            snprintf(seen_iface, sizeof seen_iface, "%.63s", line + 14);
        } else if (strncmp(line, "primary_state=", 14) == 0) {
            if (strcmp(line + 14, "demoted") == 0)
                st = WP_DEMOTED;
            else if (strcmp(line + 14, "healthy") == 0)
                st = WP_HEALTHY;
            else
                st = WP_DOWN;
        }
    }
    fclose(fp);

    if (seen_iface[0] && strcmp(seen_iface, cfg->primary_iface) != 0)
        return WP_DOWN;
    return st;
}

static const char *active_uplink_name(const struct wp_cfg *cfg, enum wp_state st)
{
    if (st == WP_DOWN || st == WP_DEMOTED) {
        if (cfg->backup_up && cfg->backup_iface && cfg->backup_iface[0])
            return cfg->backup_iface;
        return st == WP_DEMOTED ? cfg->primary_iface : "none";
    }
    return cfg->primary_iface;
}

static void write_state(const struct wp_cfg *cfg, const struct wp_fsm *fsm,
                        unsigned cur_metric, uint64_t last_switch_ms,
                        int ct_flushed, const char *trigger)
{
    char tmp[512];
    FILE *fp;
    const char *active = active_uplink_name(cfg, fsm->state);
    unsigned long long epoch = (unsigned long long)time(NULL);

    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", cfg->state_file, (long)getpid());
    fp = fopen(tmp, "w");
    if (!fp)
        return;

    fprintf(fp, "enabled=1\n");
    fprintf(fp, "primary_iface=%s\n", cfg->primary_iface);
    fprintf(fp, "primary_dev=%s\n", cfg->primary_dev);
    fprintf(fp, "primary_up=%d\n", cfg->primary_up);
    fprintf(fp, "primary_gw=%s\n", cfg->primary_gw);
    fprintf(fp, "primary_state=%s\n", wp_state_name(fsm->state));
    fprintf(fp, "primary_metric=%u\n", cur_metric);
    fprintf(fp, "fail_count=%u\n", fsm->fail_count);
    fprintf(fp, "pass_count=%u\n", fsm->pass_count);
    fprintf(fp, "backup_iface=%s\n", cfg->backup_iface);
    fprintf(fp, "backup_dev=%s\n", cfg->backup_dev);
    fprintf(fp, "backup_up=%d\n", cfg->backup_up);
    fprintf(fp, "active_uplink=%s\n", active);
    fprintf(fp, "epoch=%llu\n", epoch);
    fprintf(fp, "last_switch_ms=%llu\n", (unsigned long long)last_switch_ms);
    fprintf(fp, "conntrack_flushed=%d\n", ct_flushed);
    fprintf(fp, "trigger=%s\n", trigger ? trigger : "probe");
    fflush(fp);
    fclose(fp);
    (void)rename(tmp, cfg->state_file);
}

static char *read_file_text(const char *path)
{
    FILE *fp = fopen(path, "r");
    char *buf = NULL;
    size_t cap = 4096, len = 0;

    if (!fp)
        return NULL;
    buf = (char *)malloc(cap);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    while (!feof(fp)) {
        size_t n;
        if (len + 1024 >= cap) {
            size_t ncap = cap * 2;
            char *nb;
            if (ncap > 65536)
                break;
            nb = (char *)realloc(buf, ncap);
            if (!nb)
                break;
            buf = nb;
            cap = ncap;
        }
        n = fread(buf + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0)
            break;
    }
    buf[len] = '\0';
    fclose(fp);
    return buf;
}

static int resolve_targets(const struct wp_cfg *cfg, char out[][16],
                           int *use_dns, size_t max_out)
{
    size_t count = 0;

    *use_dns = 0;
    if (!cfg->target || !*cfg->target || strcmp(cfg->target, "auto") == 0) {
        char *txt = read_file_text(cfg->resolv_file);
        if (!txt)
            txt = read_file_text("/tmp/resolv.conf.d/resolv.conf.auto");
        if (txt) {
            count = wp_parse_resolv_iface(txt, cfg->primary_iface, out, max_out > 2 ? 2 : max_out);
            free(txt);
            if (count > 0) {
                *use_dns = 1;
                return (int)count;
            }
        }
        if (cfg->primary_gw && wp_is_valid_ipv4(cfg->primary_gw)) {
            snprintf(out[0], 16, "%s", cfg->primary_gw);
            return 1;
        }
        return 0;
    }

    if (strcmp(cfg->target, "gateway") == 0) {
        if (cfg->primary_gw && wp_is_valid_ipv4(cfg->primary_gw)) {
            snprintf(out[0], 16, "%s", cfg->primary_gw);
            return 1;
        }
        return 0;
    }

    {
        const char *p = cfg->target;
        while (*p && count < max_out) {
            char tok[16];
            size_t tlen = 0;
            while (*p == ' ' || *p == ',' || *p == '\t')
                p++;
            while (*p && *p != ' ' && *p != ',' && *p != '\t' && tlen < sizeof tok - 1)
                tok[tlen++] = *p++;
            tok[tlen] = '\0';
            if (wp_is_valid_ipv4(tok)) {
                snprintf(out[count], 16, "%s", tok);
                count++;
            } else if (strcmp(tok, "gateway") == 0 && cfg->primary_gw && wp_is_valid_ipv4(cfg->primary_gw)) {
                snprintf(out[count], 16, "%s", cfg->primary_gw);
                count++;
            }
        }
    }
    return (int)count;
}

static int open_bound_sock(int type, int proto, const char *dev)
{
    int fd = socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, proto);
    if (fd < 0)
        return -1;
    if (dev && *dev) {
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, (socklen_t)(strlen(dev) + 1)) != 0) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

static int open_rtnetlink(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    struct sockaddr_nl addr;

    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof addr);
    addr.nl_family = AF_NETLINK;
    addr.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV4_ROUTE;
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void handle_transition(const struct wp_cfg *cfg, const struct wp_fsm *fsm,
                              enum wp_action act, const char *trigger,
                              uint64_t *last_switch_ms, int *last_ct_flushed,
                              unsigned *cur_metric)
{
    uint64_t t0 = now_mono_ms();
    int ct = 0;
    const char *active;
    const char *dead_iface, *dead_dev, *dead_ip;

    if (act == WP_ACT_DEMOTE) {
        apply_default_route(cfg, cfg->demote_metric, cfg->primary_metric);
        *cur_metric = cfg->demote_metric;
        dead_iface = cfg->primary_iface;
        dead_dev = cfg->primary_dev;
        dead_ip = cfg->primary_ip;
    } else {
        apply_default_route(cfg, cfg->primary_metric, cfg->demote_metric);
        *cur_metric = cfg->primary_metric;
        dead_iface = cfg->backup_iface;
        dead_dev = cfg->backup_dev;
        dead_ip = cfg->backup_ip;
    }

    active = active_uplink_name(cfg, fsm->state);
    /* Flush nft flowtable BEFORE deleting conntrack entries so hardware-
     * offloaded flows clear IPS_OFFLOAD_BIT and CTNETLINK delete succeeds. */
    if (cfg->hook && cfg->hook[0]) {
        char *argv[] = {
            (char *)cfg->hook,
            "on-switch",
            (char *)active,
            (char *)(dead_iface ? dead_iface : ""),
            (char *)(dead_dev ? dead_dev : ""),
            (char *)(dead_ip ? dead_ip : ""),
            (char *)(trigger ? trigger : "probe"),
            NULL
        };
        (void)run_cmd(argv);
    }

    ct = wp_flush_conntrack_v4(dead_ip);
    if (ct < 0)
        ct = 0;

    *last_ct_flushed = ct;
    *last_switch_ms = now_mono_ms() - t0;
    write_state(cfg, fsm, *cur_metric, *last_switch_ms, ct, trigger);
}

static int drain_rtnetlink(int nl_fd, unsigned primary_idx, unsigned backup_idx,
                           int *carrier_event, int *addr_changed)
{
    uint8_t buf[8192];
    ssize_t n;
    int got = 0;

    *carrier_event = 0;
    *addr_changed = 0;

    while ((n = recv(nl_fd, buf, sizeof buf, 0)) > 0) {
        const struct nlmsghdr *h = (const struct nlmsghdr *)buf;
        size_t rem = (size_t)n;
        got = 1;
        while (rem >= sizeof(*h)) {
            size_t mlen = (size_t)h->nlmsg_len;
            if (mlen < sizeof(*h) || mlen > rem)
                break;
            if ((h->nlmsg_type == RTM_NEWLINK || h->nlmsg_type == RTM_DELLINK) &&
                mlen >= sizeof(*h) + sizeof(struct ifinfomsg)) {
                const struct ifinfomsg *ifi = (const struct ifinfomsg *)((const uint8_t *)h + sizeof(*h));
                if (primary_idx != 0 && (unsigned)ifi->ifi_index == primary_idx) {
                    if (h->nlmsg_type == RTM_DELLINK ||
                        !(ifi->ifi_flags & IFF_UP) ||
                        !(ifi->ifi_flags & IFF_LOWER_UP)) {
                        *carrier_event = -1;
                    } else {
                        *carrier_event = 1;
                    }
                }
            } else if ((h->nlmsg_type == RTM_NEWADDR || h->nlmsg_type == RTM_DELADDR) &&
                       mlen >= sizeof(*h) + sizeof(struct ifaddrmsg)) {
                const struct ifaddrmsg *ifa = (const struct ifaddrmsg *)((const uint8_t *)h + sizeof(*h));
                if ((primary_idx != 0 && (unsigned)ifa->ifa_index == primary_idx) ||
                    (backup_idx != 0 && (unsigned)ifa->ifa_index == backup_idx)) {
                    *addr_changed = 1;
                }
            }
            mlen = (size_t)NLMSG_ALIGN(mlen);
            if (mlen > rem)
                break;
            h = (const struct nlmsghdr *)((const uint8_t *)h + mlen);
            rem -= mlen;
        }
    }
    return got;
}

static void close_udp_fds(int fds[WP_MAX_TARGETS])
{
    int i;
    for (i = 0; i < WP_MAX_TARGETS; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
            fds[i] = -1;
        }
    }
}

static int open_connected_udp_probe(const char *dev, const char *ip_str)
{
    struct sockaddr_in dst;
    int fd;

    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    if (inet_pton(AF_INET, ip_str, &dst.sin_addr) != 1)
        return -1;

    fd = open_bound_sock(SOCK_DGRAM, IPPROTO_UDP, dev);
    if (fd < 0)
        return -1;
    if (connect(fd, (struct sockaddr *)&dst, sizeof dst) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int run_daemon(const struct wp_cfg *cfg)
{
    struct wp_fsm fsm;
    enum wp_state orig_state;
    enum wp_state init_state;
    int nl_fd = -1, icmp_fd = -1;
    int udp_fds[WP_MAX_TARGETS];
    unsigned primary_idx = 0, backup_idx = 0;
    unsigned cur_metric = cfg->primary_metric;
    uint64_t last_switch_ms = 0;
    int last_ct = 0;
    const char *last_trigger = "start";
    uint16_t probe_id = (uint16_t)(getpid() & 0xffffU);
    uint16_t seq = 0;
    int probe_inflight = 0;
    int probe_use_dns = 0;
    uint64_t probe_deadline = 0;
    uint64_t next_probe_at = 0;
    char targets[WP_MAX_TARGETS][16];
    int target_count = 0;
    int i;

    for (i = 0; i < WP_MAX_TARGETS; i++)
        udp_fds[i] = -1;

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGHUP, on_sig);

    orig_state = load_initial_state(cfg);
    init_state = orig_state;
    if (!cfg->primary_up || !cfg->primary_dev[0]) {
        wp_fsm_init(&fsm, WP_DOWN, cfg->fail_thresh, cfg->recover_thresh);
        write_state(cfg, &fsm, cfg->primary_metric, 0, 0, "primary_down");
    } else {
        if (init_state == WP_DOWN)
            init_state = WP_HEALTHY;
        wp_fsm_init(&fsm, init_state, cfg->fail_thresh, cfg->recover_thresh);
        cur_metric = (fsm.state == WP_DEMOTED) ? cfg->demote_metric : cfg->primary_metric;
        if (fsm.state == WP_DEMOTED)
            apply_default_route(cfg, cfg->demote_metric, cfg->primary_metric);
        write_state(cfg, &fsm, cur_metric, 0, 0, "start");
    }
    if (fsm.state != orig_state && cfg->hook && cfg->hook[0]) {
        char *sync_argv[] = { (char *)cfg->hook, "sync-dns", NULL };
        (void)run_cmd(sync_argv);
        if (fsm.state == WP_HEALTHY && cfg->primary_dev[0]) {
            char *v6_argv[] = { (char *)cfg->hook, "sync-v6", "recover", (char *)cfg->primary_dev, NULL };
            (void)run_cmd(v6_argv);
        }
    }

    primary_idx = cfg->primary_dev[0] ? if_nametoindex(cfg->primary_dev) : 0;
    backup_idx = cfg->backup_dev[0] ? if_nametoindex(cfg->backup_dev) : 0;
    nl_fd = open_rtnetlink();

    if (cfg->primary_up && cfg->primary_dev[0]) {
        icmp_fd = open_bound_sock(SOCK_RAW, IPPROTO_ICMP, cfg->primary_dev);
    }

    next_probe_at = now_mono_ms();

    while (!g_stop && !g_reload) {
        struct pollfd fds[2 + WP_MAX_TARGETS];
        nfds_t nfds = 0;
        int idx_nl = -1, idx_icmp = -1;
        int idx_udp[WP_MAX_TARGETS];
        uint64_t now = now_mono_ms();
        int timeout_ms = 1000;
        int rc;

        for (i = 0; i < WP_MAX_TARGETS; i++)
            idx_udp[i] = -1;

        if (!probe_inflight && cfg->primary_up && cfg->primary_dev[0] && now >= next_probe_at) {
            target_count = resolve_targets(cfg, targets, &probe_use_dns, WP_MAX_TARGETS);
            if (target_count > 0) {
                int sent = 0;
                seq++;
                if (probe_use_dns) {
                    uint8_t q[64];
                    size_t qlen = wp_dns_build_probe(q, sizeof q, seq);
                    close_udp_fds(udp_fds);
                    for (i = 0; i < target_count && i < WP_MAX_TARGETS; i++) {
                        int ufd = open_connected_udp_probe(cfg->primary_dev, targets[i]);
                        if (ufd >= 0) {
                            if (send(ufd, q, qlen, 0) > 0) {
                                udp_fds[i] = ufd;
                                sent++;
                            } else {
                                close(ufd);
                            }
                        }
                    }
                } else if (icmp_fd >= 0) {
                    uint8_t pkt[32];
                    size_t plen = wp_icmp_build_echo(pkt, sizeof pkt, probe_id, seq, now);
                    for (i = 0; i < target_count; i++) {
                        struct sockaddr_in dst;
                        memset(&dst, 0, sizeof dst);
                        dst.sin_family = AF_INET;
                        if (inet_pton(AF_INET, targets[i], &dst.sin_addr) == 1) {
                            if (sendto(icmp_fd, pkt, plen, 0, (struct sockaddr *)&dst, sizeof dst) > 0)
                                sent++;
                        }
                    }
                }
                if (sent > 0) {
                    probe_inflight = 1;
                    probe_deadline = now + cfg->timeout_ms;
                } else {
                    enum wp_action act = wp_fsm_step(&fsm, WP_EV_PROBE_FAIL, cfg->backup_up);
                    last_trigger = "send_fail";
                    if (act != WP_ACT_NONE)
                        handle_transition(cfg, &fsm, act, last_trigger, &last_switch_ms, &last_ct, &cur_metric);
                    else
                        write_state(cfg, &fsm, cur_metric, last_switch_ms, last_ct, last_trigger);
                    next_probe_at = now + cfg->interval_ms;
                }
            } else {
                next_probe_at = now + cfg->interval_ms;
            }
        }

        now = now_mono_ms();
        if (probe_inflight) {
            timeout_ms = (now < probe_deadline) ? (int)(probe_deadline - now) : 0;
        } else if (cfg->primary_up && cfg->primary_dev[0]) {
            timeout_ms = (now < next_probe_at) ? (int)(next_probe_at - now) : 0;
        } else {
            timeout_ms = 5000;
        }

        if (nl_fd >= 0) {
            idx_nl = (int)nfds;
            fds[nfds].fd = nl_fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (probe_inflight && !probe_use_dns && icmp_fd >= 0) {
            idx_icmp = (int)nfds;
            fds[nfds].fd = icmp_fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (probe_inflight && probe_use_dns) {
            for (i = 0; i < WP_MAX_TARGETS; i++) {
                if (udp_fds[i] >= 0) {
                    idx_udp[i] = (int)nfds;
                    fds[nfds].fd = udp_fds[i];
                    fds[nfds].events = POLLIN;
                    fds[nfds].revents = 0;
                    nfds++;
                }
            }
        }

        rc = poll(fds, nfds, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (idx_nl >= 0 && (fds[idx_nl].revents & POLLIN)) {
            int cev = 0, achange = 0;
            (void)drain_rtnetlink(nl_fd, primary_idx, backup_idx, &cev, &achange);
            if (cev < 0) {
                enum wp_action act = wp_fsm_step(&fsm, WP_EV_CARRIER_DOWN, cfg->backup_up);
                close_udp_fds(udp_fds);
                probe_inflight = 0;
                last_trigger = "carrier_down";
                if (act != WP_ACT_NONE)
                    handle_transition(cfg, &fsm, act, last_trigger, &last_switch_ms, &last_ct, &cur_metric);
                else
                    write_state(cfg, &fsm, cur_metric, last_switch_ms, last_ct, last_trigger);
                next_probe_at = now_mono_ms() + cfg->interval_ms;
            } else if (cev > 0) {
                (void)wp_fsm_step(&fsm, WP_EV_CARRIER_UP, cfg->backup_up);
                next_probe_at = now_mono_ms();
            }
            if (achange)
                g_reload = 1;
        }

        if (probe_inflight) {
            int got_ok = 0;
            if (idx_icmp >= 0 && (fds[idx_icmp].revents & POLLIN)) {
                uint8_t rbuf[512];
                ssize_t rn;
                while ((rn = recv(icmp_fd, rbuf, sizeof rbuf, 0)) > 0) {
                    if (wp_icmp_match_reply(rbuf, (size_t)rn, probe_id, seq, NULL)) {
                        got_ok = 1;
                        break;
                    }
                }
            }
            if (probe_use_dns) {
                for (i = 0; i < WP_MAX_TARGETS; i++) {
                    if (idx_udp[i] >= 0 && (fds[idx_udp[i]].revents & POLLIN)) {
                        uint8_t rbuf[512];
                        ssize_t rn;
                        while ((rn = recv(udp_fds[i], rbuf, sizeof rbuf, 0)) > 0) {
                            if (wp_dns_match_reply(rbuf, (size_t)rn, seq)) {
                                got_ok = 1;
                                break;
                            }
                        }
                    } else if (idx_udp[i] >= 0 &&
                               (fds[idx_udp[i]].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                        int so_err = 0;
                        socklen_t slen = sizeof so_err;
                        (void)getsockopt(udp_fds[i], SOL_SOCKET, SO_ERROR, &so_err, &slen);
                        close(udp_fds[i]);
                        udp_fds[i] = -1;
                    }
                }
                if (!got_ok) {
                    int any_open = 0;
                    for (i = 0; i < WP_MAX_TARGETS; i++) {
                        if (udp_fds[i] >= 0) {
                            any_open = 1;
                            break;
                        }
                    }
                    if (!any_open)
                        probe_deadline = now_mono_ms();
                }
            }

            if (got_ok) {
                enum wp_state before = fsm.state;
                unsigned before_pass = fsm.pass_count;
                enum wp_action act = wp_fsm_step(&fsm, WP_EV_PROBE_OK, cfg->backup_up);
                close_udp_fds(udp_fds);
                probe_inflight = 0;
                last_trigger = "probe_ok";
                if (act != WP_ACT_NONE)
                    handle_transition(cfg, &fsm, act, last_trigger, &last_switch_ms, &last_ct, &cur_metric);
                else if (before != fsm.state || before_pass != fsm.pass_count)
                    write_state(cfg, &fsm, cur_metric, last_switch_ms, last_ct, last_trigger);
                next_probe_at = now_mono_ms() + cfg->interval_ms;
            } else if (now_mono_ms() >= probe_deadline) {
                enum wp_action act = wp_fsm_step(&fsm, WP_EV_PROBE_FAIL, cfg->backup_up);
                close_udp_fds(udp_fds);
                probe_inflight = 0;
                last_trigger = "probe_timeout";
                if (act != WP_ACT_NONE)
                    handle_transition(cfg, &fsm, act, last_trigger, &last_switch_ms, &last_ct, &cur_metric);
                else
                    write_state(cfg, &fsm, cur_metric, last_switch_ms, last_ct, last_trigger);
                next_probe_at = now_mono_ms() + cfg->interval_ms;
            }
        }
    }

    close_udp_fds(udp_fds);
    if (nl_fd >= 0)
        close(nl_fd);
    if (icmp_fd >= 0)
        close(icmp_fd);
    return g_reload ? WP_EXIT_RELOAD : 0;
}

struct wp_member_rt {
    struct wp_member_spec spec;
    struct wp_fsm fsm;
    unsigned ifindex;
    unsigned cur_metric;
    int icmp_fd;
    int udp_fds[WP_MAX_TARGETS];
    int probe_inflight;
    int probe_use_dns;
    uint16_t probe_id;
    uint16_t seq;
    uint64_t sent_at_ms;
    uint64_t probe_deadline;
    uint64_t next_probe_at;
    uint32_t last_rtt_ms;
    int has_rtt;
    int target_count;
    char targets[WP_MAX_TARGETS][16];
};

static void apply_member_route(const struct wp_member_spec *spec,
                               unsigned new_metric, unsigned old_metric)
{
    char new_m[16], old_m[16];

    if (!spec || !spec->up || !spec->dev[0])
        return;
    snprintf(new_m, sizeof new_m, "%u", new_metric);
    snprintf(old_m, sizeof old_m, "%u", old_metric);

    if (spec->gw[0]) {
        char *rep[] = { "ip", "route", "replace", "default", "via", (char *)spec->gw,
                        "dev", (char *)spec->dev, "metric", new_m, NULL };
        char *del[] = { "ip", "route", "del", "default", "via", (char *)spec->gw,
                        "dev", (char *)spec->dev, "metric", old_m, NULL };
        (void)run_cmd(rep);
        if (old_metric != new_metric)
            (void)run_cmd(del);
    } else if (spec->ip[0]) {
        char *rep[] = { "ip", "route", "replace", "default", "dev", (char *)spec->dev,
                        "scope", "link", "src", (char *)spec->ip, "metric", new_m, NULL };
        char *del[] = { "ip", "route", "del", "default", "dev", (char *)spec->dev,
                        "scope", "link", "src", (char *)spec->ip, "metric", old_m, NULL };
        (void)run_cmd(rep);
        if (old_metric != new_metric)
            (void)run_cmd(del);
    } else {
        char *rep[] = { "ip", "route", "replace", "default", "dev", (char *)spec->dev,
                        "scope", "link", "metric", new_m, NULL };
        char *del[] = { "ip", "route", "del", "default", "dev", (char *)spec->dev,
                        "scope", "link", "metric", old_m, NULL };
        (void)run_cmd(rep);
        if (old_metric != new_metric)
            (void)run_cmd(del);
    }
}

static size_t balance_compute_selected(const struct wp_member_rt *members, size_t count,
                                       int *selected_out)
{
    struct wp_member_spec specs[WP_MAX_MEMBERS];
    enum wp_state states[WP_MAX_MEMBERS];
    size_t i;

    for (i = 0; i < count; i++) {
        specs[i] = members[i].spec;
        states[i] = members[i].fsm.state;
    }
    return wp_select_egress(specs, states, count, selected_out);
}

static void balance_format_csv(const struct wp_member_rt *members, size_t count,
                               const int *mask, char *out, size_t cap)
{
    size_t i, off = 0;

    out[0] = '\0';
    for (i = 0; i < count; i++) {
        if (mask[i]) {
            int n = snprintf(out + off, cap - off, "%s%s", off ? "," : "", members[i].spec.iface);
            if (n > 0 && (size_t)n < cap - off)
                off += (size_t)n;
        }
    }
    if (off == 0)
        snprintf(out, cap, "none");
}

static void balance_apply_main_routes(const struct wp_cfg *cfg,
                                      struct wp_member_rt *members, size_t count,
                                      const int *selected)
{
    size_t i;
    for (i = 0; i < count; i++) {
        struct wp_member_rt *m = &members[i];
        unsigned target_metric;
        if (m->spec.role == WP_ROLE_DISABLED || !m->spec.up || !m->spec.dev[0])
            continue;
        if (selected[i])
            target_metric = m->spec.base_metric;
        else if (m->fsm.state != WP_HEALTHY)
            target_metric = cfg->demote_metric;
        else
            target_metric = m->spec.base_metric;
        if (target_metric != m->cur_metric) {
            apply_member_route(&m->spec, target_metric, m->cur_metric);
            m->cur_metric = target_metric;
        }
    }
}

static int resolve_targets_for_member(const struct wp_cfg *cfg,
                                      const struct wp_member_spec *spec,
                                      char out[][16], int *use_dns,
                                      size_t max_out)
{
    size_t count = 0;

    *use_dns = 0;
    if (!cfg->target || !*cfg->target || strcmp(cfg->target, "auto") == 0) {
        char *txt = read_file_text(cfg->resolv_file);
        if (!txt)
            txt = read_file_text("/tmp/resolv.conf.d/resolv.conf.auto");
        if (txt) {
            count = wp_parse_resolv_iface(txt, spec->iface, out, max_out > 2 ? 2 : max_out);
            free(txt);
            if (count > 0) {
                *use_dns = 1;
                return (int)count;
            }
        }
        if (spec->gw[0] && wp_is_valid_ipv4(spec->gw)) {
            snprintf(out[0], 16, "%s", spec->gw);
            return 1;
        }
        return 0;
    }

    if (strcmp(cfg->target, "gateway") == 0) {
        if (spec->gw[0] && wp_is_valid_ipv4(spec->gw)) {
            snprintf(out[0], 16, "%s", spec->gw);
            return 1;
        }
        return 0;
    }

    {
        const char *p = cfg->target;
        while (*p && count < max_out) {
            char tok[16];
            size_t tlen = 0;
            while (*p == ' ' || *p == ',' || *p == '\t')
                p++;
            while (*p && *p != ' ' && *p != ',' && *p != '\t' && tlen < sizeof tok - 1)
                tok[tlen++] = *p++;
            tok[tlen] = '\0';
            if (wp_is_valid_ipv4(tok)) {
                snprintf(out[count], 16, "%s", tok);
                count++;
            } else if (strcmp(tok, "gateway") == 0 && spec->gw[0] && wp_is_valid_ipv4(spec->gw)) {
                snprintf(out[count], 16, "%s", spec->gw);
                count++;
            }
        }
    }
    return (int)count;
}

static enum wp_state load_member_initial_state(const char *state_file, const char *iface)
{
    FILE *fp = fopen(state_file, "r");
    char key[64];
    char line[256];
    size_t klen;
    enum wp_state st = WP_DOWN;

    if (!fp)
        return WP_DOWN;
    snprintf(key, sizeof key, "member_%.31s_state=", iface);
    klen = strlen(key);
    while (fgets(line, sizeof line, fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (strncmp(line, key, klen) == 0) {
            const char *val = line + klen;
            if (strcmp(val, "demoted") == 0)
                st = WP_DEMOTED;
            else if (strcmp(val, "healthy") == 0)
                st = WP_HEALTHY;
            else
                st = WP_DOWN;
            break;
        }
    }
    fclose(fp);
    return st;
}

static void balance_healthy_csv(const struct wp_member_rt *members, size_t count,
                                char *out, size_t cap,
                                size_t *healthy_cnt, size_t *weighted_cnt,
                                const char **sole_weighted_iface)
{
    size_t i, off = 0;
    size_t hcnt = 0, wcnt = 0;
    const char *sole_w = NULL;

    out[0] = '\0';
    for (i = 0; i < count; i++) {
        if (members[i].spec.role != WP_ROLE_DISABLED &&
            members[i].spec.up &&
            members[i].fsm.state == WP_HEALTHY) {
            int n;
            hcnt++;
            if (members[i].spec.role == WP_ROLE_ACTIVE && members[i].spec.weight > 0) {
                wcnt++;
                sole_w = members[i].spec.iface;
            }
            n = snprintf(out + off, cap - off, "%s%s", off ? "," : "", members[i].spec.iface);
            if (n > 0 && (size_t)n < cap - off)
                off += (size_t)n;
        }
    }
    if (off == 0)
        snprintf(out, cap, "none");
    if (healthy_cnt)
        *healthy_cnt = hcnt;
    if (weighted_cnt)
        *weighted_cnt = wcnt;
    if (sole_weighted_iface)
        *sole_weighted_iface = sole_w;
}

static void balance_write_state(const struct wp_cfg *cfg,
                                const struct wp_member_rt *members, size_t count,
                                const char *trigger, uint64_t last_switch_ms, int last_ct)
{
    char tmp[512];
    char healthy_csv[192];
    char selected_csv[192];
    int selected[WP_MAX_MEMBERS];
    size_t sel_cnt = 0, i;
    int failover_active = 0;
    const char *active_uplink = "none";
    const char *primary_iface = "wan";
    const char *primary_state = "down";
    FILE *fp;
    unsigned long long epoch = (unsigned long long)time(NULL);

    sel_cnt = balance_compute_selected(members, count, selected);
    balance_healthy_csv(members, count, healthy_csv, sizeof healthy_csv, NULL, NULL, NULL);
    balance_format_csv(members, count, selected, selected_csv, sizeof selected_csv);

    if (sel_cnt >= 2) {
        active_uplink = "balanced";
    } else if (sel_cnt == 1) {
        for (i = 0; i < count; i++) {
            if (selected[i]) {
                active_uplink = members[i].spec.iface;
                if (members[i].spec.role == WP_ROLE_STANDBY)
                    failover_active = 1;
                break;
            }
        }
    }

    /* Choose first active member as primary_iface for legacy compatibility. */
    if (count > 0)
        primary_iface = members[0].spec.iface;
    for (i = 0; i < count; i++) {
        if (members[i].spec.role == WP_ROLE_ACTIVE) {
            primary_iface = members[i].spec.iface;
            break;
        }
    }

    if (sel_cnt > 0 && !failover_active) {
        primary_state = "healthy";
    } else {
        for (i = 0; i < count; i++) {
            if (members[i].spec.role != WP_ROLE_DISABLED &&
                members[i].spec.up &&
                members[i].fsm.state == WP_DEMOTED) {
                primary_state = "demoted";
                break;
            }
        }
        if (strcmp(primary_state, "down") == 0 && failover_active)
            primary_state = "demoted";
    }

    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", cfg->state_file, (long)getpid());
    fp = fopen(tmp, "w");
    if (!fp)
        return;

    fprintf(fp, "enabled=1\n");
    fprintf(fp, "mode=policy\n");
    fprintf(fp, "primary_iface=%s\n", primary_iface);
    fprintf(fp, "primary_state=%s\n", primary_state);
    fprintf(fp, "active_uplink=%s\n", active_uplink);
    fprintf(fp, "selected_uplinks=%s\n", selected_csv);
    fprintf(fp, "healthy_uplinks=%s\n", healthy_csv);
    fprintf(fp, "failover_active=%d\n", failover_active);
    fprintf(fp, "epoch=%llu\n", epoch);
    fprintf(fp, "last_switch_ms=%llu\n", (unsigned long long)last_switch_ms);
    fprintf(fp, "conntrack_flushed=%d\n", last_ct);
    fprintf(fp, "trigger=%s\n", trigger ? trigger : "probe");

    for (i = 0; i < count; i++) {
        const struct wp_member_rt *m = &members[i];
        fprintf(fp, "member_%s_role=%s\n", m->spec.iface, wp_role_name(m->spec.role));
        fprintf(fp, "member_%s_priority=%u\n", m->spec.iface, m->spec.priority);
        fprintf(fp, "member_%s_state=%s\n", m->spec.iface, wp_state_name(m->fsm.state));
        fprintf(fp, "member_%s_selected=%d\n", m->spec.iface, selected[i]);
        fprintf(fp, "member_%s_up=%d\n", m->spec.iface, m->spec.up);
        fprintf(fp, "member_%s_dev=%s\n", m->spec.iface, m->spec.dev);
        fprintf(fp, "member_%s_ip=%s\n", m->spec.iface, m->spec.ip);
        fprintf(fp, "member_%s_weight=%u\n", m->spec.iface, m->spec.weight);
        fprintf(fp, "member_%s_rtt_ms=%u\n", m->spec.iface, m->last_rtt_ms);
        fprintf(fp, "member_%s_fail=%u\n", m->spec.iface, m->fsm.fail_count);
    }

    fflush(fp);
    fclose(fp);
    (void)rename(tmp, cfg->state_file);
}

static int balance_reconcile(const struct wp_cfg *cfg,
                             struct wp_member_rt *members, size_t count,
                             int *prev_selected, int force,
                             const char *trigger,
                             uint64_t *last_switch_ms, int *last_ct)
{
    int cur_selected[WP_MAX_MEMBERS];
    int removed[WP_MAX_MEMBERS];
    int changed = force ? 1 : 0;
    size_t i;
    uint64_t t0;
    char selected_csv[192];
    char removed_csv[192];
    int ct = 0;

    (void)balance_compute_selected(members, count, cur_selected);
    for (i = 0; i < count; i++) {
        removed[i] = (prev_selected[i] && !cur_selected[i]) ? 1 : 0;
        if (prev_selected[i] != cur_selected[i])
            changed = 1;
    }

    if (!changed)
        return 0;

    t0 = now_mono_ms();
    balance_apply_main_routes(cfg, members, count, cur_selected);
    balance_format_csv(members, count, cur_selected, selected_csv, sizeof selected_csv);
    balance_format_csv(members, count, removed, removed_csv, sizeof removed_csv);

    /* Update nft/ip-rule/DNS/IPv6 and flush flowtable BEFORE deleting removed-IP conntrack. */
    if (cfg->hook && cfg->hook[0]) {
        char *argv[] = {
            (char *)cfg->hook,
            "on-balance-change",
            selected_csv,
            removed_csv,
            "",
            "",
            (char *)(trigger ? trigger : "probe"),
            NULL
        };
        (void)run_cmd(argv);
    }

    for (i = 0; i < count; i++) {
        if (removed[i] && members[i].spec.ip[0]) {
            int n = wp_flush_conntrack_v4(members[i].spec.ip);
            if (n > 0)
                ct += n;
        }
    }

    for (i = 0; i < count; i++)
        prev_selected[i] = cur_selected[i];

    *last_ct = ct;
    *last_switch_ms = now_mono_ms() - t0;
    balance_write_state(cfg, members, count, trigger, *last_switch_ms, *last_ct);
    return 1;
}

static int drain_rtnetlink_multi(int nl_fd, const struct wp_member_rt *members, size_t count,
                                 int *carrier_events, int *addr_changed)
{
    uint8_t buf[8192];
    ssize_t n;
    int got = 0;
    size_t i;

    for (i = 0; i < count; i++)
        carrier_events[i] = 0;
    *addr_changed = 0;

    while ((n = recv(nl_fd, buf, sizeof buf, 0)) > 0) {
        const struct nlmsghdr *h = (const struct nlmsghdr *)buf;
        size_t rem = (size_t)n;
        got = 1;
        while (rem >= sizeof(*h)) {
            size_t mlen = (size_t)h->nlmsg_len;
            if (mlen < sizeof(*h) || mlen > rem)
                break;
            if ((h->nlmsg_type == RTM_NEWLINK || h->nlmsg_type == RTM_DELLINK) &&
                mlen >= sizeof(*h) + sizeof(struct ifinfomsg)) {
                const struct ifinfomsg *ifi = (const struct ifinfomsg *)((const uint8_t *)h + sizeof(*h));
                for (i = 0; i < count; i++) {
                    if (members[i].ifindex != 0 && (unsigned)ifi->ifi_index == members[i].ifindex) {
                        if (h->nlmsg_type == RTM_DELLINK ||
                            !(ifi->ifi_flags & IFF_UP) ||
                            !(ifi->ifi_flags & IFF_LOWER_UP)) {
                            carrier_events[i] = -1;
                        } else {
                            carrier_events[i] = 1;
                        }
                    }
                }
            } else if ((h->nlmsg_type == RTM_NEWADDR || h->nlmsg_type == RTM_DELADDR) &&
                       mlen >= sizeof(*h) + sizeof(struct ifaddrmsg)) {
                const struct ifaddrmsg *ifa = (const struct ifaddrmsg *)((const uint8_t *)h + sizeof(*h));
                for (i = 0; i < count; i++) {
                    if (members[i].ifindex != 0 && (unsigned)ifa->ifa_index == members[i].ifindex) {
                        *addr_changed = 1;
                        break;
                    }
                }
            }
            mlen = (size_t)NLMSG_ALIGN(mlen);
            if (mlen > rem)
                break;
            h = (const struct nlmsghdr *)((const uint8_t *)h + mlen);
            rem -= mlen;
        }
    }
    return got;
}

static int member_has_other_healthy(const struct wp_member_rt *members, size_t count, size_t self_idx)
{
    size_t i;
    for (i = 0; i < count; i++) {
        if (i != self_idx &&
            members[i].spec.role != WP_ROLE_DISABLED &&
            members[i].spec.up &&
            members[i].fsm.state == WP_HEALTHY)
            return 1;
    }
    return 0;
}

static int run_balance_daemon(const struct wp_cfg *cfg)
{
    struct wp_member_rt members[WP_MAX_MEMBERS];
    int prev_selected[WP_MAX_MEMBERS];
    size_t count = cfg->member_count;
    int nl_fd = -1;
    uint64_t last_switch_ms = 0;
    uint64_t last_state_write_ms = 0;
    int last_ct = 0;
    size_t i, j;

    if (count == 0) {
        fprintf(stderr, "policy/balance mode requires at least one --member\n");
        return 2;
    }

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGHUP, on_sig);

    memset(members, 0, sizeof members);
    memset(prev_selected, 0, sizeof prev_selected);
    for (i = 0; i < count; i++) {
        enum wp_state orig;
        members[i].spec = cfg->members[i];
        members[i].cur_metric = cfg->members[i].base_metric;
        members[i].icmp_fd = -1;
        for (j = 0; j < WP_MAX_TARGETS; j++)
            members[i].udp_fds[j] = -1;
        members[i].probe_id = (uint16_t)(((unsigned)getpid() & 0x0fffU) | ((unsigned)(i + 1) << 12));
        if (members[i].spec.role == WP_ROLE_DISABLED) {
            wp_fsm_init(&members[i].fsm, WP_DOWN, cfg->fail_thresh, cfg->recover_thresh);
            continue;
        }
        orig = load_member_initial_state(cfg->state_file, members[i].spec.iface);
        if (!members[i].spec.up || !members[i].spec.dev[0]) {
            wp_fsm_init(&members[i].fsm, WP_DOWN, cfg->fail_thresh, cfg->recover_thresh);
        } else {
            enum wp_state init_st = (orig == WP_DEMOTED) ? WP_DEMOTED : WP_HEALTHY;
            wp_fsm_init(&members[i].fsm, init_st, cfg->fail_thresh, cfg->recover_thresh);
            members[i].ifindex = if_nametoindex(members[i].spec.dev);
            members[i].icmp_fd = open_bound_sock(SOCK_RAW, IPPROTO_ICMP, members[i].spec.dev);
        }
        members[i].next_probe_at = now_mono_ms();
    }

    nl_fd = open_rtnetlink();
    (void)balance_reconcile(cfg, members, count, prev_selected, 1, "start",
                            &last_switch_ms, &last_ct);
    last_state_write_ms = now_mono_ms();

    while (!g_stop && !g_reload) {
        struct pollfd fds[1 + WP_MAX_MEMBERS * (1 + WP_MAX_TARGETS)];
        nfds_t nfds = 0;
        int idx_nl = -1;
        int idx_icmp[WP_MAX_MEMBERS];
        int idx_udp[WP_MAX_MEMBERS][WP_MAX_TARGETS];
        uint64_t now = now_mono_ms();
        uint64_t next_wake = now + 5000ULL;
        int timeout_ms;
        int rc;

        for (i = 0; i < count; i++) {
            idx_icmp[i] = -1;
            for (j = 0; j < WP_MAX_TARGETS; j++)
                idx_udp[i][j] = -1;
        }

        for (i = 0; i < count; i++) {
            struct wp_member_rt *m = &members[i];
            if (m->spec.role == WP_ROLE_DISABLED)
                continue;
            if (!m->probe_inflight && m->spec.up && m->spec.dev[0] && now >= m->next_probe_at) {
                m->target_count = resolve_targets_for_member(cfg, &m->spec, m->targets,
                                                             &m->probe_use_dns, WP_MAX_TARGETS);
                if (m->target_count > 0) {
                    int sent = 0;
                    m->seq++;
                    if (m->probe_use_dns) {
                        uint8_t q[64];
                        size_t qlen = wp_dns_build_probe(q, sizeof q, m->seq);
                        close_udp_fds(m->udp_fds);
                        for (j = 0; j < (size_t)m->target_count && j < WP_MAX_TARGETS; j++) {
                            int ufd = open_connected_udp_probe(m->spec.dev, m->targets[j]);
                            if (ufd >= 0) {
                                if (send(ufd, q, qlen, 0) > 0) {
                                    m->udp_fds[j] = ufd;
                                    sent++;
                                } else {
                                    close(ufd);
                                }
                            }
                        }
                    } else if (m->icmp_fd >= 0) {
                        uint8_t pkt[32];
                        size_t plen = wp_icmp_build_echo(pkt, sizeof pkt, m->probe_id, m->seq, now);
                        for (j = 0; j < (size_t)m->target_count; j++) {
                            struct sockaddr_in dst;
                            memset(&dst, 0, sizeof dst);
                            dst.sin_family = AF_INET;
                            if (inet_pton(AF_INET, m->targets[j], &dst.sin_addr) == 1) {
                                if (sendto(m->icmp_fd, pkt, plen, 0, (struct sockaddr *)&dst, sizeof dst) > 0)
                                    sent++;
                            }
                        }
                    }
                    if (sent > 0) {
                        m->probe_inflight = 1;
                        m->sent_at_ms = now;
                        m->probe_deadline = now + cfg->timeout_ms;
                    } else {
                        int has_other = member_has_other_healthy(members, count, i);
                        enum wp_action act = wp_fsm_step(&m->fsm, WP_EV_PROBE_FAIL, has_other);
                        if (act == WP_ACT_DEMOTE) {
                            m->last_rtt_ms = 0;
                            m->has_rtt = 0;
                        }
                        if (!balance_reconcile(cfg, members, count, prev_selected, 0,
                                               "send_fail", &last_switch_ms, &last_ct)) {
                            balance_write_state(cfg, members, count, "send_fail",
                                                last_switch_ms, last_ct);
                        }
                        last_state_write_ms = now_mono_ms();
                        m->next_probe_at = now + cfg->interval_ms;
                    }
                } else {
                    m->next_probe_at = now + cfg->interval_ms;
                }
            }
        }

        now = now_mono_ms();
        for (i = 0; i < count; i++) {
            struct wp_member_rt *m = &members[i];
            if (m->spec.role == WP_ROLE_DISABLED)
                continue;
            if (m->probe_inflight) {
                if (m->probe_deadline < next_wake)
                    next_wake = m->probe_deadline;
            } else if (m->spec.up && m->spec.dev[0]) {
                if (m->next_probe_at < next_wake)
                    next_wake = m->next_probe_at;
            }
        }
        timeout_ms = (now < next_wake) ? (int)(next_wake - now) : 0;
        if (timeout_ms > 5000)
            timeout_ms = 5000;

        if (nl_fd >= 0) {
            idx_nl = (int)nfds;
            fds[nfds].fd = nl_fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        for (i = 0; i < count; i++) {
            struct wp_member_rt *m = &members[i];
            if (m->spec.role == WP_ROLE_DISABLED)
                continue;
            if (m->probe_inflight && !m->probe_use_dns && m->icmp_fd >= 0) {
                idx_icmp[i] = (int)nfds;
                fds[nfds].fd = m->icmp_fd;
                fds[nfds].events = POLLIN;
                fds[nfds].revents = 0;
                nfds++;
            }
            if (m->probe_inflight && m->probe_use_dns) {
                for (j = 0; j < WP_MAX_TARGETS; j++) {
                    if (m->udp_fds[j] >= 0) {
                        idx_udp[i][j] = (int)nfds;
                        fds[nfds].fd = m->udp_fds[j];
                        fds[nfds].events = POLLIN;
                        fds[nfds].revents = 0;
                        nfds++;
                    }
                }
            }
        }

        rc = poll(fds, nfds, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (idx_nl >= 0 && (fds[idx_nl].revents & POLLIN)) {
            int cevs[WP_MAX_MEMBERS];
            int achange = 0;
            (void)drain_rtnetlink_multi(nl_fd, members, count, cevs, &achange);
            for (i = 0; i < count; i++) {
                struct wp_member_rt *m = &members[i];
                if (m->spec.role == WP_ROLE_DISABLED)
                    continue;
                if (cevs[i] < 0) {
                    enum wp_state before = m->fsm.state;
                    int has_other = member_has_other_healthy(members, count, i);
                    (void)wp_fsm_step(&m->fsm, WP_EV_CARRIER_DOWN, has_other);
                    close_udp_fds(m->udp_fds);
                    m->probe_inflight = 0;
                    m->last_rtt_ms = 0;
                    m->has_rtt = 0;
                    if (balance_reconcile(cfg, members, count, prev_selected, 0,
                                          "carrier_down", &last_switch_ms, &last_ct)) {
                        last_state_write_ms = now_mono_ms();
                    } else if (before != m->fsm.state) {
                        balance_write_state(cfg, members, count, "carrier_down",
                                            last_switch_ms, last_ct);
                        last_state_write_ms = now_mono_ms();
                    }
                    m->next_probe_at = now_mono_ms() + cfg->interval_ms;
                } else if (cevs[i] > 0) {
                    enum wp_state before = m->fsm.state;
                    (void)wp_fsm_step(&m->fsm, WP_EV_CARRIER_UP, member_has_other_healthy(members, count, i));
                    if (balance_reconcile(cfg, members, count, prev_selected, 0,
                                          "carrier_up", &last_switch_ms, &last_ct)) {
                        last_state_write_ms = now_mono_ms();
                    } else if (before != m->fsm.state) {
                        balance_write_state(cfg, members, count, "carrier_up",
                                            last_switch_ms, last_ct);
                        last_state_write_ms = now_mono_ms();
                    }
                    m->next_probe_at = now_mono_ms();
                }
            }
            if (achange)
                g_reload = 1;
        }

        now = now_mono_ms();
        for (i = 0; i < count; i++) {
            struct wp_member_rt *m = &members[i];
            int got_ok = 0;
            if (!m->probe_inflight)
                continue;
            if (idx_icmp[i] >= 0 && (fds[idx_icmp[i]].revents & POLLIN)) {
                uint8_t rbuf[512];
                ssize_t rn;
                while ((rn = recv(m->icmp_fd, rbuf, sizeof rbuf, 0)) > 0) {
                    if (wp_icmp_match_reply(rbuf, (size_t)rn, m->probe_id, m->seq, NULL)) {
                        got_ok = 1;
                        break;
                    }
                }
            }
            if (m->probe_use_dns) {
                for (j = 0; j < WP_MAX_TARGETS; j++) {
                    if (idx_udp[i][j] >= 0 && (fds[idx_udp[i][j]].revents & POLLIN)) {
                        uint8_t rbuf[512];
                        ssize_t rn;
                        while ((rn = recv(m->udp_fds[j], rbuf, sizeof rbuf, 0)) > 0) {
                            if (wp_dns_match_reply(rbuf, (size_t)rn, m->seq)) {
                                got_ok = 1;
                                break;
                            }
                        }
                    } else if (idx_udp[i][j] >= 0 &&
                               (fds[idx_udp[i][j]].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                        int so_err = 0;
                        socklen_t slen = sizeof so_err;
                        (void)getsockopt(m->udp_fds[j], SOL_SOCKET, SO_ERROR, &so_err, &slen);
                        close(m->udp_fds[j]);
                        m->udp_fds[j] = -1;
                    }
                }
                if (!got_ok) {
                    int any_open = 0;
                    for (j = 0; j < WP_MAX_TARGETS; j++) {
                        if (m->udp_fds[j] >= 0) {
                            any_open = 1;
                            break;
                        }
                    }
                    if (!any_open)
                        m->probe_deadline = now;
                }
            }

            if (got_ok) {
                enum wp_state before = m->fsm.state;
                unsigned before_pass = m->fsm.pass_count;
                uint32_t rtt = (now > m->sent_at_ms) ? (uint32_t)(now - m->sent_at_ms) : 1;
                int first_rtt = !m->has_rtt;
                m->has_rtt = 1;
                m->last_rtt_ms = rtt;
                (void)wp_fsm_step(&m->fsm, WP_EV_PROBE_OK, member_has_other_healthy(members, count, i));
                close_udp_fds(m->udp_fds);
                m->probe_inflight = 0;
                if (balance_reconcile(cfg, members, count, prev_selected, 0,
                                      "probe_ok", &last_switch_ms, &last_ct)) {
                    last_state_write_ms = now;
                } else if (before != m->fsm.state || before_pass != m->fsm.pass_count ||
                           first_rtt || (now >= last_state_write_ms + 10000ULL)) {
                    balance_write_state(cfg, members, count, "probe_ok", last_switch_ms, last_ct);
                    last_state_write_ms = now;
                }
                m->next_probe_at = now + cfg->interval_ms;
            } else if (now >= m->probe_deadline) {
                enum wp_action act = wp_fsm_step(&m->fsm, WP_EV_PROBE_FAIL,
                                                 member_has_other_healthy(members, count, i));
                close_udp_fds(m->udp_fds);
                m->probe_inflight = 0;
                if (act == WP_ACT_DEMOTE) {
                    m->last_rtt_ms = 0;
                    m->has_rtt = 0;
                }
                if (!balance_reconcile(cfg, members, count, prev_selected, 0,
                                       "probe_timeout", &last_switch_ms, &last_ct)) {
                    balance_write_state(cfg, members, count, "probe_timeout", last_switch_ms, last_ct);
                }
                last_state_write_ms = now;
                m->next_probe_at = now + cfg->interval_ms;
            }
        }
    }

    for (i = 0; i < count; i++) {
        close_udp_fds(members[i].udp_fds);
        if (members[i].icmp_fd >= 0)
            close(members[i].icmp_fd);
    }
    if (nl_fd >= 0)
        close(nl_fd);
    return g_reload ? WP_EXIT_RELOAD : 0;
}

int main(int argc, char **argv)
{
    struct wp_cfg cfg;
    int i;

    memset(&cfg, 0, sizeof cfg);
    cfg.primary_iface = "wan";
    cfg.primary_dev = "";
    cfg.primary_gw = "";
    cfg.primary_ip = "";
    cfg.primary_up = 0;
    cfg.primary_metric = 10;
    cfg.demote_metric = 250;
    cfg.backup_iface = "wwan";
    cfg.backup_dev = "";
    cfg.backup_ip = "";
    cfg.backup_up = 0;
    cfg.target = "auto";
    cfg.interval_ms = 1000;
    cfg.timeout_ms = 800;
    cfg.fail_thresh = 3;
    cfg.recover_thresh = 5;
    cfg.state_file = "/run/lg6151m/wanprobe.state";
    cfg.resolv_file = "/run/lg6151m/resolv.conf.upstream";
    cfg.hook = "/usr/sbin/lg6151m-wanprobe";
    cfg.mode = "failover";

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (i + 1 >= argc) {
            fprintf(stderr, "missing value for %s\n", a);
            return 2;
        }
        const char *v = argv[++i];
        if (strcmp(a, "--flush-ct") == 0) cfg.flush_ct_ip = v;
        else if (strcmp(a, "--mode") == 0) cfg.mode = v;
        else if (strcmp(a, "--member") == 0) {
            if (cfg.member_count >= WP_MAX_MEMBERS) {
                fprintf(stderr, "too many --member entries (max %d)\n", WP_MAX_MEMBERS);
                return 2;
            }
            if (wp_parse_member_spec(v, &cfg.members[cfg.member_count]) != 0) {
                fprintf(stderr, "invalid --member spec: %s\n", v);
                return 2;
            }
            cfg.member_count++;
        }
        else if (strcmp(a, "--primary-iface") == 0) cfg.primary_iface = v;
        else if (strcmp(a, "--primary-dev") == 0) cfg.primary_dev = v;
        else if (strcmp(a, "--primary-gw") == 0) cfg.primary_gw = v;
        else if (strcmp(a, "--primary-ip") == 0) cfg.primary_ip = v;
        else if (strcmp(a, "--primary-up") == 0) cfg.primary_up = atoi(v) ? 1 : 0;
        else if (strcmp(a, "--primary-metric") == 0) (void)parse_uint(v, &cfg.primary_metric);
        else if (strcmp(a, "--demote-metric") == 0) (void)parse_uint(v, &cfg.demote_metric);
        else if (strcmp(a, "--backup-iface") == 0) cfg.backup_iface = v;
        else if (strcmp(a, "--backup-dev") == 0) cfg.backup_dev = v;
        else if (strcmp(a, "--backup-ip") == 0) cfg.backup_ip = v;
        else if (strcmp(a, "--backup-up") == 0) cfg.backup_up = atoi(v) ? 1 : 0;
        else if (strcmp(a, "--target") == 0) cfg.target = v;
        else if (strcmp(a, "--interval-ms") == 0) (void)parse_uint(v, &cfg.interval_ms);
        else if (strcmp(a, "--timeout-ms") == 0) (void)parse_uint(v, &cfg.timeout_ms);
        else if (strcmp(a, "--fail-threshold") == 0) (void)parse_uint(v, &cfg.fail_thresh);
        else if (strcmp(a, "--recover-threshold") == 0) (void)parse_uint(v, &cfg.recover_thresh);
        else if (strcmp(a, "--state-file") == 0) cfg.state_file = v;
        else if (strcmp(a, "--resolv-file") == 0) cfg.resolv_file = v;
        else if (strcmp(a, "--hook") == 0) cfg.hook = v;
        else {
            fprintf(stderr, "unknown option: %s\n", a);
            return 2;
        }
    }

    if (cfg.flush_ct_ip) {
        int n = wp_flush_conntrack_v4(cfg.flush_ct_ip);
        if (n < 0) {
            fprintf(stderr, "ct_flush_failed\n");
            return 1;
        }
        printf("flushed=%d\n", n);
        return 0;
    }

    if (cfg.interval_ms < 200) cfg.interval_ms = 200;
    if (cfg.timeout_ms < 100) cfg.timeout_ms = 100;
    if (cfg.fail_thresh < 1) cfg.fail_thresh = 1;
    if (cfg.recover_thresh < 1) cfg.recover_thresh = 1;
    if (strcmp(cfg.mode, "policy") == 0 || strcmp(cfg.mode, "balance") == 0)
        return run_balance_daemon(&cfg);
    if (strcmp(cfg.mode, "failover") != 0) {
        fprintf(stderr, "unknown mode: %s\n", cfg.mode);
        return 2;
    }
    return run_daemon(&cfg);
}
