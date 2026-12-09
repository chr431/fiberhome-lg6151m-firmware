/* netmodel - declarative V5 network model, validation, and reconcile plan.
 *
 * Pure logic: no sockets, no privileges. v5netd turns a plan into netlink
 * operations; host tests exercise the same planner without a kernel.
 * Original code, MIT.
 */
#ifndef NETMODEL_H
#define NETMODEL_H

#include <net/if.h>
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

#include "nl.h"
#include "probe.h"
#include "wanmode.h"

#define NM_MAX_LINKS 32
#define NM_MAX_ADDRS 64
#define NM_MAX_ROUTES 64
#define NM_MAX_RULES 32
/* The plan is a delta against the kernel's *live* state, and nl.c grows that
 * snapshot without a model cap. A fixed 160-op array therefore turned a churn
 * window (a modem redial stacking routes, a split-mode flap) into a permanent
 * convergence refusal (audit A26). NM_MAX_OPS is the initial allocation, the
 * ceiling only stops a pathological kernel from eating memory, and the error
 * names both numbers so the failure is diagnosable. */
#define NM_MAX_OPS 160
#define NM_MAX_OPS_CEILING 1024
#define NM_ERRLEN 512

#define NM_RULE_PRIO_MIN 1000
#define NM_RULE_PRIO_MAX 1999
#define NM_MAX_SYSCTLS 8
#define NM_SYSCTL_VALUE 32

enum nm_kind {
    NM_KIND_PHYSICAL = 0,   /* exists already; never created or deleted */
    NM_KIND_DUMMY,
    NM_KIND_VETH,
    NM_KIND_BRIDGE,
    NM_KIND_VLAN
};

struct nm_link {
    char name[IF_NAMESIZE];
    enum nm_kind kind;
    int mtu;                    /* 0 = leave */
    int up;                     /* 1 = up */
    char peer[IF_NAMESIZE];     /* veth peer, else "" */
    char parent[IF_NAMESIZE];   /* vlan parent, else "" */
    int vid;
    char master[IF_NAMESIZE];   /* bridge membership, else "" */
    char mac[32];               /* desired link address: a literal MAC, or
                                 * "netid:<KEY>" resolved from netid.env at load
                                 * time ("" = leave the kernel's address alone) */
    int implicit_peer;          /* veth peer: created implicitly, never on its own */
};

struct nm_addr {
    char ifname[IF_NAMESIZE];
    int family;                 /* AF_INET / AF_INET6 */
    char addr[64];              /* canonical text */
    int prefix;
    int prefix_route;           /* 0 -> IFA_F_NOPREFIXROUTE (routes are declared) */
};

struct nm_route {
    int family;
    char dst[64];               /* canonical network address; "" with dst_len 0 */
    int dst_len;
    char gw[64];
    char dev[IF_NAMESIZE];
    int table;
    int metric;
    /* The gateway is not inside any prefix this interface holds (RTNH_F_ONLINK).
     * Declared, it survives a re-set; copied from the incumbent when the
     * arbiter moves the bearer's route, because the modem put it there. */
    int onlink;
};

struct nm_rule {
    int family;
    int priority;
    int table;
    unsigned mark;
    unsigned mask;
};

/* Kernel sysctls are not netlink objects, but NAT/forwarding needs them.
 * v5netd owns a small explicit set: keys must start with "net.", plus the
 * one non-net key named for a reason in netmodel.c (print-fatal-signals). */
struct nm_sysctl {
    char key[64];
    char value[NM_SYSCTL_VALUE];
};

struct nm_sysctl_result {
    int total;
    int drift;
    int applied;
    int failed;
    char errors[2][256];
};

struct nm_model {
    char schema[32];
    char name[64];
    int reconcile_addresses;    /* reap non-dynamic addrs on declared interfaces */
    int delete_stale_links;     /* reap v5-created links that are no longer desired */
    int reconcile_interval_ms;
    int op_timeout_ms;
    unsigned rule_prio_min;
    unsigned rule_prio_max;
    struct nm_link links[NM_MAX_LINKS];
    size_t nlinks;
    struct nm_addr addrs[NM_MAX_ADDRS];
    size_t naddrs;
    struct nm_route routes[NM_MAX_ROUTES];
    size_t nroutes;
    struct nm_rule rules[NM_MAX_RULES];
    size_t nrules;
    struct nm_sysctl sysctls[NM_MAX_SYSCTLS];
    size_t nsysctls;
    /* Interfaces whose addresses the model owns even when it declares none:
     * the uplink plan's, so that a plan which withdraws its address has the
     * previous one reaped instead of left standing. */
    char own_addrs[4][IF_NAMESIZE];
    size_t nown_addrs;
    /* The default-path arbiter (ADR-0020): when bearer_metric_set, the bearer's
     * default route is the model's to place. The route is the modem's own - its
     * gateway is read from the kernel, never declared - so all the model says
     * is which metric it should carry: 0 while the bearer is the only path,
     * high while the uplink is up and the operator asked for the wire. Any
     * other default on that device is reaped, because two defaults with
     * different metrics are a race the kernel breaks by metric, not by intent. */
    char bearer_dev[IF_NAMESIZE];
    int bearer_metric;
    int bearer_metric_set;
    /* The egress plan (ADR-0032): five modes over the same two devices, with
     * one document as their only writer. |wan| is the parsed document; the
     * three flags below are this pass's decision, computed by the caller from
     * the document plus what the kernel and the probe say right now. */
    struct nm_wan_policy wan;
    char wire_dev[IF_NAMESIZE];   /* "" = the document names no wired uplink */
    int wan_split;                /* install the weighted multipath default */
    int wan_suppress_wire;        /* cellular_only: no wired default at all */
    int wan_suppress_bearer;      /* ethernet_only: no bearer default at all */
    /* The bearer gateway an "only" mode deleted, saved by the daemon so the
     * next mode can put the route back without waiting for a redial. */
    char bearer_gw_saved[64];
    int bearer_onlink_saved;
    /* The arbiter's own observation (ADR-0021): the probe that decides whether
     * a wire which still holds an address is still forwarding. The parameters
     * live in the model ("arbiter":{"probe":{...}}) so detection time is a
     * configuration, not a build; the target is never declared - it is the
     * uplink route's gateway, read from the merged plan. */
    struct probe_cfg probe;
    char err[NM_ERRLEN];
};

enum nm_op_kind {
    NM_OP_RULE_DEL = 0,
    NM_OP_ROUTE_DEL,
    NM_OP_ADDR_DEL,
    NM_OP_LINK_DEL,
    NM_OP_LINK_ADD,
    NM_OP_LINK_MASTER,
    NM_OP_LINK_MAC,
    NM_OP_LINK_SET,
    NM_OP_ADDR_ADD,
    NM_OP_ROUTE_SET,
    NM_OP_ROUTE_MP,   /* one default route with weighted nexthops (split mode) */
    NM_OP_RULE_ADD
};

struct nm_op {
    enum nm_op_kind kind;
    int order;
    char text[320];
    int ifindex;                /* 0 when the device must be resolved by name */
    char ifname[IF_NAMESIZE];
    struct nm_link link;
    struct nm_addr addr;
    struct nm_route route;
    struct nm_rule rule;
    /* NM_OP_ROUTE_MP: the nexthops in kernel order. |route| carries the key
     * (default, main table, metric) the multipath route is installed under. */
    struct nl_nexthop nh[NL_MAX_NEXTHOPS];
    int nnh;
};

struct nm_plan {
    struct nm_op *ops;
    size_t nops;
    size_t cap;                 /* allocation; grows past NM_MAX_OPS (A26) */
    size_t adds, dels, sets, conflicts;
    char warnings[4][160];
    size_t nwarnings;
    char err[NM_ERRLEN];
};

/* Model construction. */
void nm_init(struct nm_model *m);
int nm_parse(struct nm_model *m, const char *text, size_t len, const char *origin);
int nm_parse_file(struct nm_model *m, const char *path);
int nm_merge_wan_plan(struct nm_model *m, const char *path);
/* The uplink plugin's plan: the same routes, plus the one address a login may
 * have produced. v5uplink writes it; the plugin never touches the kernel. */
int nm_merge_uplink_plan(struct nm_model *m, const char *path);
/* The uplink links' plans (ADR-0054): every <link>.plan.json in a directory,
 * listed by name. v5uplink writes one per link; the daemon merges each in that
 * order and re-reads the model when the set changes. */
#define NM_LINK_PLANS_MAX 8
#define NM_LINK_PLAN_NAME 64
struct nm_link_plan {
    char name[NM_LINK_PLAN_NAME];   /* the file's name, "<link>.plan.json" */
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtime;
};
/* How many link plans the directory holds, at most `max`. A directory that is
 * not given or cannot be read holds none. */
int nm_link_plans(const char *dir, struct nm_link_plan *out, int max);
/* Whether two listings are the same files, unchanged. */
int nm_link_plans_same(const struct nm_link_plan *a, int na,
                       const struct nm_link_plan *b, int nb);
/* The default-path policy S36wan writes (ADR-0020): "key=value" pairs separated
 * by spaces or newlines, so a writer may put one pair per line or all of them
 * on one. Keys this does not know are ignored; an absent or unknown |prefer|
 * reads "bearer", which is the box before the arbiter existed. */
int nm_policy_parse(const char *text, char *prefer, size_t prefersz, char *bearer,
                    size_t bearersz);

/* The first hop the arbiter probes (ADR-0021): the gateway of the default
 * route the uplink plan installed, i.e. one whose device the model owns the
 * addresses of. Returns 1 and fills |dev|/|gw| when such a route exists, 0
 * when the wire has no default to be the next hop of. */
int nm_probe_target(const struct nm_model *m, char *dev, size_t devsz, char *gw,
                    size_t gwsz);

/* Declare that |m| owns |ifname|'s addresses even with none declared. */
void nm_model_own_addrs(struct nm_model *m, const char *ifname);
const char *nm_kind_name(enum nm_kind k);
const char *nm_family_text(int family);

/* Link-layer addresses. A model may carry a literal MAC or "netid:<KEY>", and
 * the boot chain keeps the per-unit identity outside git: S15netid derives it
 * from the eMMC serial and leaves it in /run/v5/netid.env, which
 * nm_resolve_macs() reads. An unresolved reference is not an error - the layer
 * comes up on the kernel's address and |warn| says why - because a MAC is an
 * identity, never a prerequisite for the LAN. */
int nm_mac_parse(const char *text, unsigned char out[6]);
int nm_mac_format(const unsigned char raw[6], char *out, size_t outsz);
int nm_resolve_macs(struct nm_model *m, const char *path, char *warn, size_t warnsz);

/* Plan build: desired (model) vs actual (kernel state). Pure. */
struct nm_plan *nm_plan_new(void);
void nm_plan_free(struct nm_plan *p);
int nm_plan_build(const struct nm_model *m, const struct nl_state *st, struct nm_plan *p);

/* Sysctls: |root| defaults to /proc/sys at the call site; tests pass a temp dir. */
int nm_sysctl_path(const char *key, const char *root, char *out, size_t outsz);
int nm_sysctl_read(const char *root, const char *key, char *out, size_t outsz);
int nm_sysctl_apply(const struct nm_model *m, const char *root, int dry_run,
                    struct nm_sysctl_result *res, char *err, size_t errsz);

/* JSON emitters (used by v5netd CLI/status and by host tests). */
int nm_plan_json(const struct nm_plan *p, char *out, size_t outsz);
int nm_model_json(const struct nm_model *m, char *out, size_t outsz);
int nm_state_json(const struct nl_state *st, char *out, size_t outsz);

#endif /* NETMODEL_H */
