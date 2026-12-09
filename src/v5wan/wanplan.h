/* wanplan - multi-WAN policy: failover state machine and routing plan.
 *
 * Pure logic plus the plan JSON that v5netd consumes. The plan is a file, not
 * a netlink write: v5wan never touches the kernel, which keeps v5netd the
 * single writer of routes and rules. Original code, MIT.
 */
#ifndef WANPLAN_H
#define WANPLAN_H

#include <net/if.h>
#include <stddef.h>

#define WAN_MAX_PROFILES 4
#define WAN_MAX_TARGETS 4
#define WAN_ERRLEN 512
#define WAN_PLAN_MAX 8192

struct wan_probe_cfg {
    char type[8];               /* dns | tcp | icmp */
    char targets[WAN_MAX_TARGETS][64];
    size_t ntargets;
    int port;                   /* tcp only */
    int interval_ms;
    int timeout_ms;
    int fail_threshold;
    int rise_threshold;
};

struct wan_profile {
    char name[32];
    char device[IF_NAMESIZE];
    char gateway[64];
    int table;
    int fwmark;
    int metric;
    int priority;               /* 1 = most preferred */
    struct wan_probe_cfg probe;
};

struct wan_model {
    char schema[24];
    struct wan_profile profiles[WAN_MAX_PROFILES];
    size_t nprofiles;
    int priority_base;
    int stickiness_ms;
    char plan_path[128];
    char err[WAN_ERRLEN];
};

struct wan_profile_state {
    int up;
    int fail_count;
    int ok_count;
    unsigned long long last_change_ms;
};

struct wan_decision {
    int active;                 /* index, -1 when no uplink */
    char name[32];
    int changed;
    char reason[160];
};

void wan_init(struct wan_model *m);
int wan_parse(struct wan_model *m, const char *text, size_t len, const char *origin);
int wan_parse_file(struct wan_model *m, const char *path);

/* Advance the state machine from one reachability round. Pure. */
int wan_evaluate(const struct wan_model *m, const int reachable[], unsigned long long now_ms,
                 struct wan_profile_state states[], struct wan_decision *out);

/* Render the plan consumed by v5netd --wan-plan. */
int wan_plan_render(const struct wan_model *m, const struct wan_decision *d,
                    const struct wan_profile_state states[], const char *generated_at,
                    char *out, size_t outsz);
int wan_model_json(const struct wan_model *m, char *out, size_t outsz);
int wan_decision_json(const struct wan_decision *d, const struct wan_profile_state states[],
                      size_t nprofiles, char *out, size_t outsz);

#endif /* WANPLAN_H */
