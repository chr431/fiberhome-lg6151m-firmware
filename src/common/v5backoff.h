/* v5backoff - bounded exponential respawn backoff.
 *
 * Delay sequence with base=200ms, max=5000ms:
 *   200, 400, 800, 1600, 3200, 5000, 5000, ...
 * A run that stays up for stable_ms resets the failure counter, so a normal
 * "kill -9 then wait" case restarts after base_ms, not max_ms.
 */
#ifndef V5BACKOFF_H
#define V5BACKOFF_H

#include <stddef.h>

struct v5_backoff {
    unsigned base_ms;
    unsigned max_ms;
    unsigned stable_ms;
    unsigned fails;
};

void v5_backoff_init(struct v5_backoff *b, unsigned base_ms, unsigned max_ms, unsigned stable_ms);
void v5_backoff_reset(struct v5_backoff *b);
/* Record an exit that ended after uptime_ms; returns the delay to apply. */
unsigned v5_backoff_on_exit(struct v5_backoff *b, unsigned long long uptime_ms);
unsigned v5_backoff_current(const struct v5_backoff *b);
/* Clamp helper used by the manifest parser and by tests. */
unsigned v5_backoff_clamp(unsigned base_ms, unsigned max_ms);

#endif
