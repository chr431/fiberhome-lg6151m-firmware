/* lg_backoff - bounded exponential respawn backoff.
 *
 * Delay sequence with base=200ms, max=5000ms:
 *   200, 400, 800, 1600, 3200, 5000, 5000, ...
 * A run that stays up for stable_ms resets the failure counter, so a normal
 * "kill -9 then wait" case restarts after base_ms, not max_ms.
 */
#ifndef LG_BACKOFF_H
#define LG_BACKOFF_H

#include <stddef.h>

struct lg_backoff {
    unsigned base_ms;
    unsigned max_ms;
    unsigned stable_ms;
    unsigned fails;
};

void lg_backoff_init(struct lg_backoff *b, unsigned base_ms, unsigned max_ms, unsigned stable_ms);
void lg_backoff_reset(struct lg_backoff *b);
/* Record an exit that ended after uptime_ms; returns the delay to apply. */
unsigned lg_backoff_on_exit(struct lg_backoff *b, unsigned long long uptime_ms);
unsigned lg_backoff_current(const struct lg_backoff *b);
/* Clamp helper used by the manifest parser and by tests. */
unsigned lg_backoff_clamp(unsigned base_ms, unsigned max_ms);

#endif
