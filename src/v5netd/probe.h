/* probe - the arbiter's first-hop observation (ADR-0021).
 *
 * Pure logic: the hysteresis state machine that turns one answer into a
 * verdict, the ICMP echo an answer is measured against, and the reply
 * matching. No sockets, no privileges - the transport lives in v5netd.c, so
 * the host self-test exercises the same fold the daemon runs.
 * Original code, MIT.
 */
#ifndef PROBE_H
#define PROBE_H

#include <stddef.h>

/* Three values, like every other judgement on this box: "not measured" is a
 * value, not a zero. A boot that has not probed yet must not demote a path it
 * has not measured, so UNKNOWN keeps the policy and only DOWN moves it. */
enum probe_verdict {
    PROBE_UNKNOWN = 0,
    PROBE_UP = 1,
    PROBE_DOWN = 2
};

struct probe_cfg {
    int enabled;
    int interval_ms;
    int timeout_ms;
    int fail_threshold;
    int rise_threshold;
};

struct probe_state {
    enum probe_verdict verdict;
    int ok_streak;
    int fail_streak;
    unsigned long long sent;
    unsigned long long answered;
    unsigned long long last_answer_ms;   /* 0 = never */
    unsigned long long last_fail_ms;     /* 0 = never */
};

void probe_cfg_defaults(struct probe_cfg *c);

/* Fold one probe's outcome into the state. Returns 1 when the verdict moved,
 * 0 when it did not - a caller that acts on the change only reacts to a
 * transition, not to every answer. */
int probe_fold(struct probe_state *s, int ok, const struct probe_cfg *c,
               unsigned long long now);

const char *probe_verdict_name(enum probe_verdict v);

/* One ICMP echo request with a filled-in checksum. |buf| must hold at least
 * 8 bytes; the return value is the ICMP length. */
size_t probe_build_echo(unsigned char *buf, size_t bufsz, unsigned short id,
                        unsigned short seq);

/* 1 when |buf| (an IPv4 packet as a raw ICMP socket delivers it) is an echo
 * reply to |id|/|seq|. */
int probe_parse_reply(const unsigned char *buf, size_t len, unsigned short id,
                      unsigned short seq);

#endif /* PROBE_H */
