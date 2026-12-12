/* fan_core - the fan ladder as pure functions.
 *
 * The board's fan has no kernel curve: the device tree keeps pwm-fan out of
 * the thermal governor's maps (the vendor drove it from a userspace
 * controller that V5 does not carry), so the kernel boots the fan at one
 * fixed speed and nobody changes it. lg6151m-fan applies this ladder instead.
 * Levels 1 to 5 are the vendor's table, which V4 ran for its whole life
 * (55 ... 79 C, duties 60 ... 140). The two above were measured on the V5
 * kernel on 2026-12-03 and added because nothing else slows this SoC before
 * its 115 C shutdown: 180 at 85 C and 230 at 91 C, the highest duty at which
 * the tachometer still reads (254: 0 rpm within three seconds; whether the
 * rotor stops or the tach goes blind was not measured). One place holds them,
 * so a new measurement is a one-line change: docs/archive/reference/health-plane.md
 * owns the thresholds and the measured table.
 */
#ifndef FAN_CORE_H
#define FAN_CORE_H

#define LG_FAN_TOP 7        /* the highest level: also where no reading goes */
#define LG_FAN_STANDARD 100 /* the kernel's boot speed, restored on a clean stop */

typedef struct {
    int pwm[LG_FAN_TOP + 1];               /* by level; [0] is off */
    long long enter_milli[LG_FAN_TOP + 1]; /* the temperature a level is entered at */
    long long off_milli;                   /* below this the fan is off */
    long long hyst_milli;                  /* a level is left this far below its entry */
    long long silent_offset_milli;         /* silent raises every threshold */
} lg_fan_table;

const lg_fan_table *lg_fan_table_default(void);

/* The offset a mode name means: the silent offset for "silent", 0 for
 * anything else, so an unknown or unreadable mode is the default mode. */
long long lg_fan_mode_offset(const char *mode, const lg_fan_table *t);

/* The level the fan should run at. temp_milli < 0 means no reading, and no
 * reading goes to the top level: a cooling part must not stall silently. A
 * level holds until the temperature falls hysteresis below its entry; then
 * the highest level whose band still holds is chosen, off included. A rise
 * enters the level whose threshold is met. Below the off threshold (offset
 * included) the fan is off. */
int lg_fan_level(long long temp_milli, int cur_level, long long offset_milli,
                 const lg_fan_table *t);

/* The duty a level commands; 0 for off, the top level's for anything above. */
int lg_fan_pwm(int level, const lg_fan_table *t);

/* Whether the fan took its command: a read-back that disagrees for
 * tolerance passes in a row is a fault (a change in flight is not). */
int lg_fan_write_ok(int mismatches, int tolerance);

#endif
