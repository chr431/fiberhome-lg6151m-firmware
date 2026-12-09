#include "hwmon_core.h"

int v5_hwmon_fan_ok(int have_pwm, int pwm, int have_rpm, int rpm, int min_rpm)
{
    if (have_pwm && pwm > 0) {
        if (!have_rpm) {
            return 0; /* commanded, but the tach is silent */
        }
        return rpm >= min_rpm ? 1 : 0;
    }
    if (have_pwm && pwm == 0) {
        return 1; /* commanded off: zero or no reading is agreement */
    }
    if (have_rpm) {
        return rpm >= min_rpm ? 1 : 0; /* no pwm fact: trust the tach alone */
    }
    return -1; /* nothing measurable */
}

long long v5_hwmon_max_temp(const long long *temps_milli, size_t n)
{
    long long best = -1;

    for (size_t i = 0; i < n; i++) {
        if (temps_milli[i] > best) {
            best = temps_milli[i];
        }
    }
    return best;
}

int v5_hwmon_temp_band(long long temp_milli, long long degraded_milli,
                       long long critical_milli)
{
    if (temp_milli >= critical_milli) {
        return 2;
    }
    if (temp_milli >= degraded_milli) {
        return 1;
    }
    return 0;
}
