/* eth_heal - bounded runtime carrier self-heal state machine for eth0.
 *
 * Measured on the board (hardware-driver-gaps row 18, 2026-11-25): an unclean
 * reset or PHY wedge can leave eth0 administratively UP with NO-CARRIER until
 * one link down/up renegotiates the RTL8211F PHY. S35lan handles the boot-time
 * case; v5netd runs this state machine at runtime every 5 s so a mid-run
 * carrier drop recovers without a serial console.
 *
 * Guards:
 *   - An unplugged port (never seen with carrier=1) is never flapped.
 *   - A brief autoneg dip (< 2 consecutive polls = 10 s) is ignored.
 *   - One drop triggers at most one reset until carrier rises again.
 *   - Hard rate limit: at most 1 reset per 60 s and 3 per 3600 s.
 *
 * Pure logic, no sockets, no sysfs I/O - host-tested in p3net_selftest.c.
 * Original code, MIT.
 */
#ifndef V5_ETH_HEAL_H
#define V5_ETH_HEAL_H

#include <stddef.h>

#define ETH_HEAL_POLL_MS        5000ULL
#define ETH_HEAL_DWELL_POLLS    2
#define ETH_HEAL_COOLDOWN_MS    60000ULL
#define ETH_HEAL_WINDOW_MS      3600000ULL
#define ETH_HEAL_MAX_PER_WINDOW 3

enum eth_heal_action {
    ETH_HEAL_NONE = 0,
    ETH_HEAL_RESET = 1,
    ETH_HEAL_RATE_LIMITED = 2,
};

struct eth_heal_state {
    int ever_up;
    int healed_this_drop;
    int down_streak;
    int have_last_heal;
    unsigned long long total_heals;
    unsigned long long rate_limited;
    unsigned long long last_heal_ms;
    unsigned long long history_ms[ETH_HEAL_MAX_PER_WINDOW];
    size_t nhistory;
};

void eth_heal_init(struct eth_heal_state *st);
enum eth_heal_action eth_heal_step(struct eth_heal_state *st, unsigned long long now_ms,
                                   int admin_up, int carrier);

#endif /* V5_ETH_HEAL_H */
