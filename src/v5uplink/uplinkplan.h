/* uplinkplan - the uplink plugin's declarative plan: parse, validate, render.
 *
 * The plugin (ADR-0019) may only describe what it wants. This module is the
 * whole of "what does V5 accept": it takes the one JSON object the plugin
 * printed on stdout and either turns it into the fragment v5netd merges, or
 * says why it will not. Pure logic - no fork, no file, no netlink - so the
 * host tests exercise exactly the rules the box applies.
 * Original code, MIT.
 */
#ifndef UPLINKPLAN_H
#define UPLINKPLAN_H

#include <stddef.h>

#define UPLINK_SCHEMA "v5.uplink.plan.v1"
#define UPLINK_NETD_SCHEMA "v5.net.uplink.v1"
#define UPLINK_ERRLEN 256
#define UPLINK_OUTPUT_MAX 4096
#define UPLINK_TABLE 254            /* the default route lives in main */

/* The supervisor's cadence: clamps, and the renewal point of a session plan.
 * Half a ttl is the rule because a session that dies between two rounds is the
 * one failure an operator reads as "it logged out". */
#define UPLINK_WAKE_MIN 15
#define UPLINK_WAKE_MAX 3600
#define UPLINK_WAKE_DEF 300

/* Two shapes, and the plugin says which by what it leaves out:
 *  - a network plan names a gateway (and maybe an address): V5 installs it;
 *  - a session plan names only ttl_s: the plugin authenticated at layer two
 *    and has nothing for the route table, so V5 records liveness and keeps
 *    the uplink's addressing as the rest of the boot chain left it. */
struct uplink_plan {
    char device[16];
    char address[64];
    int prefix;                     /* 0 when the plan adds no address */
    char gateway[64];               /* "" for a session plan */
    int metric;                     /* the uplink's own default-route metric */
    int ttl_s;                      /* 0 for a network plan */
    char note[128];
};

/* The facts the plan is judged against, supplied by the caller so this file
 * never reads the system: the interface V5 owns, the bearer's, and the two
 * networks a plan must not overlap. */
struct uplink_env {
    const char *device;
    const char *bearer_device;
    const char *lan_cidr;
    const char *bearer_cidr;
};

int uplink_plan_parse(struct uplink_plan *p, const char *text, size_t len,
                      const struct uplink_env *env, char *err, size_t errsz);
int uplink_plan_render(const struct uplink_plan *p, const struct uplink_env *env,
                       const char *plugin, const char *generated_at,
                       char *out, size_t outsz, char *err, size_t errsz);

/* The two address rules every uplink address is judged by, opened for the
 * link document's checker (ADR-0055) so the rule has one owner: a usable
 * IPv4 host address (not 0/8, loopback, multicast nor the limited
 * broadcast), and whether address/prefix falls inside a CIDR. */
int uplink_ipv4_host(const char *text, unsigned *out);
int uplink_ipv4_in_cidr(const char *cidr, unsigned addr, int prefix);

/* What a configured login leaves behind when it cannot say anything: it still
 * owns its interface and declares nothing, so v5netd reaps whatever the last
 * round put there instead of leaving an address nothing confirms. */
int uplink_plan_render_withdraw(const struct uplink_env *env, const char *plugin,
                                const char *generated_at, char *out, size_t outsz,
                                char *err, size_t errsz);

/* How long the supervisor may wait before the next round: half the session's
 * ttl when the last plan was a session plan, else the operator's interval. */
int uplink_next_wake(int interval_s, int ttl_s);

#endif /* UPLINKPLAN_H */
