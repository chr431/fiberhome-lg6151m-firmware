/* v5backoff - bounded exponential respawn backoff. */
#include "v5backoff.h"

#define V5_BACKOFF_MAX_SHIFT 16

void v5_backoff_init(struct v5_backoff *b, unsigned base_ms, unsigned max_ms, unsigned stable_ms)
{
    if (b == NULL) {
        return;
    }
    b->base_ms = v5_backoff_clamp(base_ms, max_ms);
    b->max_ms = max_ms;
    b->stable_ms = stable_ms;
    b->fails = 0;
}

unsigned v5_backoff_clamp(unsigned base_ms, unsigned max_ms)
{
    if (base_ms == 0) {
        base_ms = 1;
    }
    if (max_ms == 0) {
        max_ms = 1;
    }
    return base_ms > max_ms ? max_ms : base_ms;
}

void v5_backoff_reset(struct v5_backoff *b)
{
    if (b != NULL) {
        b->fails = 0;
    }
}

static unsigned delay_for(const struct v5_backoff *b)
{
    unsigned delay;
    unsigned shift = b->fails > 0 ? b->fails - 1 : 0;

    if (shift > V5_BACKOFF_MAX_SHIFT) {
        shift = V5_BACKOFF_MAX_SHIFT;
    }
    delay = b->base_ms == 0 ? 1 : b->base_ms;
    for (unsigned i = 0; i < shift; i++) {
        if (delay >= b->max_ms / 2) {
            delay = b->max_ms;
            break;
        }
        delay *= 2;
    }
    if (delay > b->max_ms) {
        delay = b->max_ms;
    }
    return delay;
}

unsigned v5_backoff_on_exit(struct v5_backoff *b, unsigned long long uptime_ms)
{
    if (b == NULL) {
        return 1;
    }
    if (b->stable_ms > 0 && uptime_ms >= (unsigned long long)b->stable_ms) {
        b->fails = 0;
    }
    if (b->fails < 1000) {
        b->fails++;
    }
    return delay_for(b);
}

unsigned v5_backoff_current(const struct v5_backoff *b)
{
    if (b == NULL) {
        return 1;
    }
    return delay_for(b);
}
