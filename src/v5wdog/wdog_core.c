/* wdog_core - pure multi-signal liveness & panic-streak decision logic. */
#include "wdog_core.h"

#include <stddef.h>
#include <string.h>

void wdog_state_init(struct wdog_state *st)
{
    if (st != NULL) {
        memset(st, 0, sizeof(*st));
    }
}

enum wdog_boot wdog_boot_eval(unsigned long long elapsed_sec, unsigned long long budget_sec,
                              const char **reason)
{
    if (reason != NULL) {
        *reason = NULL;
    }
    if (elapsed_sec >= budget_sec) {
        if (reason != NULL) {
            *reason = "rcS budget spent";
        }
        return WDOG_BOOT_RELEASE;
    }
    return WDOG_BOOT_FEED;
}

enum wdog_decision wdog_eval(struct wdog_state *st, unsigned long long uptime_sec,
                             const struct wdog_signals *sig, int *clear_panic_streak)
{
    int all_ok;

    if (clear_panic_streak != NULL) {
        *clear_panic_streak = 0;
    }
    if (st == NULL || sig == NULL) {
        return WDOG_FEED;
    }
    all_ok = (sig->super_ok != 0 && sig->netd_ok != 0 && sig->ssh_ok != 0);

    if (all_ok && !st->panic_cleared && uptime_sec >= WDOG_STABLE_SEC) {
        st->panic_cleared = 1;
        if (clear_panic_streak != NULL) {
            *clear_panic_streak = 1;
        }
    }

    /* During the initial boot grace period, always keep feeding the hardware
     * watchdog so slow cold-boot services never trigger a premature reset. */
    if (uptime_sec < WDOG_GRACE_SEC) {
        st->fail_streak = 0;
        return WDOG_FEED;
    }

    if (all_ok) {
        st->fail_streak = 0;
        return WDOG_FEED;
    }

    st->fail_streak++;
    if (st->fail_streak >= WDOG_FAIL_THRESHOLD) {
        return WDOG_WITHHOLD;
    }
    return WDOG_FEED;
}
