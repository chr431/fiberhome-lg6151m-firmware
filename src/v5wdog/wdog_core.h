/* wdog_core - pure multi-signal liveness & panic-streak decision logic.
 *
 * No sockets, no /dev/watchdog ioctls - host-tested in wdog_selftest.c.
 * Original code, MIT.
 */
#ifndef V5_WDOG_CORE_H
#define V5_WDOG_CORE_H

#define WDOG_GRACE_SEC        120ULL  /* boot grace before withholding kicks */
#define WDOG_FAIL_THRESHOLD   3       /* 3 consecutive failed intervals -> withhold */
#define WDOG_STABLE_SEC       600ULL  /* clear panic-streak after 10 min uptime */

/* What rcS may take before the boot stage lets the dog go (ADR-0050: 180 s). */
#define WDOG_BOOT_BUDGET_SEC  180ULL
/* The boot stage's kick period: a boot is busy, so it keeps more margin. */
#define WDOG_BOOT_INTERVAL_SEC 5

enum wdog_boot {
    WDOG_BOOT_FEED = 0,     /* rcS is inside its budget: kick */
    WDOG_BOOT_RELEASE = 1,  /* the budget is spent: close without the magic 'V' */
};

/* The boot stage's decision for one kick: feed, or release the dog.
 * *reason names a release for the log, and is NULL while feeding. */
enum wdog_boot wdog_boot_eval(unsigned long long elapsed_sec, unsigned long long budget_sec,
                              const char **reason);

struct wdog_signals {
    int super_ok;   /* v5super control socket reachable */
    int netd_ok;    /* v5netd status socket reachable */
    int ssh_ok;     /* the SSH listener reachable, on the port S40ssh serves */
};

enum wdog_decision {
    WDOG_FEED = 0,       /* kick /dev/watchdog */
    WDOG_WITHHOLD = 1,   /* stop kicking; let hardware TOPRGU reset SoC */
};

struct wdog_state {
    int fail_streak;
    int panic_cleared;
};

void wdog_state_init(struct wdog_state *st);

/* Evaluate one watchdog interval. Returns WDOG_FEED or WDOG_WITHHOLD.
 * Sets *clear_panic_streak = 1 once when uptime_sec >= WDOG_STABLE_SEC. */
enum wdog_decision wdog_eval(struct wdog_state *st, unsigned long long uptime_sec,
                             const struct wdog_signals *sig, int *clear_panic_streak);

#endif /* V5_WDOG_CORE_H */
