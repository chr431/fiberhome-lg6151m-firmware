/* v5fw - the firewall control's judgement, kept pure.
 *
 * The schedule lives in v5fw.c: it runs `v5nft status` on a cadence and
 * publishes one fact. What that fact is worth - is the running ruleset the
 * model's? - is decided here, so a host test can judge every answer v5nft can
 * give without a device, an nft binary or a firewall.
 *
 * Why this exists: docs/reference/port-surface.md finding F4. S35lan applies
 * the ruleset once at boot and nothing looks at it again, so a box whose
 * `v5nft apply` failed reads `ok` on every health row while its wildcard-bound
 * SSH and DHCP sit open on the WAN. A gate needs a schedule (AGENTS.md 7).
 */
#ifndef V5FW_CORE_H
#define V5FW_CORE_H

enum fw_state {
    FW_UNJUDGED = 0, /* the answer did not parse: publish nothing at all */
    FW_OK,           /* table present and the running set matches the model */
    FW_DRIFT,        /* table present, the running set differs from the model */
    FW_MISSING,      /* the table is not there at all */
    FW_NO_NFT,       /* the nft binary is absent: the model cannot be applied */
    FW_ERROR,        /* v5nft reported an error string: the control is unproven */
    FW_NO_FIELD      /* no diff.converged: status was asked without a model */
};

struct fw_verdict {
    enum fw_state state;
    const char *code; /* stable word for the log: ok|drift|missing|no-nft|error|no-field|unjudged */
};

/* Judge one `v5nft status` body. Never invents a verdict from a broken answer. */
struct fw_verdict fw_judge(const char *status_json);

/* 1 when the control holds: only FW_OK does. The plane judges eq:1. */
int fw_ok(struct fw_verdict v);

/* 1 when a re-apply could repair this state (drift or a missing table). */
int fw_repairable(struct fw_verdict v);

/* The re-apply budget: repairable, at least gap_ms since the last one, and
 * at most max_per_hour inside the hour that ends now. max_per_hour <= 0 means
 * no ceiling. A budget exists because a model that cannot converge must not
 * turn into a loop that reloads the firewall every tick. */
int fw_may_reapply(struct fw_verdict v, long long now_ms, long long last_ms,
                   long long gap_ms, int applied_in_hour, int max_per_hour);

#endif /* V5FW_CORE_H */