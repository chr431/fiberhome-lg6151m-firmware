/* eth_heal - bounded runtime carrier self-heal state machine for eth0. */
#include "eth_heal.h"

#include <string.h>

void eth_heal_init(struct eth_heal_state *st)
{
    if (st == NULL) {
        return;
    }
    memset(st, 0, sizeof(*st));
}

static void prune_history(struct eth_heal_state *st, unsigned long long now_ms)
{
    size_t dst = 0;

    for (size_t i = 0; i < st->nhistory; i++) {
        if (now_ms >= st->history_ms[i] &&
            (now_ms - st->history_ms[i]) < ETH_HEAL_WINDOW_MS) {
            st->history_ms[dst++] = st->history_ms[i];
        }
    }
    st->nhistory = dst;
}

enum eth_heal_action eth_heal_step(struct eth_heal_state *st, unsigned long long now_ms,
                                   int admin_up, int carrier)
{
    if (st == NULL) {
        return ETH_HEAL_NONE;
    }
    if (!admin_up) {
        st->down_streak = 0;
        return ETH_HEAL_NONE;
    }
    if (carrier > 0) {
        st->ever_up = 1;
        st->healed_this_drop = 0;
        st->down_streak = 0;
        return ETH_HEAL_NONE;
    }
    /* Carrier is 0 while administratively UP. */
    if (!st->ever_up || st->healed_this_drop) {
        return ETH_HEAL_NONE;
    }
    st->down_streak++;
    if (st->down_streak < ETH_HEAL_DWELL_POLLS) {
        return ETH_HEAL_NONE;
    }
    /* Dwell met: enforce 1/60 s cooldown and 3/3600 s sliding window. */
    prune_history(st, now_ms);
    if (st->have_last_heal && now_ms >= st->last_heal_ms &&
        (now_ms - st->last_heal_ms) < ETH_HEAL_COOLDOWN_MS) {
        st->healed_this_drop = 1;
        st->down_streak = 0;
        st->rate_limited++;
        return ETH_HEAL_RATE_LIMITED;
    }
    if (st->nhistory >= ETH_HEAL_MAX_PER_WINDOW) {
        st->healed_this_drop = 1;
        st->down_streak = 0;
        st->rate_limited++;
        return ETH_HEAL_RATE_LIMITED;
    }
    st->history_ms[st->nhistory++] = now_ms;
    st->last_heal_ms = now_ms;
    st->have_last_heal = 1;
    st->healed_this_drop = 1;
    st->down_streak = 0;
    st->total_heals++;
    return ETH_HEAL_RESET;
}
