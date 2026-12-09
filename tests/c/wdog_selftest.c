/* wdog_selftest - host unit tests for wdog_core (multi-signal hardware wdt). */
#include "wdog_core.h"

#include <stdio.h>

static int checks;
static int failures;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

int main(void)
{
    struct wdog_state st;
    struct wdog_signals ok = { 1, 1, 1 };
    struct wdog_signals no_ssh = { 1, 1, 0 };
    struct wdog_signals no_netd = { 1, 0, 1 };
    const char *why = NULL;
    int clear_panic = 0;

    wdog_state_init(&st);

    /* 1. During 120 s boot grace window, always feed even if signals are down. */
    for (unsigned long long u = 10; u < WDOG_GRACE_SEC; u += 10) {
        CHECK(wdog_eval(&st, u, &no_ssh, &clear_panic) == WDOG_FEED);
        CHECK(clear_panic == 0);
    }

    /* 2. After grace window: 1 or 2 failed intervals still feed; 3rd withholds. */
    CHECK(wdog_eval(&st, 130, &no_ssh, &clear_panic) == WDOG_FEED);
    CHECK(wdog_eval(&st, 140, &no_ssh, &clear_panic) == WDOG_FEED);
    CHECK(wdog_eval(&st, 150, &no_ssh, &clear_panic) == WDOG_WITHHOLD);

    /* 3. Recovery resets fail_streak and resumes feeding. */
    CHECK(wdog_eval(&st, 160, &ok, &clear_panic) == WDOG_FEED);
    CHECK(st.fail_streak == 0);
    CHECK(wdog_eval(&st, 170, &no_netd, &clear_panic) == WDOG_FEED);

    /* 4. Panic-streak clears exactly once when uptime >= 600 s and healthy. */
    CHECK(wdog_eval(&st, 599, &ok, &clear_panic) == WDOG_FEED);
    CHECK(clear_panic == 0);
    CHECK(wdog_eval(&st, 600, &ok, &clear_panic) == WDOG_FEED);
    CHECK(clear_panic == 1);
    CHECK(wdog_eval(&st, 610, &ok, &clear_panic) == WDOG_FEED);
    CHECK(clear_panic == 0);

    /* 5. The boot stage feeds rcS to the last second of its budget, then
     *    releases the dog - and names why only then. */
    why = "stale";
    CHECK(wdog_boot_eval(0, WDOG_BOOT_BUDGET_SEC, &why) == WDOG_BOOT_FEED);
    CHECK(why == NULL);
    CHECK(wdog_boot_eval(WDOG_BOOT_BUDGET_SEC - 1, WDOG_BOOT_BUDGET_SEC, &why) == WDOG_BOOT_FEED);
    CHECK(why == NULL);
    CHECK(wdog_boot_eval(WDOG_BOOT_BUDGET_SEC, WDOG_BOOT_BUDGET_SEC, &why) == WDOG_BOOT_RELEASE);
    CHECK(why != NULL);
    CHECK(wdog_boot_eval(WDOG_BOOT_BUDGET_SEC + 600, WDOG_BOOT_BUDGET_SEC, &why) == WDOG_BOOT_RELEASE);
    CHECK(wdog_boot_eval(0, 1, &why) == WDOG_BOOT_FEED);
    CHECK(wdog_boot_eval(1, 1, &why) == WDOG_BOOT_RELEASE);

    printf("wdog_selftest: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
