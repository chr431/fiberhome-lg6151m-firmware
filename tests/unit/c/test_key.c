/* Host unit tests for the Reset key's gesture (key_core, ADR-0043).
 *
 * Every case is a shape of a press and what it must cost: the one
 * destructive gesture (held through the threshold, and it fires exactly
 * once), the harmless ones (a short press, a bounce, the kernel's repeat of
 * a held key), and the rule that makes a jammed key safe - a key that is
 * down when the reader starts is nothing until it has been seen up. */
#include "key_core.h"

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

static struct lg_key_cfg cfg_of(unsigned long long hold_ms)
{
    struct lg_key_cfg c;

    c.hold_ms = hold_ms;
    c.min_press_ms = 50;
    return c;
}

static int panel_is(const struct lg_key *k, unsigned long long now_ms,
                    unsigned long long ack_until, unsigned long long refused_until,
                    const char *want)
{
    char panel[24];

    lg_key_panel_text(k, now_ms, ack_until, refused_until, panel, sizeof(panel));
    if (strcmp(panel, want) != 0) {
        fprintf(stderr, "  panel reads \"%s\", wanted \"%s\"\n", panel, want);
        return 0;
    }
    return 1;
}

int main(void)
{
    struct lg_key_cfg cfg = cfg_of(10000);
    struct lg_key k;
    unsigned long long t;

    /* --- up at the start: nothing timed, nothing shown ------------------- */
    lg_key_init(&k, 0);
    CHECK(!lg_key_is_down(&k));
    CHECK(!lg_key_is_ignored(&k));
    CHECK(k.state == LG_KEY_IDLE);
    CHECK(lg_key_poll(&k, &cfg, 0) == 0);
    CHECK(lg_key_event(&k, &cfg, 0, 10) == 0); /* a release with no press */
    CHECK(lg_key_event(&k, &cfg, 2, 20) == 0); /* the kernel's repeat of nothing */
    CHECK(lg_key_held_ms(&k, 100) == 0);
    CHECK(panel_is(&k, 100, 0, 0, "idle"));

    /* --- the gesture: held through the threshold, fired once -------------- */
    CHECK(lg_key_event(&k, &cfg, 1, 1000) == 0);
    CHECK(k.state == LG_KEY_HOLDING && lg_key_is_down(&k));
    CHECK(lg_key_held_ms(&k, 6000) == 5000);
    for (t = 1100; t < 11000; t += 100) {
        CHECK(lg_key_poll(&k, &cfg, t) == 0);
    }
    CHECK(lg_key_poll(&k, &cfg, 10999) == 0); /* one millisecond short */
    CHECK(lg_key_poll(&k, &cfg, 11000) == LG_KEY_FIRED); /* exactly ten seconds */
    CHECK(k.state == LG_KEY_ARMED && lg_key_is_down(&k));
    CHECK(lg_key_poll(&k, &cfg, 11001) == 0);
    CHECK(lg_key_poll(&k, &cfg, 3600000) == 0); /* and never again for this press */
    CHECK(panel_is(&k, 50000, 0, 0, "armed"));
    /* the kernel repeats a held key: a repeat is not a new press */
    CHECK(lg_key_event(&k, &cfg, 2, 50000) == 0);
    CHECK(k.state == LG_KEY_ARMED);
    CHECK(lg_key_event(&k, &cfg, 1, 50500) == 0); /* nor is a second press edge */
    CHECK(lg_key_held_ms(&k, 60500) == 59500); /* timed from the first edge */
    CHECK(lg_key_event(&k, &cfg, 0, 60600) == 0); /* the release after arming */
    CHECK(k.state == LG_KEY_IDLE && !lg_key_is_down(&k));
    CHECK(panel_is(&k, 60600, 0, 0, "idle"));

    /* --- a short press is acknowledged, and costs nothing else ------------ */
    lg_key_init(&k, 0);
    CHECK(lg_key_event(&k, &cfg, 1, 1000) == 0);
    CHECK(lg_key_poll(&k, &cfg, 9000) == 0);
    CHECK(panel_is(&k, 9000, 0, 0, "hold:8"));
    CHECK(lg_key_event(&k, &cfg, 0, 9000) == LG_KEY_ACK);
    CHECK(lg_key_last_press_ms(&k) == 8000);
    CHECK(k.state == LG_KEY_IDLE);
    CHECK(lg_key_poll(&k, &cfg, 500000) == 0); /* nothing fires after a release */
    CHECK(panel_is(&k, 9000, 11500, 0, "ack"));
    CHECK(panel_is(&k, 11499, 11500, 0, "ack"));
    CHECK(panel_is(&k, 11500, 11500, 0, "idle"));

    /* --- bounce is not a press -------------------------------------------- */
    lg_key_init(&k, 0);
    CHECK(lg_key_event(&k, &cfg, 1, 1000) == 0);
    CHECK(lg_key_event(&k, &cfg, 0, 1020) == 0); /* 20 ms */
    CHECK(lg_key_last_press_ms(&k) == 20);
    CHECK(lg_key_event(&k, &cfg, 1, 1035) == 0);
    CHECK(lg_key_event(&k, &cfg, 0, 1070) == 0); /* 35 ms */
    CHECK(k.state == LG_KEY_IDLE);
    /* ... and the real press right behind it is timed from its own edge */
    CHECK(lg_key_event(&k, &cfg, 1, 2000) == 0);
    CHECK(lg_key_held_ms(&k, 2500) == 500);
    CHECK(lg_key_event(&k, &cfg, 0, 2500) == LG_KEY_ACK);
    CHECK(lg_key_last_press_ms(&k) == 500);

    /* --- the bar counts seconds, from the press, not the clock ------------ */
    lg_key_init(&k, 0);
    CHECK(lg_key_event(&k, &cfg, 1, 0) == 0);
    CHECK(panel_is(&k, 999, 0, 0, "hold:0"));
    CHECK(panel_is(&k, 1000, 0, 0, "hold:1"));
    CHECK(panel_is(&k, 5999, 0, 0, "hold:5"));
    CHECK(panel_is(&k, 6000, 0, 0, "hold:6"));

    /* --- a key down at the start is ignored until it is seen up ----------- */
    lg_key_init(&k, 1);
    CHECK(lg_key_is_ignored(&k) && lg_key_is_down(&k));
    CHECK(lg_key_held_ms(&k, 100000) == 0); /* it is down and it is not held */
    CHECK(panel_is(&k, 5, 0, 0, "stuck"));
    for (t = 0; t <= 120000; t += 1000) {
        CHECK(lg_key_poll(&k, &cfg, t) == 0); /* two minutes: never fires */
    }
    CHECK(lg_key_event(&k, &cfg, 2, 5000) == 0);
    CHECK(lg_key_event(&k, &cfg, 1, 6000) == 0); /* a press edge changes nothing */
    CHECK(lg_key_is_ignored(&k));
    CHECK(lg_key_event(&k, &cfg, 0, 7000) == LG_KEY_RELEASED);
    CHECK(k.state == LG_KEY_IDLE && !lg_key_is_down(&k) && !lg_key_is_ignored(&k));
    CHECK(panel_is(&k, 7000, 0, 0, "idle"));
    /* ... and from there a real hold is a real hold */
    CHECK(lg_key_event(&k, &cfg, 1, 10000) == 0);
    CHECK(lg_key_poll(&k, &cfg, 19999) == 0);
    CHECK(lg_key_poll(&k, &cfg, 20000) == LG_KEY_FIRED);

    /* --- after a refused reset the reader starts the key clean ------------ */
    lg_key_init(&k, 0); /* what the daemon does on a refusal */
    CHECK(lg_key_event(&k, &cfg, 0, 100) == 0); /* the release that follows */
    CHECK(lg_key_event(&k, &cfg, 1, 200) == 0);
    CHECK(k.state == LG_KEY_HOLDING);
    CHECK(lg_key_event(&k, &cfg, 0, 300) == LG_KEY_ACK);
    /* refused outranks ack in the picture, and both end */
    CHECK(panel_is(&k, 100, 200, 300, "refused"));
    CHECK(panel_is(&k, 250, 200, 300, "refused"));
    CHECK(panel_is(&k, 250, 400, 0, "ack"));
    CHECK(panel_is(&k, 400, 400, 0, "idle"));

    printf("test_key: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
