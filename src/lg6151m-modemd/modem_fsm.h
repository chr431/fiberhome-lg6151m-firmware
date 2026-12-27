/* lg6151m-modemd modem state machine (pure, no I/O).
 *
 * Original code, MIT. Kept separate from the daemon so host unit tests can
 * drive every transition without a modem.
 *
 * States and the evidence behind them:
 *   IDLE        modem not booted or not ready (md1 state absent, 0..3)
 *   READY       md1 state 4 and a ttyCMIPC port is open (the vendor library's
 *               own readiness gate: /sys/kernel/ccci/boot starts with "md1:4")
 *   REGISTERED  network registration reported by the AT channel layer
 *   DATA        a ccmni interface carries an address (data call up)
 *   FAULT       md1 state 5 = exception state seen on the device; not a
 *               transient condition and must not be reported as ready
 */
#ifndef MODEM_FSM_H
#define MODEM_FSM_H

#ifdef __cplusplus
extern "C" {
#endif

#define MODEM_MD1_READY     4
#define MODEM_MD1_EXCEPTION 5

enum modem_state {
    MODEM_IDLE = 0,
    MODEM_READY = 1,
    MODEM_REGISTERED = 2,
    MODEM_DATA = 3,
    MODEM_FAULT = 4
};

enum modem_reg {
    MODEM_REG_UNKNOWN = -1,
    MODEM_REG_NONE = 0,
    MODEM_REG_HOME = 1,
    MODEM_REG_SEARCHING = 2,
    MODEM_REG_DENIED = 3,
    MODEM_REG_ROAMING = 5
};

struct modem_inputs {
    int boot_readable;   /* /sys/kernel/ccci/boot could be read */
    int md1_state;       /* -1 when unknown */
    int port_open;       /* a ttyCMIPC port is held by lg6151m-modemd */
    int reg_status;      /* enum modem_reg */
    int data_if_up;      /* ccmni has an IPv4/IPv6 address */
};

/* Map an md1 numeric state to a short stable name ("ready", "exception", ...). */
const char *modem_md1_name(int md1_state);

/* Stable lower-case state name used for platform state keys and logs. */
const char *modem_state_name(enum modem_state st);

/* Stable name for a registration status. */
const char *modem_reg_name(int reg_status);

/* Next state for the given inputs. Pure function. */
enum modem_state modem_fsm_next(enum modem_state cur, const struct modem_inputs *in);

/* 1 when the state allows a data call attempt. */
int modem_state_allows_data(enum modem_state st);

/* The supervised redial (ADR-0018 rule 6: the health plane never dials -
 * this is the modem chain's resident member reacting to its own facts).
 * Three triggers, all bounded by one attempt budget:
 *   REG_RETURN - a registration that was real was lost and is back while the
 *                bearer is NOT up (a CFUN cycle): the data call died with it;
 *   SIM_RETURN - an absent/locked SIM became ready again (a card pull and
 *                reinsert): the old bearer address is stale, so the chain
 *                must re-dial even while that address is still on the netdev;
 *   NO_BEARER  - registered but the bearer netdev never got an address (a
 *                boot with no SIM, the card inserted later).
 * Every decision is rate-bounded so a dead radio cannot become a dial
 * storm: attempts inside a rolling window, a settle time before either
 * trigger fires, and a busy window while the chain runs. */
enum lg_redial_trigger {
    LG_RT_NONE = 0,
    LG_RT_REG_RETURN,
    LG_RT_SIM_RETURN,
    LG_RT_NO_BEARER,
    LG_RT_FLIGHT_RECOVERY
};

enum lg_redial_decision {
    LG_REDIAL_NONE = 0, /* nothing to ask for */
    LG_REDIAL_WAIT,     /* a dial is in flight or a settle has not elapsed */
    LG_REDIAL_DIAL      /* run the bring-up chain now */
};

struct lg_redial_budget {
    int reg_was_real;               /* registration has been real since start */
    int reg_lost;                   /* a real registration was lost since the last dial */
    unsigned long long reg_since_ms;
    unsigned long long no_bearer_since_ms; /* 0 = bearer present or not yet seen */
    int sim_was_absent;             /* a positively absent/locked SIM was seen */
    unsigned long long sim_ready_since_ms;
    unsigned long long flight_since_ms; /* 0 = not in unintended CFUN=0 */
    unsigned attempts;              /* dials started inside the window */
    unsigned long long window_start_ms;
    unsigned long long busy_until_ms;
};

/* Pure decision for recovering from an unintended CFUN=0 state (e.g. after an
 * MD1 reset without explicit flight-mode flag). Shares the attempt budget and
 * busy window with lg_redial_want(). */
enum lg_redial_decision lg_flight_recovery_want(struct lg_redial_budget *b,
                                                unsigned long long now_ms, int cfun,
                                                int flight_allowed, unsigned max_attempts,
                                                unsigned long long window_ms,
                                                unsigned long long flight_settle_ms,
                                                unsigned long long busy_ms);

/* Pure decision. Mutates *b: tracks registration and bearer history, rolls
 * the window, and on DIAL consumes one attempt and sets the busy window.
 * The caller runs the chain when this returns DIAL - and only then. */
enum lg_redial_decision lg_redial_want(struct lg_redial_budget *b,
                                       unsigned long long now_ms, int registered,
                                       int sim_ready, int bearer_up, unsigned max_attempts,
                                       unsigned long long window_ms,
                                       unsigned long long reg_settle_ms,
                                       unsigned long long no_bearer_settle_ms,
                                       unsigned long long busy_ms,
                                       enum lg_redial_trigger *why);

const char *lg_redial_trigger_name(enum lg_redial_trigger why);

#ifdef __cplusplus
}
#endif

#endif /* MODEM_FSM_H */
