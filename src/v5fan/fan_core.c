/* fan_core - see fan_core.h. */
#include "fan_core.h"

#include <string.h>

static const v5_fan_table ladder = {
    .pwm = {0, 60, 85, 105, 130, 140, 180, 230},
    .enter_milli = {0, 55000, 61000, 67000, 73000, 79000, 85000, 91000},
    .off_milli = 52000,
    .hyst_milli = 3000,
    .silent_offset_milli = 6000,
};

const v5_fan_table *v5_fan_table_default(void)
{
    return &ladder;
}

long long v5_fan_mode_offset(const char *mode, const v5_fan_table *t)
{
    if (mode != NULL && strcmp(mode, "silent") == 0) {
        return t->silent_offset_milli;
    }
    return 0;
}

int v5_fan_level(long long temp_milli, int cur_level, long long offset_milli,
                 const v5_fan_table *t)
{
    int next = 0;
    int i;

    if (temp_milli < 0) {
        return V5_FAN_TOP;
    }
    if (cur_level < 0) {
        cur_level = 0;
    } else if (cur_level > V5_FAN_TOP) {
        cur_level = V5_FAN_TOP;
    }
    for (i = V5_FAN_TOP; i >= 1; i--) {
        const long long enter = t->enter_milli[i] + offset_milli;

        if (temp_milli >= enter || (cur_level >= i && temp_milli >= enter - t->hyst_milli)) {
            next = i;
            break;
        }
    }
    if (temp_milli < t->off_milli + offset_milli) {
        next = 0;
    }
    return next;
}

int v5_fan_pwm(int level, const v5_fan_table *t)
{
    if (level <= 0) {
        return t->pwm[0];
    }
    if (level >= V5_FAN_TOP) {
        return t->pwm[V5_FAN_TOP];
    }
    return t->pwm[level];
}

int v5_fan_write_ok(int mismatches, int tolerance)
{
    return mismatches < tolerance ? 1 : 0;
}
