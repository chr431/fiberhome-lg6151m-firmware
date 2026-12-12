/* hwmon_core - fan and thermal judgement as pure functions.
 *
 * The kernel half is live (thirteen thermal zones, two pwm-fan nodes); these
 * functions decide what "healthy" means above it, so the host tests can hold
 * the policy without hardware. The thresholds they name are owned by
 * docs/archive/reference/health-plane.md. Driving the fan is lg6151m-fan's (fan_core).
 */
#ifndef HWMON_CORE_H
#define HWMON_CORE_H

#include <stddef.h>

/* The fan is honest when its tachometer agrees with its command: a fan told
 * to spin that reports nothing is a fault; a fan told to stop is allowed to
 * read zero (or nothing at all - this board's second fan has no tach, which
 * is why the daemon publishes the first fan only). min_rpm is the floor a
 * driven fan must report. Returns 1 ok, 0 fault, -1 nothing measurable
 * (no pwm and no rpm fact: unknown, not ok). */
int lg_hwmon_fan_ok(int have_pwm, int pwm, int have_rpm, int rpm, int min_rpm);

/* Highest of the zone readings, in millidegrees. n == 0 returns -1 so the
 * caller publishes no fact rather than a fake zero. */
long long lg_hwmon_max_temp(const long long *temps_milli, size_t n);

/* Thermal band for the health plane: 0 = ok, 1 = above the degraded
 * threshold, 2 = above the critical threshold. Inputs are millidegrees. */
int lg_hwmon_temp_band(long long temp_milli, long long degraded_milli,
                       long long critical_milli);

#endif
