/* Host test for fan_core: the ladder, with no fan.
 *
 * Levels 1 to 5 are the vendor's thresholds, recovered and run by V4
 * (fan_mgr v1.7); the two above were measured on the V5 kernel (2026-12-03).
 * What is held here is the shape of the decision - when a level is entered
 * and left, what no reading means, what silent moves - so the device only
 * has to be trusted with the duty and the tach.
 */
#include "fan_core.h"

#include <stdio.h>
#include <string.h>

static int checks, failures;

#define CHECK(cond, ...) do {                       \
        checks++;                                   \
        if (!(cond)) {                              \
            failures++;                             \
            printf("FAIL line %d: ", __LINE__);     \
            printf(__VA_ARGS__);                    \
            printf("\n");                           \
        }                                           \
    } while (0)

int main(void)
{
    const v5_fan_table *t = v5_fan_table_default();
    const long long silent = t->silent_offset_milli;

    /* The ladder's entries, from off: each threshold is met exactly. */
    CHECK(v5_fan_level(45000, 0, 0, t) == 0, "45 C from off is off");
    CHECK(v5_fan_level(51999, 0, 0, t) == 0, "below 52 C is off");
    CHECK(v5_fan_level(52000, 0, 0, t) == 0, "52 C is still off: level 1 waits for 55");
    CHECK(v5_fan_level(54999, 0, 0, t) == 0, "54.999 C from off is off");
    CHECK(v5_fan_level(55000, 0, 0, t) == 1, "55 C is level 1");
    CHECK(v5_fan_level(61000, 1, 0, t) == 2, "61 C is level 2");
    CHECK(v5_fan_level(67000, 2, 0, t) == 3, "67 C is level 3");
    CHECK(v5_fan_level(73000, 3, 0, t) == 4, "73 C is level 4");
    CHECK(v5_fan_level(79000, 4, 0, t) == 5, "79 C is level 5");
    CHECK(v5_fan_level(85000, 5, 0, t) == 6, "85 C is level 6");
    CHECK(v5_fan_level(91000, 6, 0, t) == 7, "91 C is level 7");
    CHECK(v5_fan_level(115000, 7, 0, t) == 7, "the top level is the top");

    /* Hysteresis: a level holds until 3 C below its entry, then the highest
     * level whose band still holds is chosen - off included. */
    CHECK(v5_fan_level(64000, 3, 0, t) == 3, "level 3 holds at 64 C");
    CHECK(v5_fan_level(63999, 3, 0, t) == 2, "level 3 is left below 64 C");
    CHECK(v5_fan_level(75500, 5, 0, t) == 4, "level 5 is left below 76 C");
    CHECK(v5_fan_level(87999, 7, 0, t) == 6, "level 7 is left below 88 C");
    CHECK(v5_fan_level(88000, 7, 0, t) == 7, "level 7 holds at 88 C");
    CHECK(v5_fan_level(81999, 6, 0, t) == 5, "level 6 is left below 82 C");
    CHECK(v5_fan_level(45000, 7, 0, t) == 0, "a cold top level goes off in one pass");
    /* A level is never entered early by hysteresis: it only holds one. */
    CHECK(v5_fan_level(75999, 4, 0, t) == 4, "level 4 does not rise before 79 C");
    CHECK(v5_fan_level(84999, 5, 0, t) == 5, "level 5 does not rise before 85 C");

    /* No reading is the top level, whatever the fan was doing. */
    CHECK(v5_fan_level(-1, 0, 0, t) == V5_FAN_TOP, "no reading from off is the top");
    CHECK(v5_fan_level(-1, 3, silent, t) == V5_FAN_TOP, "no reading in silent is the top");

    /* Silent raises every threshold by its offset, the off point included. */
    CHECK(v5_fan_level(57000, 0, silent, t) == 0, "silent is still off at 57 C");
    CHECK(v5_fan_level(55000, 0, 0, t) == 1, "performance runs at 55 C");
    CHECK(v5_fan_level(60000, 0, silent, t) == 0, "silent waits for 61 C: off until then");
    CHECK(v5_fan_level(61000, 0, 0, t) == 2, "performance level 2 at 61 C");
    CHECK(v5_fan_level(61000, 0, silent, t) == 1, "silent still level 1 at 61 C");
    CHECK(v5_fan_level(85000, 0, silent, t) == 5, "silent is still level 5 at 85 C: 6 waits for 91");
    CHECK(v5_fan_level(79000, 0, silent, t) == 4, "silent level 4 at 79 C");
    CHECK(v5_fan_level(91000, 0, silent, t) == 6, "silent level 6 at 91 C");
    CHECK(v5_fan_level(97000, 0, silent, t) == 7, "silent top level at 97 C");

    /* A level out of range is read as the nearest one, never as garbage. */
    CHECK(v5_fan_level(50000, 9, 0, t) == 0, "an absurd current level is the top, then off");
    CHECK(v5_fan_level(50000, -3, 0, t) == 0, "a negative current level is off");

    /* The duty table: off is 0, the top is 230, nothing reaches the duty
     * where the tachometer stops reading. */
    CHECK(v5_fan_pwm(0, t) == 0, "off is duty 0");
    CHECK(v5_fan_pwm(1, t) == 60 && v5_fan_pwm(2, t) == 85 && v5_fan_pwm(3, t) == 105,
          "levels 1 to 3 are the vendor's duties");
    CHECK(v5_fan_pwm(4, t) == 130 && v5_fan_pwm(5, t) == 140, "levels 4 and 5");
    CHECK(v5_fan_pwm(6, t) == 180 && v5_fan_pwm(7, t) == 230, "levels 6 and 7 are the measured ones");
    CHECK(v5_fan_pwm(9, t) == 230, "above the top is the top");
    CHECK(v5_fan_pwm(-1, t) == 0, "below off is off");
    for (int i = 0; i <= V5_FAN_TOP; i++) {
        CHECK(t->pwm[i] >= 0 && t->pwm[i] < 254, "duty %d stays where the tach reads", t->pwm[i]);
        if (i > 0) {
            CHECK(t->pwm[i] > t->pwm[i - 1], "a higher level is never slower");
            CHECK(t->enter_milli[i] > t->enter_milli[i - 1], "a higher level is entered later");
        }
    }
    CHECK(t->enter_milli[1] > t->off_milli, "the fan is off below the first level's entry");
    CHECK(V5_FAN_STANDARD >= t->pwm[2] && V5_FAN_STANDARD <= t->pwm[3],
          "the boot speed is a middle speed: a stopped daemon is neither off nor flat out");

    /* The mode word: only "silent" is silent. */
    CHECK(v5_fan_mode_offset("silent", t) == silent, "silent is the offset");
    CHECK(v5_fan_mode_offset("performance", t) == 0, "performance is no offset");
    CHECK(v5_fan_mode_offset("turbo", t) == 0, "an unknown word is the default");
    CHECK(v5_fan_mode_offset("", t) == 0 && v5_fan_mode_offset(NULL, t) == 0,
          "no word is the default");

    /* The read-back rule: a change in flight is not a fault, a duty that
     * will not take is. */
    CHECK(v5_fan_write_ok(0, 3) == 1 && v5_fan_write_ok(2, 3) == 1, "two passes disagree: ok");
    CHECK(v5_fan_write_ok(3, 3) == 0 && v5_fan_write_ok(9, 3) == 0, "three in a row: a fault");

    printf("test_fan: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
