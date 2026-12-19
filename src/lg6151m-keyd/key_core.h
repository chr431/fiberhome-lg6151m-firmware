/* key_core - the Reset key's gesture as pure functions (ADR-0043).
 *
 * One gesture is destructive: the key held for the whole threshold. Every
 * other shape of a press is harmless on purpose - a short press only
 * acknowledges itself - so the key can be tried without a consequence.
 *
 * The one rule that makes a jammed key safe: a key that is already down when
 * the reader starts is NOT a press. It is ignored until it has been seen up,
 * because nothing can tell a hand on the key from a pad wired to ground, and
 * the second one would otherwise reset the box on every boot. The daemon
 * owns the device file and the clock; the host tests hold this state machine.
 */
#ifndef LG_KEY_CORE_H
#define LG_KEY_CORE_H

#include <stddef.h>

/* Linux KEY_RESTART (0x198): the code the board DT gives the Reset key. */
#define LG_KEY_RESTART 0x198

struct lg_key_cfg {
    unsigned long long hold_ms;      /* held this long, the reset is asked for */
    unsigned long long min_press_ms; /* shorter is contact bounce, not a press */
};

enum lg_key_state {
    LG_KEY_IDLE = 0,   /* up, and nothing is being timed */
    LG_KEY_HOLDING,    /* down and being timed */
    LG_KEY_ARMED,      /* the threshold was reached; the reset has been asked for */
    LG_KEY_IGNORED     /* down when the reader started: nothing is timed */
};

/* What one step asks the caller to do; any number of them may be set. */
#define LG_KEY_FIRED 0x1    /* the hold reached its threshold - once per press */
#define LG_KEY_ACK 0x2      /* a real press ended before the threshold */
#define LG_KEY_RELEASED 0x4 /* the key was seen up, so an ignored key is trusted again */

struct lg_key {
    enum lg_key_state state;
    unsigned long long down_ms;  /* when the press being timed began */
    unsigned long long last_ms;  /* how long the last press that ended was held */
};

void lg_key_init(struct lg_key *k, int down_at_start);

/* One key event: value 1 is a press, 0 a release. The kernel's own repeat
 * (2) is not an event: the kernel repeats a held key, and a repeat would
 * otherwise restart the timing. */
int lg_key_event(struct lg_key *k, const struct lg_key_cfg *cfg, int value,
                 unsigned long long now_ms);

/* The clock. A hold reaches its threshold with no event to mark it, so the
 * reader calls this on every poll; it is what turns time into FIRED. */
int lg_key_poll(struct lg_key *k, const struct lg_key_cfg *cfg, unsigned long long now_ms);

int lg_key_is_down(const struct lg_key *k);
int lg_key_is_ignored(const struct lg_key *k);
/* How long the key has been held; 0 when it is not being timed. */
unsigned long long lg_key_held_ms(const struct lg_key *k, unsigned long long now_ms);
/* How long the last press that ended was held, bounce included. */
unsigned long long lg_key_last_press_ms(const struct lg_key *k);

/* The panel's word, the fact key.panel that lg6151m-led displays:
 *   idle                 nothing to show
 *   hold:<n>             held, n seconds so far: n channels light, one per
 *                        lg6151m-led pass (2 s), so a lamp may step through its colours
 *   armed                the threshold was reached: every lamp, until the reboot
 *   stuck                down when the reader started: ignored until released
 *   ack                  a short press, acknowledged
 *   refused              the reset was asked for and the reset daemon refused it
 * `until` is when a transient (ack, refused) stops being shown. */
int lg_key_panel_text(const struct lg_key *k, unsigned long long now_ms,
                      unsigned long long ack_until_ms, unsigned long long refused_until_ms,
                      char *out, size_t outsz);

#endif
