/* nl - raw rtnetlink for V5 (no libmnl, no libnl).
 *
 * V5 targets musl static binaries, so this module speaks NETLINK_ROUTE
 * directly: links (dummy/veth/bridge/vlan), addresses, routes, rules.
 * Original code, MIT.
 */
#ifndef V5NL_H
#define V5NL_H

#include <net/if.h>
#include <stddef.h>
#include <stdint.h>

/* Routing protocol marker owned by v5netd. Any route carrying this
 * rtm_protocol is v5netd-managed and may be reaped when it is no longer
 * desired. Kernel-assigned protocols (kernel/boot/dhcp/static) are never
 * touched. 200 is not in iproute2's rt_protos table, so the kernel prints
 * it literally as "proto 200" and it cannot be confused with another daemon. */
#define V5_RTPROT 200

#define NL_ERRLEN 256

struct nl_sock {
    int fd;
    uint32_t seq;
};

struct nl_link {
    char name[IF_NAMESIZE];
    int ifindex;
    unsigned flags;
    int mtu;
    int master;
    char master_name[IF_NAMESIZE];
    char kind[32];          /* "physical" when the link has no linkinfo kind */
    int vlan_id;
    int link;               /* parent ifindex for vlan/macvlan */
    char operstate[16];
    char addr[32];          /* MAC, lowercase colon form */
    int txqlen;
};

struct nl_addr {
    int ifindex;
    char ifname[IF_NAMESIZE];
    int family;             /* AF_INET / AF_INET6 */
    int prefixlen;
    char addr[64];
    unsigned flags;         /* IFA_F_* */
    unsigned scope;
};

struct nl_route {
    int family;
    char dst[64];           /* "" for default */
    int dst_len;
    char gw[64];            /* "" when none */
    int oif;
    char dev[IF_NAMESIZE];
    int table;
    unsigned proto;
    unsigned scope;
    unsigned type;
    int metric;
    unsigned mark;
    /* RTNH_F_ONLINK: the gateway is not inside any prefix the interface holds.
     * It matters because the modem's bring-up installs its default route with
     * it ("onlink" bypasses the subnet check) and a re-set that dropped the
     * flag would leave a route the kernel no longer considers valid if the
     * prefix ever stops covering the gateway (ADR-0021 measured it on the
     * bearer: a /25 that does cover it, so the drop was invisible here). */
    int onlink;
    /* A default route with RTA_MULTIPATH: the split mode's own object. The
     * kernel dump never carries RTA_GATEWAY for it, so the hop list is kept in
     * a canonical text form ("gw/dev/weight;...") that the planner compares
     * against what it asked for - otherwise every reconcile would see a route
     * it cannot recognise and re-install it. */
    int multipath;
    char mp[192];
};

/* One next hop of a weighted multipath route (RTA_MULTIPATH). */
#define NL_MAX_NEXTHOPS 4
struct nl_nexthop {
    char gw[64];
    char dev[IF_NAMESIZE];
    int oif;
    int weight;      /* kernel weight, 1..256 (iproute2 prints it as-is) */
    int onlink;
};

struct nl_rule {
    int family;
    int priority;
    int table;
    unsigned mark;
    unsigned mask;
    int action;
    char iif[IF_NAMESIZE];
    char oif[IF_NAMESIZE];
    char dst[64];
    int dst_len;
};

struct nl_state {
    struct nl_link *links;
    size_t nlinks, cap_links;
    struct nl_addr *addrs;
    size_t naddrs, cap_addrs;
    struct nl_route *routes;
    size_t nroutes, cap_routes;
    struct nl_rule *rules;
    size_t nrules, cap_rules;
};

int nl_open(struct nl_sock *s, char *err, size_t errsz);
void nl_close(struct nl_sock *s);

/* Read the full link/addr/route/rule state. Returns 0 or -errno. */
int nl_state_read(struct nl_sock *s, struct nl_state *st, char *err, size_t errsz);
void nl_state_free(struct nl_state *st);
const struct nl_link *nl_find_link(const struct nl_state *st, const char *name);
const struct nl_link *nl_find_link_index(const struct nl_state *st, int ifindex);

/* Address text helpers (no allocation). */
int nl_ip_parse(const char *text, int *family, unsigned char *buf, size_t bufsz);
const char *nl_ip_ntop(int family, const void *buf, char *out, size_t outsz);
int nl_family_name(int family);

/* Link operations. All return 0 or -errno and fill |err| on failure. */
int nl_link_add_dummy(struct nl_sock *s, const char *name, char *err, size_t errsz);
int nl_link_add_bridge(struct nl_sock *s, const char *name, char *err, size_t errsz);
int nl_link_add_vlan(struct nl_sock *s, const char *name, int parent_ifindex, int vid,
                     char *err, size_t errsz);
int nl_link_add_veth(struct nl_sock *s, const char *name, const char *peer,
                     char *err, size_t errsz);
/* up: 1 up, 0 down, -1 leave; mtu: >0 set, else leave; master: >0 set, 0 none, -1 leave */
int nl_link_set(struct nl_sock *s, int ifindex, int up, int mtu, int master,
                char *err, size_t errsz);
/* Set the link-layer address (six octets). The caller must have the link
 * administratively down: the kernel refuses the write with EBUSY otherwise
 * (measured on this board, 2026-11-13). */
int nl_link_set_mac(struct nl_sock *s, int ifindex, const unsigned char mac[6],
                    char *err, size_t errsz);
int nl_link_del(struct nl_sock *s, int ifindex, char *err, size_t errsz);

int nl_addr_add(struct nl_sock *s, int ifindex, int family, const char *addr, int prefix,
                unsigned flags, char *err, size_t errsz);
int nl_addr_del(struct nl_sock *s, int ifindex, int family, const char *addr, int prefix,
                char *err, size_t errsz);

int nl_route_replace(struct nl_sock *s, int family, const char *dst, int dst_len,
                     const char *gw, int oif, int table, int metric, int onlink,
                     char *err, size_t errsz);
int nl_route_del(struct nl_sock *s, int family, const char *dst, int dst_len,
                 const char *gw, int oif, int table, int metric,
                 char *err, size_t errsz);

/* Install one default route with weighted next hops (ADR-0032's split mode):
 * RTA_MULTIPATH, proto V5_RTPROT, table main, the metric given. The kernel
 * hashes each flow's 5-tuple and picks a next hop by weight, which is what
 * "share the egress by ratio" means here (measured on the box 2026-11-20:
 * 60/40 weights put 495 B on the wire and 346 B on the bearer for 60 flows).
 * A delete of the same key removes it again (nl_route_del). */
int nl_route_replace_mp(struct nl_sock *s, int family, const char *dst, int dst_len,
                        int table, int metric, const struct nl_nexthop *nh, int nnh,
                        char *err, size_t errsz);

int nl_rule_add(struct nl_sock *s, int family, int priority, int table,
                unsigned mark, unsigned mask, char *err, size_t errsz);
int nl_rule_del(struct nl_sock *s, int family, int priority, int table,
                unsigned mark, unsigned mask, char *err, size_t errsz);

/* Constants exported for the model layer. */
#define V5_RT_TABLE_UNSPEC 0

#endif /* V5NL_H */
