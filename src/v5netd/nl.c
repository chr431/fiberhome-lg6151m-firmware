/* nl - raw rtnetlink implementation. Original code, MIT. */
#define _GNU_SOURCE
#include "nl.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/fib_rules.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define NL_BUF 8192
#define NL_ATTR_MAX 64

struct nlmsg {
    unsigned char buf[NL_BUF];
    size_t len;
    struct nlmsghdr *h;
};

static int err_set(char *err, size_t errsz, const char *what, int e)
{
    if (err != NULL && errsz > 0) {
        snprintf(err, errsz, "%s: %s", what, strerror(e));
    }
    return -e;
}

/* ---- message construction -------------------------------------------- */

static int nlmsg_init(struct nlmsg *m, uint16_t type, uint16_t flags, size_t payload)
{
    size_t total = NLMSG_LENGTH(payload);
    memset(m, 0, sizeof(*m));
    if (total > sizeof(m->buf)) {
        return -EMSGSIZE;
    }
    m->h = (struct nlmsghdr *)m->buf;
    m->h->nlmsg_len = (uint32_t)NLMSG_LENGTH(payload);
    m->h->nlmsg_type = type;
    m->h->nlmsg_flags = (uint16_t)(flags | NLM_F_REQUEST);
    m->h->nlmsg_seq = 0;
    m->h->nlmsg_pid = 0;
    m->len = NLMSG_ALIGN(total);
    return 0;
}

static void *nlmsg_reserve(struct nlmsg *m, size_t n)
{
    size_t off = NLMSG_ALIGN(m->len);
    void *p;
    if (off + n > sizeof(m->buf)) {
        return NULL;
    }
    if (off > m->len) {
        memset(m->buf + m->len, 0, off - m->len);
    }
    p = m->buf + off;
    memset(p, 0, n);
    m->len = off + n;
    m->h->nlmsg_len = (uint32_t)m->len;
    return p;
}

static struct rtattr *attr_put(struct nlmsg *m, uint16_t type, const void *data, size_t len)
{
    struct rtattr *rta = nlmsg_reserve(m, RTA_SPACE(len));
    if (rta == NULL) {
        return NULL;
    }
    rta->rta_type = type;
    rta->rta_len = (uint16_t)RTA_LENGTH(len);
    if (data != NULL && len > 0) {
        memcpy(RTA_DATA(rta), data, len);
    }
    return rta;
}

static struct rtattr *attr_nest_start(struct nlmsg *m, uint16_t type)
{
    return attr_put(m, type, NULL, 0);
}

static void attr_nest_end(struct nlmsg *m, struct rtattr *nest)
{
    nest->rta_len = (uint16_t)((unsigned char *)m->buf + m->len - (unsigned char *)nest);
}

static int attr_u16(struct nlmsg *m, uint16_t type, uint16_t v)
{
    return attr_put(m, type, &v, sizeof(v)) != NULL ? 0 : -EMSGSIZE;
}

static int attr_u32(struct nlmsg *m, uint16_t type, uint32_t v)
{
    return attr_put(m, type, &v, sizeof(v)) != NULL ? 0 : -EMSGSIZE;
}

static int attr_str(struct nlmsg *m, uint16_t type, const char *s)
{
    return attr_put(m, type, s, strlen(s) + 1) != NULL ? 0 : -EMSGSIZE;
}

static int attr_ip(struct nlmsg *m, uint16_t type, int family, const unsigned char *buf)
{
    size_t n = (family == AF_INET6) ? 16u : 4u;
    return attr_put(m, type, buf, n) != NULL ? 0 : -EMSGSIZE;
}

/* ---- socket ---------------------------------------------------------- */

int nl_open(struct nl_sock *s, char *err, size_t errsz)
{
    struct sockaddr_nl sa;
    struct timeval tv;
    int fd;

    memset(s, 0, sizeof(*s));
    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) {
        return err_set(err, errsz, "socket(NETLINK_ROUTE)", errno);
    }
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int e = errno;
        close(fd);
        return err_set(err, errsz, "bind(NETLINK_ROUTE)", e);
    }
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    s->fd = fd;
    s->seq = 0;
    return 0;
}

void nl_close(struct nl_sock *s)
{
    if (s != NULL && s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
}

static int nl_send(struct nl_sock *s, struct nlmsg *m)
{
    struct sockaddr_nl dst;
    ssize_t n;

    memset(&dst, 0, sizeof(dst));
    dst.nl_family = AF_NETLINK;
    m->h->nlmsg_seq = ++s->seq;
    n = sendto(s->fd, m->buf, m->len, 0, (struct sockaddr *)&dst, sizeof(dst));
    if (n < 0) {
        return -errno;
    }
    if ((size_t)n != m->len) {
        return -EIO;
    }
    return 0;
}

/* Send one request and wait for its ACK. Returns 0 or -errno. */
static int nl_ack(struct nl_sock *s, struct nlmsg *m, const char *what, char *err, size_t errsz)
{
    unsigned char buf[NL_BUF];
    int rc = nl_send(s, m);
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    for (;;) {
        ssize_t n = recv(s->fd, buf, sizeof(buf), 0);
        struct nlmsghdr *h;
        int rem;

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return err_set(err, errsz, what, errno);
        }
        rem = (int)n;
        for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, rem); h = NLMSG_NEXT(h, rem)) {
            if (h->nlmsg_seq != m->h->nlmsg_seq) {
                continue;
            }
            if (h->nlmsg_type == NLMSG_ERROR) {
                struct nlmsgerr *e = NLMSG_DATA(h);
                if (e->error == 0) {
                    return 0;
                }
                return err_set(err, errsz, what, -e->error);
            }
            if (h->nlmsg_type == NLMSG_DONE) {
                return 0;
            }
        }
    }
}

/* ---- dump ------------------------------------------------------------ */

typedef int (*nl_cb)(struct nlmsghdr *h, void *ctx);

static int nl_dump(struct nl_sock *s, struct nlmsg *m, nl_cb cb, void *ctx,
                   const char *what, char *err, size_t errsz)
{
    unsigned char buf[NL_BUF];
    int rc = nl_send(s, m);
    int done = 0;

    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    while (!done) {
        ssize_t n = recv(s->fd, buf, sizeof(buf), 0);
        struct nlmsghdr *h;
        int rem;

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return err_set(err, errsz, what, errno);
        }
        if (n == 0) {
            return err_set(err, errsz, what, EPIPE);
        }
        rem = (int)n;
        for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, rem); h = NLMSG_NEXT(h, rem)) {
            if (h->nlmsg_seq != m->h->nlmsg_seq) {
                continue;
            }
            if (h->nlmsg_type == NLMSG_DONE) {
                done = 1;
                break;
            }
            if (h->nlmsg_type == NLMSG_ERROR) {
                struct nlmsgerr *e = NLMSG_DATA(h);
                if (e->error == 0) {
                    done = 1;
                    break;
                }
                return err_set(err, errsz, what, -e->error);
            }
            if (cb != NULL && cb(h, ctx) != 0) {
                return err_set(err, errsz, what, ENOMEM);
            }
        }
    }
    return 0;
}

static void parse_attrs(struct rtattr **tb, int max, struct rtattr *rta, int len)
{
    memset(tb, 0, sizeof(*tb) * (size_t)max);
    while (RTA_OK(rta, len)) {
        int type = (int)(rta->rta_type & 0x3fffu);
        if (type < max && tb[type] == NULL) {
            tb[type] = rta;
        }
        rta = RTA_NEXT(rta, len);
    }
}

static int attr_u8_val(const struct rtattr *rta, unsigned *out)
{
    if (rta == NULL || RTA_PAYLOAD(rta) < 1) {
        return -1;
    }
    *out = *(const uint8_t *)RTA_DATA(rta);
    return 0;
}

static int attr_u16_val(const struct rtattr *rta, unsigned *out)
{
    uint16_t v;
    if (rta == NULL || RTA_PAYLOAD(rta) < sizeof(v)) {
        return -1;
    }
    memcpy(&v, RTA_DATA(rta), sizeof(v));
    *out = v;
    return 0;
}

static int attr_u32_val(const struct rtattr *rta, unsigned *out)
{
    uint32_t v;
    if (rta == NULL || RTA_PAYLOAD(rta) < sizeof(v)) {
        return -1;
    }
    memcpy(&v, RTA_DATA(rta), sizeof(v));
    *out = v;
    return 0;
}

static int attr_text(const struct rtattr *rta, char *out, size_t outsz)
{
    size_t n;
    if (rta == NULL) {
        return -1;
    }
    n = RTA_PAYLOAD(rta);
    if (n >= outsz) {
        n = outsz - 1;
    }
    memcpy(out, RTA_DATA(rta), n);
    out[n] = '\0';
    return 0;
}

static int attr_ip_text(const struct rtattr *rta, int family, char *out, size_t outsz)
{
    size_t want = (family == AF_INET6) ? 16u : 4u;
    if (rta == NULL || RTA_PAYLOAD(rta) < want) {
        return -1;
    }
    if (inet_ntop(family, RTA_DATA(rta), out, (socklen_t)outsz) == NULL) {
        return -1;
    }
    return 0;
}

/* ---- state capture --------------------------------------------------- */

static int state_push_link(struct nl_state *st, const struct nl_link *l)
{
    if (st->nlinks == st->cap_links) {
        size_t cap = st->cap_links ? st->cap_links * 2 : 16;
        struct nl_link *p = realloc(st->links, cap * sizeof(*p));
        if (p == NULL) {
            return -1;
        }
        st->links = p;
        st->cap_links = cap;
    }
    st->links[st->nlinks++] = *l;
    return 0;
}

static int state_push_addr(struct nl_state *st, const struct nl_addr *a)
{
    if (st->naddrs == st->cap_addrs) {
        size_t cap = st->cap_addrs ? st->cap_addrs * 2 : 16;
        struct nl_addr *p = realloc(st->addrs, cap * sizeof(*p));
        if (p == NULL) {
            return -1;
        }
        st->addrs = p;
        st->cap_addrs = cap;
    }
    st->addrs[st->naddrs++] = *a;
    return 0;
}

static int state_push_route(struct nl_state *st, const struct nl_route *r)
{
    if (st->nroutes == st->cap_routes) {
        size_t cap = st->cap_routes ? st->cap_routes * 2 : 32;
        struct nl_route *p = realloc(st->routes, cap * sizeof(*p));
        if (p == NULL) {
            return -1;
        }
        st->routes = p;
        st->cap_routes = cap;
    }
    st->routes[st->nroutes++] = *r;
    return 0;
}

static int state_push_rule(struct nl_state *st, const struct nl_rule *r)
{
    if (st->nrules == st->cap_rules) {
        size_t cap = st->cap_rules ? st->cap_rules * 2 : 8;
        struct nl_rule *p = realloc(st->rules, cap * sizeof(*p));
        if (p == NULL) {
            return -1;
        }
        st->rules = p;
        st->cap_rules = cap;
    }
    st->rules[st->nrules++] = *r;
    return 0;
}

static const char *operstate_name(unsigned v)
{
    switch (v) {
    case 0: return "unknown";
    case 1: return "notpresent";
    case 2: return "down";
    case 3: return "lowerlayerdown";
    case 4: return "testing";
    case 5: return "dormant";
    case 6: return "up";
    default: return "unknown";
    }
}

static int parse_link(struct nlmsghdr *h, void *ctx)
{
    struct nl_state *st = ctx;
    struct ifinfomsg *ifi = NLMSG_DATA(h);
    struct rtattr *tb[IFLA_MAX + 1];
    struct nl_link l;
    int len;

    if (h->nlmsg_type != RTM_NEWLINK || ifi == NULL) {
        return 0;
    }
    memset(&l, 0, sizeof(l));
    len = (int)h->nlmsg_len - NLMSG_LENGTH(sizeof(*ifi));
    if (len < 0) {
        return 0;
    }
    parse_attrs(tb, IFLA_MAX + 1, IFLA_RTA(ifi), len);
    l.ifindex = ifi->ifi_index;
    l.flags = ifi->ifi_flags;
    l.mtu = 1500;
    snprintf(l.kind, sizeof(l.kind), "%s", "physical");
    snprintf(l.operstate, sizeof(l.operstate), "%s", "unknown");

    if (attr_text(tb[IFLA_IFNAME], l.name, sizeof(l.name)) != 0) {
        return 0;
    }
    if (tb[IFLA_MTU] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[IFLA_MTU], &v) == 0) {
            l.mtu = (int)v;
        }
    }
    if (tb[IFLA_TXQLEN] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[IFLA_TXQLEN], &v) == 0) {
            l.txqlen = (int)v;
        }
    }
    if (tb[IFLA_MASTER] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[IFLA_MASTER], &v) == 0) {
            l.master = (int)v;
        }
    }
    if (tb[IFLA_LINK] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[IFLA_LINK], &v) == 0) {
            l.link = (int)v;
        }
    }
    if (tb[IFLA_OPERSTATE] != NULL) {
        unsigned v;
        if (attr_u8_val(tb[IFLA_OPERSTATE], &v) == 0) {
            snprintf(l.operstate, sizeof(l.operstate), "%s", operstate_name(v));
        }
    }
    if (tb[IFLA_ADDRESS] != NULL) {
        size_t n = RTA_PAYLOAD(tb[IFLA_ADDRESS]);
        const unsigned char *p = RTA_DATA(tb[IFLA_ADDRESS]);
        size_t used = 0;
        l.addr[0] = '\0';
        if (n >= 6 && n <= 20) {
            for (size_t i = 0; i < n && used + 4 < sizeof(l.addr); i++) {
                int k = snprintf(l.addr + used, sizeof(l.addr) - used, i == 0 ? "%02x" : ":%02x", p[i]);
                if (k < 0) {
                    break;
                }
                used += (size_t)k;
            }
        }
    }
    if (tb[IFLA_LINKINFO] != NULL) {
        struct rtattr *li[IFLA_INFO_MAX + 1];
        int lilen = (int)RTA_PAYLOAD(tb[IFLA_LINKINFO]);
        parse_attrs(li, IFLA_INFO_MAX + 1, RTA_DATA(tb[IFLA_LINKINFO]), lilen);
        if (li[IFLA_INFO_KIND] != NULL) {
            (void)attr_text(li[IFLA_INFO_KIND], l.kind, sizeof(l.kind));
        }
        if (li[IFLA_INFO_DATA] != NULL) {
            struct rtattr *id[IFLA_VLAN_MAX + 1];
            int idlen = (int)RTA_PAYLOAD(li[IFLA_INFO_DATA]);
            parse_attrs(id, IFLA_VLAN_MAX + 1, RTA_DATA(li[IFLA_INFO_DATA]), idlen);
            if (id[IFLA_VLAN_ID] != NULL) {
                unsigned v;
                if (attr_u16_val(id[IFLA_VLAN_ID], &v) == 0) {
                    l.vlan_id = (int)v;
                }
            }
        }
    }
    if (state_push_link(st, &l) != 0) {
        return -1;
    }
    return 0;
}

static int parse_addr(struct nlmsghdr *h, void *ctx)
{
    struct nl_state *st = ctx;
    struct ifaddrmsg *ifa = NLMSG_DATA(h);
    struct rtattr *tb[IFA_MAX + 1];
    struct nl_addr a;
    int len;

    if (h->nlmsg_type != RTM_NEWADDR || ifa == NULL) {
        return 0;
    }
    memset(&a, 0, sizeof(a));
    len = (int)h->nlmsg_len - NLMSG_LENGTH(sizeof(*ifa));
    if (len < 0) {
        return 0;
    }
    parse_attrs(tb, IFA_MAX + 1, IFA_RTA(ifa), len);
    a.ifindex = (int)ifa->ifa_index;
    a.family = (int)ifa->ifa_family;
    a.prefixlen = (int)ifa->ifa_prefixlen;
    a.flags = ifa->ifa_flags;
    a.scope = ifa->ifa_scope;
    if (tb[IFA_FLAGS] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[IFA_FLAGS], &v) == 0) {
            a.flags = v;
        }
    }
    if (attr_ip_text(tb[IFA_LOCAL], a.family, a.addr, sizeof(a.addr)) != 0 &&
        attr_ip_text(tb[IFA_ADDRESS], a.family, a.addr, sizeof(a.addr)) != 0) {
        return 0;
    }
    if (if_indextoname((unsigned)a.ifindex, a.ifname) == NULL) {
        snprintf(a.ifname, sizeof(a.ifname), "if%d", a.ifindex);
    }
    if (state_push_addr(st, &a) != 0) {
        return -1;
    }
    return 0;
}

static int parse_route(struct nlmsghdr *h, void *ctx)
{
    struct nl_state *st = ctx;
    struct rtmsg *rtm = NLMSG_DATA(h);
    struct rtattr *tb[RTA_MAX + 1];
    struct nl_route r;
    int len;

    if (h->nlmsg_type != RTM_NEWROUTE || rtm == NULL) {
        return 0;
    }
    memset(&r, 0, sizeof(r));
    len = (int)h->nlmsg_len - NLMSG_LENGTH(sizeof(*rtm));
    if (len < 0) {
        return 0;
    }
    parse_attrs(tb, RTA_MAX + 1, RTM_RTA(rtm), len);
    r.family = (int)rtm->rtm_family;
    r.dst_len = (int)rtm->rtm_dst_len;
    r.table = (int)rtm->rtm_table;
    r.proto = rtm->rtm_protocol;
    r.scope = rtm->rtm_scope;
    r.type = rtm->rtm_type;
    r.onlink = (rtm->rtm_flags & RTNH_F_ONLINK) != 0;
    r.metric = 0;
    r.dst[0] = '\0';
    r.gw[0] = '\0';
    if (tb[RTA_TABLE] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[RTA_TABLE], &v) == 0) {
            r.table = (int)v;
        }
    }
    if (r.dst_len > 0) {
        if (attr_ip_text(tb[RTA_DST], r.family, r.dst, sizeof(r.dst)) != 0) {
            return 0;
        }
    }
    if (tb[RTA_GATEWAY] != NULL) {
        if (attr_ip_text(tb[RTA_GATEWAY], r.family, r.gw, sizeof(r.gw)) != 0) {
            r.gw[0] = '\0';
        }
    }
    if (tb[RTA_OIF] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[RTA_OIF], &v) == 0) {
            r.oif = (int)v;
        }
    }
    if (tb[RTA_PRIORITY] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[RTA_PRIORITY], &v) == 0) {
            r.metric = (int)v;
        }
    }
    /* RTA_MARK is an enum constant too: the guard that used to wrap this was
     * false on every build, so a route's fwmark was never read. */
    if (tb[RTA_MARK] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[RTA_MARK], &v) == 0) {
            r.mark = v;
        }
    }
    if (r.oif > 0) {
        if (if_indextoname((unsigned)r.oif, r.dev) == NULL) {
            snprintf(r.dev, sizeof(r.dev), "if%d", r.oif);
        }
    }
    /* RTA_MULTIPATH is an enum constant, not a macro, so a #ifdef here would
     * compile the whole block away - which it did, and the split mode then
     * re-installed its route on every pass (measured 2026-11-20 on the box:
     * "route.del default ... No such process", once per reconcile).
     *
     * The split mode's route: no RTA_GATEWAY, one RTA_MULTIPATH with a chain of
     * rtnexthop records. Its canonical text form is what the planner compares
     * against the desired hop list, so "already installed" is decided by what
     * the kernel holds, not by remembering what was written. */
    if (tb[RTA_MULTIPATH] != NULL && r.dst_len == 0) {
        struct rtnexthop *rtnh = (struct rtnexthop *)RTA_DATA(tb[RTA_MULTIPATH]);
        int left = (int)RTA_PAYLOAD(tb[RTA_MULTIPATH]);
        size_t used = 0;

        r.multipath = 1;
        while (RTNH_OK(rtnh, left) && used + 1 < sizeof(r.mp)) {
            struct rtattr *sub[2] = { NULL, NULL };
            const unsigned char *p = (const unsigned char *)RTNH_DATA(rtnh);
            int sublen = (int)rtnh->rtnh_len - (int)RTNH_LENGTH(0);
            char dev[IF_NAMESIZE] = "";
            char gw[64] = "";
            int n;

            if (rtnh->rtnh_ifindex > 0 &&
                if_indextoname((unsigned)rtnh->rtnh_ifindex, dev) == NULL) {
                snprintf(dev, sizeof(dev), "if%d", rtnh->rtnh_ifindex);
            }
            while (sub[0] == NULL && sublen > 0) {
                struct rtattr *a = (struct rtattr *)p;
                int alen;

                if (a->rta_len < RTA_LENGTH(0)) {
                    break;
                }
                alen = (int)RTA_ALIGN(a->rta_len);
                if (a->rta_type == RTA_GATEWAY) {
                    sub[0] = a;
                }
                p += alen;
                sublen -= alen;
            }
            if (sub[0] != NULL) {
                (void)attr_ip_text(sub[0], r.family, gw, sizeof(gw));
            }
            /* The kernel's "hops" is the weight one lower than the number an
             * operator (and iproute2) reads: a 60/40 route comes back as 59/39.
             * The text kept here is the operator's form, so it compares equal
             * to what mp_text() builds from the document. */
            n = snprintf(r.mp + used, sizeof(r.mp) - used, "%s%s/%s/%d", used > 0 ? ";" : "",
                         gw[0] != '\0' ? gw : "-", dev, rtnh->rtnh_hops + 1);
            if (n < 0 || (size_t)n >= sizeof(r.mp) - used) {
                break;
            }
            used += (size_t)n;
            left -= (int)rtnh->rtnh_len;
            rtnh = RTNH_NEXT(rtnh);
        }
        if (r.oif <= 0 && r.mp[0] != '\0') {
            /* The kernel leaves RTA_OIF out for a multipath default; the first
             * hop names the device a reader would expect. */
            (void)0;
        }
    }
    if (state_push_route(st, &r) != 0) {
        return -1;
    }
    return 0;
}

static int parse_rule(struct nlmsghdr *h, void *ctx)
{
    struct nl_state *st = ctx;
    struct fib_rule_hdr *frh = NLMSG_DATA(h);
    struct rtattr *tb[FRA_MAX + 1];
    struct nl_rule r;
    struct rtattr *rta;
    int len;

    if (h->nlmsg_type != RTM_NEWRULE || frh == NULL) {
        return 0;
    }
    memset(&r, 0, sizeof(r));
    len = (int)h->nlmsg_len - NLMSG_LENGTH(sizeof(*frh));
    if (len < 0) {
        return 0;
    }
    rta = (struct rtattr *)((unsigned char *)frh + NLMSG_ALIGN(sizeof(*frh)));
    parse_attrs(tb, FRA_MAX + 1, rta, len);
    r.family = (int)frh->family;
    r.dst_len = (int)frh->dst_len;
    r.table = (int)frh->table;
    r.action = (int)frh->action;
    if (tb[FRA_TABLE] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[FRA_TABLE], &v) == 0) {
            r.table = (int)v;
        }
    }
    if (tb[FRA_PRIORITY] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[FRA_PRIORITY], &v) == 0) {
            r.priority = (int)v;
        }
    }
    if (tb[FRA_FWMARK] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[FRA_FWMARK], &v) == 0) {
            r.mark = v;
        }
    }
    if (tb[FRA_FWMASK] != NULL) {
        unsigned v;
        if (attr_u32_val(tb[FRA_FWMASK], &v) == 0) {
            r.mask = v;
        }
    }
    if (tb[FRA_IIFNAME] != NULL) {
        (void)attr_text(tb[FRA_IIFNAME], r.iif, sizeof(r.iif));
    }
    if (tb[FRA_OIFNAME] != NULL) {
        (void)attr_text(tb[FRA_OIFNAME], r.oif, sizeof(r.oif));
    }
    if (r.dst_len > 0 && tb[FRA_DST] != NULL) {
        (void)attr_ip_text(tb[FRA_DST], r.family, r.dst, sizeof(r.dst));
    }
    if (state_push_rule(st, &r) != 0) {
        return -1;
    }
    return 0;
}

int nl_state_read(struct nl_sock *s, struct nl_state *st, char *err, size_t errsz)
{
    struct nlmsg m;
    int rc;

    memset(st, 0, sizeof(*st));
    if (nlmsg_init(&m, RTM_GETLINK, NLM_F_DUMP, sizeof(struct ifinfomsg)) != 0) {
        return err_set(err, errsz, "RTM_GETLINK", EMSGSIZE);
    }
    rc = nl_dump(s, &m, parse_link, st, "RTM_GETLINK", err, errsz);
    if (rc != 0) {
        nl_state_free(st);
        return rc;
    }
    if (nlmsg_init(&m, RTM_GETADDR, NLM_F_DUMP, sizeof(struct ifaddrmsg)) != 0) {
        nl_state_free(st);
        return err_set(err, errsz, "RTM_GETADDR", EMSGSIZE);
    }
    rc = nl_dump(s, &m, parse_addr, st, "RTM_GETADDR", err, errsz);
    if (rc != 0) {
        nl_state_free(st);
        return rc;
    }
    if (nlmsg_init(&m, RTM_GETROUTE, NLM_F_DUMP, sizeof(struct rtmsg)) != 0) {
        nl_state_free(st);
        return err_set(err, errsz, "RTM_GETROUTE", EMSGSIZE);
    }
    rc = nl_dump(s, &m, parse_route, st, "RTM_GETROUTE", err, errsz);
    if (rc != 0) {
        nl_state_free(st);
        return rc;
    }
    if (nlmsg_init(&m, RTM_GETRULE, NLM_F_DUMP, sizeof(struct fib_rule_hdr)) != 0) {
        nl_state_free(st);
        return err_set(err, errsz, "RTM_GETRULE", EMSGSIZE);
    }
    rc = nl_dump(s, &m, parse_rule, st, "RTM_GETRULE", err, errsz);
    if (rc != 0) {
        nl_state_free(st);
        return rc;
    }
    for (size_t i = 0; i < st->nlinks; i++) {
        if (st->links[i].master > 0) {
            const struct nl_link *m2 = nl_find_link_index(st, st->links[i].master);
            if (m2 != NULL) {
                snprintf(st->links[i].master_name, sizeof(st->links[i].master_name), "%s", m2->name);
            }
        }
    }
    return 0;
}

void nl_state_free(struct nl_state *st)
{
    if (st == NULL) {
        return;
    }
    free(st->links);
    free(st->addrs);
    free(st->routes);
    free(st->rules);
    memset(st, 0, sizeof(*st));
}

const struct nl_link *nl_find_link(const struct nl_state *st, const char *name)
{
    if (st == NULL || name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < st->nlinks; i++) {
        if (strcmp(st->links[i].name, name) == 0) {
            return &st->links[i];
        }
    }
    return NULL;
}

const struct nl_link *nl_find_link_index(const struct nl_state *st, int ifindex)
{
    if (st == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < st->nlinks; i++) {
        if (st->links[i].ifindex == ifindex) {
            return &st->links[i];
        }
    }
    return NULL;
}

/* ---- address text ---------------------------------------------------- */

int nl_ip_parse(const char *text, int *family, unsigned char *buf, size_t bufsz)
{
    if (text == NULL || buf == NULL || bufsz < 16) {
        return -1;
    }
    if (inet_pton(AF_INET, text, buf) == 1) {
        if (family != NULL) {
            *family = AF_INET;
        }
        return 4;
    }
    if (inet_pton(AF_INET6, text, buf) == 1) {
        if (family != NULL) {
            *family = AF_INET6;
        }
        return 6;
    }
    return -1;
}

const char *nl_ip_ntop(int family, const void *buf, char *out, size_t outsz)
{
    return inet_ntop(family, buf, out, (socklen_t)outsz);
}

int nl_family_name(int family)
{
    return family == AF_INET6 ? 6 : 4;
}

/* ---- link operations ------------------------------------------------- */

static int link_add_kind(struct nl_sock *s, const char *name, const char *kind,
                         int parent, int vid, const char *peer,
                         char *err, size_t errsz)
{
    struct nlmsg m;
    struct ifinfomsg *ifi;
    struct rtattr *li, *id;
    char what[64];
    int rc;

    snprintf(what, sizeof(what), "RTM_NEWLINK %s (%s)", name, kind);
    rc = nlmsg_init(&m, RTM_NEWLINK, NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
                    sizeof(struct ifinfomsg));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    ifi = NLMSG_DATA(m.h);
    ifi->ifi_family = AF_UNSPEC;
    if (attr_str(&m, IFLA_IFNAME, name) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (parent > 0 && attr_u32(&m, IFLA_LINK, (uint32_t)parent) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    li = attr_nest_start(&m, IFLA_LINKINFO);
    if (li == NULL) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (attr_str(&m, IFLA_INFO_KIND, kind) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    id = attr_nest_start(&m, IFLA_INFO_DATA);
    if (id == NULL) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (strcmp(kind, "vlan") == 0) {
        if (attr_u16(&m, IFLA_VLAN_ID, (uint16_t)vid) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
    } else if (strcmp(kind, "veth") == 0) {
        struct rtattr *peerattr = attr_nest_start(&m, VETH_INFO_PEER);
        struct ifinfomsg *pifi;
        if (peerattr == NULL) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
        pifi = nlmsg_reserve(&m, sizeof(*pifi));
        if (pifi == NULL) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
        memset(pifi, 0, sizeof(*pifi));
        pifi->ifi_family = AF_UNSPEC;
        if (peer == NULL || peer[0] == '\0') {
            return err_set(err, errsz, what, EINVAL);
        }
        if (attr_str(&m, IFLA_IFNAME, peer) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
        attr_nest_end(&m, peerattr);
    }
    attr_nest_end(&m, id);
    attr_nest_end(&m, li);
    return nl_ack(s, &m, what, err, errsz);
}

int nl_link_add_dummy(struct nl_sock *s, const char *name, char *err, size_t errsz)
{
    return link_add_kind(s, name, "dummy", 0, 0, NULL, err, errsz);
}

int nl_link_add_bridge(struct nl_sock *s, const char *name, char *err, size_t errsz)
{
    return link_add_kind(s, name, "bridge", 0, 0, NULL, err, errsz);
}

int nl_link_add_vlan(struct nl_sock *s, const char *name, int parent_ifindex, int vid,
                     char *err, size_t errsz)
{
    if (vid < 1 || vid > 4094) {
        return err_set(err, errsz, "vlan id", EINVAL);
    }
    return link_add_kind(s, name, "vlan", parent_ifindex, vid, NULL, err, errsz);
}

int nl_link_add_veth(struct nl_sock *s, const char *name, const char *peer,
                     char *err, size_t errsz)
{
    return link_add_kind(s, name, "veth", 0, 0, peer, err, errsz);
}

int nl_link_set(struct nl_sock *s, int ifindex, int up, int mtu, int master,
                char *err, size_t errsz)
{
    struct nlmsg m;
    struct ifinfomsg *ifi;
    char what[64];
    int rc;

    snprintf(what, sizeof(what), "RTM_NEWLINK set if%d", ifindex);
    rc = nlmsg_init(&m, RTM_NEWLINK, NLM_F_ACK, sizeof(struct ifinfomsg));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    ifi = NLMSG_DATA(m.h);
    ifi->ifi_family = AF_UNSPEC;
    ifi->ifi_index = ifindex;
    if (up >= 0) {
        ifi->ifi_flags = up ? IFF_UP : 0;
        ifi->ifi_change = IFF_UP;
    }
    if (mtu > 0 && attr_u32(&m, IFLA_MTU, (uint32_t)mtu) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (master >= 0 && attr_u32(&m, IFLA_MASTER, (uint32_t)master) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    return nl_ack(s, &m, what, err, errsz);
}

int nl_link_set_mac(struct nl_sock *s, int ifindex, const unsigned char mac[6],
                    char *err, size_t errsz)
{
    struct nlmsg m;
    struct ifinfomsg *ifi;
    char what[64];
    int rc;

    if (mac == NULL) {
        return err_set(err, errsz, "IFLA_ADDRESS", EINVAL);
    }
    snprintf(what, sizeof(what), "RTM_NEWLINK mac if%d", ifindex);
    rc = nlmsg_init(&m, RTM_NEWLINK, NLM_F_ACK, sizeof(struct ifinfomsg));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    ifi = NLMSG_DATA(m.h);
    ifi->ifi_family = AF_UNSPEC;
    ifi->ifi_index = ifindex;
    if (attr_put(&m, IFLA_ADDRESS, mac, 6) == NULL) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    return nl_ack(s, &m, what, err, errsz);
}

int nl_link_del(struct nl_sock *s, int ifindex, char *err, size_t errsz)
{
    struct nlmsg m;
    struct ifinfomsg *ifi;
    char what[64];
    int rc;

    snprintf(what, sizeof(what), "RTM_DELLINK if%d", ifindex);
    rc = nlmsg_init(&m, RTM_DELLINK, NLM_F_ACK, sizeof(struct ifinfomsg));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    ifi = NLMSG_DATA(m.h);
    ifi->ifi_family = AF_UNSPEC;
    ifi->ifi_index = ifindex;
    return nl_ack(s, &m, what, err, errsz);
}

/* ---- address operations ---------------------------------------------- */

int nl_addr_add(struct nl_sock *s, int ifindex, int family, const char *addr, int prefix,
                unsigned flags, char *err, size_t errsz)
{
    struct nlmsg m;
    struct ifaddrmsg *ifa;
    unsigned char ip[16];
    int fl;
    char what[96];
    int rc;

    if (nl_ip_parse(addr, &fl, ip, sizeof(ip)) < 0) {
        return err_set(err, errsz, "addr_add parse", EINVAL);
    }
    if (fl != family) {
        return err_set(err, errsz, "addr_add family mismatch", EINVAL);
    }
    snprintf(what, sizeof(what), "RTM_NEWADDR %s/%d dev %d", addr, prefix, ifindex);
    rc = nlmsg_init(&m, RTM_NEWADDR, NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
                    sizeof(struct ifaddrmsg));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    ifa = NLMSG_DATA(m.h);
    ifa->ifa_family = (uint8_t)family;
    ifa->ifa_prefixlen = (uint8_t)prefix;
    ifa->ifa_flags = (uint8_t)(flags & 0xffu);
    ifa->ifa_scope = 0;
    ifa->ifa_index = (uint32_t)ifindex;
    if (attr_ip(&m, IFA_ADDRESS, family, ip) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (family == AF_INET) {
        if (attr_ip(&m, IFA_LOCAL, family, ip) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
    }
    if (flags != 0 && attr_u32(&m, IFA_FLAGS, flags) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    return nl_ack(s, &m, what, err, errsz);
}

int nl_addr_del(struct nl_sock *s, int ifindex, int family, const char *addr, int prefix,
                char *err, size_t errsz)
{
    struct nlmsg m;
    struct ifaddrmsg *ifa;
    unsigned char ip[16];
    int fl;
    char what[96];
    int rc;

    if (nl_ip_parse(addr, &fl, ip, sizeof(ip)) < 0 || fl != family) {
        return err_set(err, errsz, "addr_del parse", EINVAL);
    }
    snprintf(what, sizeof(what), "RTM_DELADDR %s/%d dev %d", addr, prefix, ifindex);
    rc = nlmsg_init(&m, RTM_DELADDR, NLM_F_ACK, sizeof(struct ifaddrmsg));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    ifa = NLMSG_DATA(m.h);
    ifa->ifa_family = (uint8_t)family;
    ifa->ifa_prefixlen = (uint8_t)prefix;
    ifa->ifa_index = (uint32_t)ifindex;
    if (attr_ip(&m, IFA_ADDRESS, family, ip) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (family == AF_INET) {
        if (attr_ip(&m, IFA_LOCAL, family, ip) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
    }
    return nl_ack(s, &m, what, err, errsz);
}

/* ---- route operations ------------------------------------------------ */

static int route_msg(struct nl_sock *s, uint16_t type, uint16_t flags, int family,
                     const char *dst, int dst_len, const char *gw, int oif,
                     int table, int metric, int onlink, char *err, size_t errsz)
{
    struct nlmsg m;
    struct rtmsg *rtm;
    unsigned char ip[16];
    int fl;
    char what[128];
    int rc;

    snprintf(what, sizeof(what), "%s %s/%d table %d dev %d",
             type == RTM_NEWROUTE ? "RTM_NEWROUTE" : "RTM_DELROUTE",
             (dst != NULL && dst[0] != '\0') ? dst : "default", dst_len, table, oif);
    rc = nlmsg_init(&m, type, flags, sizeof(struct rtmsg));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    rtm = NLMSG_DATA(m.h);
    rtm->rtm_family = (uint8_t)family;
    rtm->rtm_dst_len = (uint8_t)dst_len;
    rtm->rtm_src_len = 0;
    rtm->rtm_tos = 0;
    rtm->rtm_table = table <= 255 ? (uint8_t)table : RT_TABLE_UNSPEC;
    /* A delete must not name a protocol. The kernel matches rtm_protocol as an
     * attribute, so asking for V5_RTPROT refused to delete the route the modem
     * installed (RTPROT_BOOT) - the arbiter's demotion then created a second
     * default and the old metric 0 kept winning (measured on alpha.27.dev.12:
     * "default ... metric 1000" beside the modem's metric 0). A protocol is not
     * part of a route's identity - dst, table, metric, dev and gateway are - so
     * a wildcard deletes exactly the route the plan named and nothing else. */
    rtm->rtm_protocol = type == RTM_DELROUTE ? 0 : (uint8_t)V5_RTPROT;
    rtm->rtm_scope = (gw != NULL && gw[0] != '\0') ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK;
    rtm->rtm_type = RTN_UNICAST;
    /* RTNH_F_ONLINK is a flag of the route, not an attribute, so it travels in
     * rtm_flags. Only a set carries it: a delete names the route's identity
     * (dst, table, metric, dev, gateway), which the flag is not part of - the
     * same reason a delete names no protocol (measured on alpha.27.dev.12). */
    rtm->rtm_flags = (type == RTM_NEWROUTE && onlink) ? RTNH_F_ONLINK : 0;
    if (dst != NULL && dst[0] != '\0' && dst_len > 0) {
        if (nl_ip_parse(dst, &fl, ip, sizeof(ip)) < 0 || fl != family) {
            return err_set(err, errsz, what, EINVAL);
        }
        if (attr_ip(&m, RTA_DST, family, ip) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
    }
    if (gw != NULL && gw[0] != '\0') {
        if (nl_ip_parse(gw, &fl, ip, sizeof(ip)) < 0 || fl != family) {
            return err_set(err, errsz, what, EINVAL);
        }
        if (attr_ip(&m, RTA_GATEWAY, family, ip) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
    }
    if (oif > 0 && attr_u32(&m, RTA_OIF, (uint32_t)oif) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (metric >= 0 && attr_u32(&m, RTA_PRIORITY, (uint32_t)metric) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (table > 255 && attr_u32(&m, RTA_TABLE, (uint32_t)table) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    return nl_ack(s, &m, what, err, errsz);
}

int nl_route_replace(struct nl_sock *s, int family, const char *dst, int dst_len,
                     const char *gw, int oif, int table, int metric, int onlink,
                     char *err, size_t errsz)
{
    return route_msg(s, RTM_NEWROUTE, NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE, family,
                     dst, dst_len, gw, oif, table, metric, onlink, err, errsz);
}

int nl_route_del(struct nl_sock *s, int family, const char *dst, int dst_len,
                 const char *gw, int oif, int table, int metric,
                 char *err, size_t errsz)
{
    return route_msg(s, RTM_DELROUTE, NLM_F_ACK, family, dst, dst_len, gw, oif, table,
                     metric, 0, err, errsz);
}

/* Install one multipath default. The hop list is built by hand because each
 * rtnexthop record is length-prefixed and aligned as a whole; the gateway of a
 * hop rides inside its record, and the weight is the kernel's "hops" field
 * (iproute2 prints it one higher, which is the number an operator reads). */
int nl_route_replace_mp(struct nl_sock *s, int family, const char *dst, int dst_len,
                        int table, int metric, const struct nl_nexthop *nh, int nnh,
                        char *err, size_t errsz)
{
    struct nlmsg m;
    struct rtmsg *rtm;
    unsigned char mpbuf[256];
    int mpoff = 0;
    char what[160];
    int rc;

    if (nh == NULL || nnh <= 0 || nnh > NL_MAX_NEXTHOPS) {
        return err_set(err, errsz, "multipath hop count", EINVAL);
    }
    snprintf(what, sizeof(what), "RTM_NEWROUTE multipath default table %d metric %d (%d hops)",
             table, metric, nnh);
    rc = nlmsg_init(&m, RTM_NEWROUTE, NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE,
                    sizeof(struct rtmsg));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    rtm = NLMSG_DATA(m.h);
    rtm->rtm_family = (uint8_t)family;
    rtm->rtm_dst_len = (uint8_t)dst_len;
    rtm->rtm_src_len = 0;
    rtm->rtm_tos = 0;
    rtm->rtm_table = table <= 255 ? (uint8_t)table : RT_TABLE_UNSPEC;
    rtm->rtm_protocol = (uint8_t)V5_RTPROT;
    rtm->rtm_scope = RT_SCOPE_UNIVERSE;
    rtm->rtm_type = RTN_UNICAST;
    rtm->rtm_flags = 0;
    if (dst != NULL && dst[0] != '\0' && dst_len > 0) {
        unsigned char ip[16];
        int fl;

        if (nl_ip_parse(dst, &fl, ip, sizeof(ip)) < 0 || fl != family) {
            return err_set(err, errsz, what, EINVAL);
        }
        if (attr_ip(&m, RTA_DST, family, ip) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
    }
    if (table > 255 && attr_u32(&m, RTA_TABLE, (uint32_t)table) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (metric >= 0 && attr_u32(&m, RTA_PRIORITY, (uint32_t)metric) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    for (int i = 0; i < nnh; i++) {
        struct rtnexthop *rtnh;
        struct rtattr *a;
        unsigned char ip[16];
        int fl;
        int start = mpoff;
        int oif = nh[i].oif;

        if (oif <= 0 && nh[i].dev[0] != '\0') {
            oif = (int)if_nametoindex(nh[i].dev);
        }
        if (oif <= 0) {
            return err_set(err, errsz, what, ENODEV);
        }
        if (nh[i].gw[0] != '\0' &&
            (nl_ip_parse(nh[i].gw, &fl, ip, sizeof(ip)) < 0 || fl != family)) {
            return err_set(err, errsz, what, EINVAL);
        }
        if (mpoff + (int)RTNH_LENGTH(RTA_ALIGN(RTA_LENGTH(16))) > (int)sizeof(mpbuf)) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
        memset(mpbuf + mpoff, 0, RTNH_LENGTH(0));
        rtnh = (struct rtnexthop *)(mpbuf + mpoff);
        rtnh->rtnh_len = (unsigned short)RTNH_LENGTH(0);
        rtnh->rtnh_flags = nh[i].onlink ? RTNH_F_ONLINK : 0;
        rtnh->rtnh_hops = (unsigned char)(nh[i].weight > 0 ? nh[i].weight - 1 : 0);
        rtnh->rtnh_ifindex = oif;
        mpoff += RTNH_LENGTH(0);
        if (nh[i].gw[0] != '\0') {
            size_t n = (family == AF_INET6) ? 16u : 4u;
            a = (struct rtattr *)(mpbuf + mpoff);
            a->rta_type = RTA_GATEWAY;
            a->rta_len = (unsigned short)RTA_LENGTH(n);
            memcpy(RTA_DATA(a), ip, n);
            mpoff += (int)RTA_ALIGN(a->rta_len);
        }
        rtnh = (struct rtnexthop *)(mpbuf + start);
        rtnh->rtnh_len = (unsigned short)(mpoff - start);
        mpoff = start + (int)RTNH_ALIGN(rtnh->rtnh_len);
    }
    if (attr_put(&m, RTA_MULTIPATH, mpbuf, (size_t)mpoff) == NULL) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    return nl_ack(s, &m, what, err, errsz);
}


/* ---- rule operations ------------------------------------------------- */

static int rule_msg(struct nl_sock *s, uint16_t type, uint16_t flags, int family,
                    int priority, int table, unsigned mark, unsigned mask,
                    char *err, size_t errsz)
{
    struct nlmsg m;
    struct fib_rule_hdr *frh;
    char what[96];
    int rc;

    snprintf(what, sizeof(what), "%s prio %d table %d mark 0x%x/0x%x",
             type == RTM_NEWRULE ? "RTM_NEWRULE" : "RTM_DELRULE", priority, table, mark, mask);
    rc = nlmsg_init(&m, type, flags, sizeof(struct fib_rule_hdr));
    if (rc != 0) {
        return err_set(err, errsz, what, -rc);
    }
    frh = NLMSG_DATA(m.h);
    frh->family = (uint8_t)family;
    frh->dst_len = 0;
    frh->src_len = 0;
    frh->tos = 0;
    frh->table = table <= 255 ? (uint8_t)table : RT_TABLE_UNSPEC;
    frh->action = FR_ACT_TO_TBL;
    frh->flags = 0;
    if (attr_u32(&m, FRA_PRIORITY, (uint32_t)priority) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    if (mark != 0) {
        if (attr_u32(&m, FRA_FWMARK, mark) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
        if (mask != 0 && attr_u32(&m, FRA_FWMASK, mask) != 0) {
            return err_set(err, errsz, what, EMSGSIZE);
        }
    }
    if (table > 255 && attr_u32(&m, FRA_TABLE, (uint32_t)table) != 0) {
        return err_set(err, errsz, what, EMSGSIZE);
    }
    return nl_ack(s, &m, what, err, errsz);
}

int nl_rule_add(struct nl_sock *s, int family, int priority, int table,
                unsigned mark, unsigned mask, char *err, size_t errsz)
{
    return rule_msg(s, RTM_NEWRULE, NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL, family,
                    priority, table, mark, mask, err, errsz);
}

int nl_rule_del(struct nl_sock *s, int family, int priority, int table,
                unsigned mark, unsigned mask, char *err, size_t errsz)
{
    return rule_msg(s, RTM_DELRULE, NLM_F_ACK, family, priority, table, mark, mask,
                    err, errsz);
}
