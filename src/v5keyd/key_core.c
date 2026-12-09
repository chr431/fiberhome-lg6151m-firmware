#include "key_core.h"

#include <stdio.h>

void v5_key_init(struct v5_key *k, int down_at_start)
{
    k->state = down_at_start ? V5_KEY_IGNORED : V5_KEY_IDLE;
    k->down_ms = 0;
    k->last_ms = 0;
}

int v5_key_event(struct v5_key *k, const struct v5_key_cfg *cfg, int value,
                 unsigned long long now_ms)
{
    int out = 0;

    if (value == 2) {
        return 0; /* the kernel's repeat of a held key */
    }
    if (value != 0) {
        /* A press. One already being timed, or one that was down at the
         * start, stays what it is: the timer is not restarted by a second
         * edge, which is what a bouncing contact looks like. */
        if (k->state == V5_KEY_IDLE) {
            k->state = V5_KEY_HOLDING;
            k->down_ms = now_ms;
        }
        return 0;
    }
    /* A release. */
    switch (k->state) {
    case V5_KEY_IDLE:
        break;
    case V5_KEY_IGNORED:
        k->state = V5_KEY_IDLE;
        out = V5_KEY_RELEASED;
        break;
    case V5_KEY_HOLDING:
        k->state = V5_KEY_IDLE;
        k->last_ms = now_ms - k->down_ms;
        /* Shorter than a hand can press: bounce, and nothing is shown. */
        if (k->last_ms >= cfg->min_press_ms) {
            out = V5_KEY_ACK;
        }
        break;
    case V5_KEY_ARMED:
        k->state = V5_KEY_IDLE;
        break;
    default:
        break;
    }
    return out;
}

int v5_key_poll(struct v5_key *k, const struct v5_key_cfg *cfg, unsigned long long now_ms)
{
    if (k->state != V5_KEY_HOLDING || now_ms - k->down_ms < cfg->hold_ms) {
        return 0;
    }
    k->state = V5_KEY_ARMED;
    return V5_KEY_FIRED;
}

int v5_key_is_down(const struct v5_key *k)
{
    return k->state == V5_KEY_HOLDING || k->state == V5_KEY_ARMED ||
           k->state == V5_KEY_IGNORED;
}

int v5_key_is_ignored(const struct v5_key *k)
{
    return k->state == V5_KEY_IGNORED;
}

unsigned long long v5_key_held_ms(const struct v5_key *k, unsigned long long now_ms)
{
    if (k->state != V5_KEY_HOLDING && k->state != V5_KEY_ARMED) {
        return 0;
    }
    return now_ms - k->down_ms;
}

unsigned long long v5_key_last_press_ms(const struct v5_key *k)
{
    return k->last_ms;
}

int v5_key_panel_text(const struct v5_key *k, unsigned long long now_ms,
                      unsigned long long ack_until_ms, unsigned long long refused_until_ms,
                      char *out, size_t outsz)
{
    const char *word = "idle";
    unsigned long long held;
    char hold[24];

    switch (k->state) {
    case V5_KEY_ARMED:
        word = "armed";
        break;
    case V5_KEY_IGNORED:
        word = "stuck";
        break;
    case V5_KEY_HOLDING:
        held = v5_key_held_ms(k, now_ms) / 1000;
        if (held > 99) {
            held = 99;
        }
        snprintf(hold, sizeof(hold), "hold:%llu", held);
        word = hold;
        break;
    case V5_KEY_IDLE:
    default:
        if (now_ms < refused_until_ms) {
            word = "refused";
        } else if (now_ms < ack_until_ms) {
            word = "ack";
        }
        break;
    }
    return snprintf(out, outsz, "%s", word);
}
