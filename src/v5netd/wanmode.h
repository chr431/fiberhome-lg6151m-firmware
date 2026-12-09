/* wanmode - the egress plan: one document, five modes (ADR-0032).
 *
 * The document is a small key=value file the operator's boot script (S36wan)
 * and this daemon both read, so a mode is one fact in one place:
 *
 *   mode=cellular_only|cellular_preferred|ethernet_only|ethernet_preferred|split
 *   weight=30          wire share in split mode, 5..95 (the bearer takes the rest)
 *   wire=eth1          the wired uplink's netdev
 *   bearer=wwan0       the cellular bearer's netdev
 *   prefer=bearer|wire legacy alias for cellular_preferred|ethernet_preferred
 *
 * V4's vocabulary (cell_only, cell_prio, eth_prio, eth_only, weight) is accepted
 * as an alias so a migrated configuration keeps its meaning.
 *
 * Original code, MIT.
 */
#ifndef V5NETD_WANMODE_H
#define V5NETD_WANMODE_H

#include <net/if.h>
#include <stddef.h>

#define NM_WAN_ERRLEN 160

enum nm_wan_mode {
    NM_WAN_CELLULAR_ONLY = 0,
    NM_WAN_CELLULAR_PREFERRED,
    NM_WAN_ETHERNET_ONLY,
    NM_WAN_ETHERNET_PREFERRED,
    NM_WAN_SPLIT
};

#define NM_WAN_WEIGHT_MIN 5
#define NM_WAN_WEIGHT_MAX 95
#define NM_WAN_WEIGHT_DEFAULT 50

struct nm_wan_policy {
    int present;                 /* the document existed (or was parsed) */
    enum nm_wan_mode mode;
    int weight;                  /* wire share, split only */
    char bearer[IF_NAMESIZE];    /* "" = the daemon's compiled default */
    char wire[IF_NAMESIZE];      /* "" = no wired uplink named */
    char err[NM_WAN_ERRLEN];        /* non-empty: the document was refused */
};

const char *nm_wan_mode_name(enum nm_wan_mode m);
int nm_wan_mode_from_name(const char *s, enum nm_wan_mode *out);

/* Fill the shipped defaults (prefer the bearer, weight 50, no devices). */
void nm_wan_policy_defaults(struct nm_wan_policy *p);

/* Parse the document text. Returns 0 and fills *p; a refused document leaves
 * *p at the defaults and fills p->err. */
int nm_wan_policy_parse(const char *text, struct nm_wan_policy *p);

/* Parse a document file; a missing file is not an error (present stays 0). */
int nm_wan_policy_read(const char *path, struct nm_wan_policy *p);

/* One line of JSON for the CLI and the control plane's view. */
int nm_wan_policy_json(const struct nm_wan_policy *p, char *out, size_t outsz);

#endif
