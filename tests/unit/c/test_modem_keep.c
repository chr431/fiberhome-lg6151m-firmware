/* Host unit tests for the supervised redial decision (lg_redial_want).
 *
 * The decision is the whole policy: which observation makes the modem
 * chain re-run its bring-up, how often it may try, and when it must stand
 * down. Every case below is a measured scenario from the device (the
 * 2026-11-16 drill and the SIM session that followed).
 */
#include "modem_fsm.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

#define CHECK(cond) do { \
        checks++; \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

/* the shipping knobs, mirrored from lg6151m-modemd.c's keep integration */
#define MAX_ATT 6u
#define WINDOW_MS 3600000ULL
#define REG_SETTLE 8000ULL
#define NOBEARER_SETTLE 60000ULL
#define BUSY_MS 150000ULL

static enum lg_redial_decision step(struct lg_redial_budget *b, unsigned long long now,
                                    int registered, int sim_ready, int bearer_up,
                                    enum lg_redial_trigger *why)
{
    return lg_redial_want(b, now, registered, sim_ready, bearer_up, MAX_ATT, WINDOW_MS,
                          REG_SETTLE, NOBEARER_SETTLE, BUSY_MS, why);
}

int main(void)
{
    struct lg_redial_budget b;
    enum lg_redial_trigger why;

    /* A quiet, healthy pass asks for nothing. */
    memset(&b, 0, sizeof b);
    CHECK(step(&b, 1000, 1, 1, 1, &why) == LG_REDIAL_NONE);
    CHECK(why == LG_RT_NONE);

    /* A registration flap with the card in and a LIVE bearer is not a reason
     * to dial: a second 0x0201 deactivates the working call and the modem
     * does not hand out a second netdev in the same attach (2026-11-23). */
    CHECK(step(&b, 2000, 0, 1, 1, &why) == LG_REDIAL_NONE);
    CHECK(b.reg_lost == 1);
    CHECK(step(&b, 30000, 1, 1, 1, &why) == LG_REDIAL_NONE);
    CHECK(step(&b, 40000, 1, 1, 1, &why) == LG_REDIAL_NONE);

    /* The SIM pull: the card is positively absent, and the old netdev keeps
     * its address. While it is out, nothing is asked. */
    memset(&b, 0, sizeof b);
    CHECK(step(&b, 1000, 1, 1, 1, &why) == LG_REDIAL_NONE);
    CHECK(step(&b, 2000, 0, 0, 1, &why) == LG_REDIAL_NONE);
    CHECK(b.reg_lost == 1);
    CHECK(b.sim_was_absent == 1);

    /* The card back: registration returns, and SIM_RETURN redials after the
     * settle even though the stale address still says bearer_up. */
    CHECK(step(&b, 40000, 1, 1, 1, &why) == LG_REDIAL_NONE);
    CHECK(b.reg_since_ms == 40000);
    CHECK(b.sim_ready_since_ms == 40000);
    /* 8 s settle not yet reached at +7 s */
    CHECK(step(&b, 47000, 1, 1, 1, &why) == LG_REDIAL_NONE);
    /* reached at +9 s: dial, and only then */
    CHECK(step(&b, 49000, 1, 1, 1, &why) == LG_REDIAL_DIAL);
    CHECK(why == LG_RT_SIM_RETURN);
    CHECK(b.attempts == 1);
    CHECK(b.reg_lost == 0);
    CHECK(b.sim_was_absent == 0);
    CHECK(b.busy_until_ms == 49000 + BUSY_MS);

    /* While the chain runs (busy), the decision is WAIT even if everything
     * looks dial-able again. */
    CHECK(step(&b, 50000, 1, 1, 0, &why) == LG_REDIAL_WAIT);

    /* A dial that failed leaves no bearer: the no-bearer trigger re-fires
     * only after its own settle, and only while attempts remain. */
    CHECK(step(&b, 49000 + BUSY_MS + 1, 1, 1, 0, &why) == LG_REDIAL_NONE); /* settle starts */
    CHECK(step(&b, 49000 + BUSY_MS + NOBEARER_SETTLE - 1, 1, 1, 0, &why) == LG_REDIAL_NONE);
    CHECK(step(&b, 49000 + BUSY_MS + NOBEARER_SETTLE + 1, 1, 1, 0, &why) == LG_REDIAL_DIAL);
    CHECK(why == LG_RT_NO_BEARER);
    CHECK(b.attempts == 2);

    /* A boot with no SIM that gets the card later: the first registration is
     * not a loss returning, but SIM_RETURN still re-dials after its settle. */
    memset(&b, 0, sizeof b);
    CHECK(step(&b, 1000, 0, 0, 0, &why) == LG_REDIAL_NONE);
    CHECK(b.reg_lost == 0); /* never real, so the loss arms nothing */
    CHECK(b.sim_was_absent == 1);
    CHECK(step(&b, 2000, 1, 1, 0, &why) == LG_REDIAL_NONE); /* settle starts */
    CHECK(step(&b, 2000 + REG_SETTLE + 1, 1, 1, 0, &why) == LG_REDIAL_DIAL);
    CHECK(why == LG_RT_SIM_RETURN);

    /* The budget is finite: with attempts spent, a dead radio asks for
     * nothing more inside the window. When the window rolls the budget
     * re-arms, and a bearer that is still missing dials again - the settle
     * was already served while the budget stood spent. */
    memset(&b, 0, sizeof b);
    b.attempts = MAX_ATT;
    b.window_start_ms = 1000;
    CHECK(step(&b, 2000, 1, 1, 0, &why) == LG_REDIAL_NONE);
    CHECK(step(&b, 1000 + WINDOW_MS + 1, 1, 1, 0, &why) == LG_REDIAL_DIAL);
    CHECK(why == LG_RT_NO_BEARER);
    CHECK(b.attempts == 1);

    /* A bearer that comes up on its own (the dial succeeded) quiets the
     * no-bearer trigger. */
    memset(&b, 0, sizeof b);
    CHECK(step(&b, 1000, 1, 1, 0, &why) == LG_REDIAL_NONE);
    CHECK(step(&b, 2000, 1, 1, 1, &why) == LG_REDIAL_NONE);
    CHECK(b.no_bearer_since_ms == 0);

    /* Unknown SIM state is not an absence claim: a transient unreadable
     * CPIN must not arm a re-dial. */
    memset(&b, 0, sizeof b);
    CHECK(step(&b, 1000, 1, -1, 1, &why) == LG_REDIAL_NONE);
    CHECK(b.sim_was_absent == 0);

    printf("test_modem_keep: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
