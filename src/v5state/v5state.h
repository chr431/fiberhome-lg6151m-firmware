/* v5state - V5 state schema v1: one writer, atomic publish, line protocol.
 *
 * Schema v1 adds explicit sections (services/network/wifi/modem/health) on
 * top of the P1 flat fact map. The flat map is still published as "facts" so
 * P1-era readers keep working; new readers should use the sections.
 */
#ifndef V5STATE_H
#define V5STATE_H

#include <stddef.h>

#include "lg_json.h"

#define V5_STATE_SCHEMA "v5.state.v1"
/* The fact table is the one bounded resource every L3 producer writes into,
 * and it fails closed and quietly: past the cap a SET is refused with an
 * ERR the producers do not read, so the fact simply never appears. Measured
 * 2026-11-18 on alpha.30.dev.1: 13 manifests + 29 health rows reached exactly
 * 128, the last two producers lost their writes, and the box booted with
 * modem.data_if_up and every time.* key missing - bearer.path and time.sync
 * read unknown and v5timed, which gates its queries on the bearer fact, left
 * the clock at 1970. The chain and the arithmetic are in
 * docs/investigations/state-table-saturation.md; tests/unit/test_state_capacity.py
 * keeps 1.5x headroom over the live demand so the next row or service fails
 * the gate, not the boot. Raised 320 -> 384 on 2026-12-03: v5fan (a manifest,
 * three rows and four keys) took the gate's demand to 215, and 1.5x of that
 * is 323; each fact is 288 bytes, so the 64 cost 18 KiB. */
#define V5_STATE_MAX_FACTS 384
#define V5_STATE_KEY_MAX 96
#define V5_STATE_VALUE_MAX 192
#define V5_STATE_SECTIONS 5

struct v5_fact {
    char key[V5_STATE_KEY_MAX];
    char value[V5_STATE_VALUE_MAX];
};

struct v5_state {
    struct v5_fact facts[V5_STATE_MAX_FACTS];
    size_t count;
    /* Counts content changes, not protocol traffic: a SET that stores the
     * value already there leaves it. v5health keys its snapshot re-parse off
     * this number (ADR-0033), so a no-op SET from a polling producer must not
     * look like news. */
    unsigned long long generation;
    unsigned long long publishes;
    unsigned long long last_publish_us;
    unsigned long long last_publish_ms;
    unsigned long long last_change_ms;
    unsigned long long rejected;
    int dirty;
    /* The pid at the other end of the line being handled (SO_PEERCRED). A
     * refusal is the one answer an operator cannot trace from its content -
     * "invalid-key:1" names no producer - so the peer is kept with the
     * refusal. 0 when the caller is not a socket peer, which is every host
     * test and the in-process path. */
    int peer_pid;
    char boot_id[64];
    char last_error[128];
};

void v5_state_init(struct v5_state *st);
/* Load an existing state file (P1 flat or v1 sectioned) and continue its
 * generation. Missing or invalid files are not fatal: they start generation 1. */
int v5_state_load(struct v5_state *st, const char *path);
int v5_state_set(struct v5_state *st, const char *key, const char *value);
int v5_state_del(struct v5_state *st, const char *key);
const char *v5_state_get(const struct v5_state *st, const char *key);
int v5_state_key_valid(const char *key);
int v5_state_serialize(const struct v5_state *st, struct lg_buf *out);
int v5_state_publish(struct v5_state *st, const char *dir, const char *name);
/* One protocol line in, one reply line out. Returns 0 when the client asked
 * to quit, 1 otherwise. */
int v5_state_handle_line(struct v5_state *st, const char *line,
                         char *reply, size_t replysz,
                         const char *dir, const char *name);

#endif
