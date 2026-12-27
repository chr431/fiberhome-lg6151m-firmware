/* lg6151m-modemd modem state machine. Original code, MIT. */
#include "modem_fsm.h"

#include <stddef.h>

const char *modem_md1_name(int md1_state)
{
    switch (md1_state) {
    case 0:
        return "off";
    case 1:
        return "booting";
    case 2:
        return "booted";
    case 3:
        return "handshake";
    case MODEM_MD1_READY:
        return "ready";
    case MODEM_MD1_EXCEPTION:
        return "exception";
    default:
        return "unknown";
    }
}

const char *modem_state_name(enum modem_state st)
{
    switch (st) {
    case MODEM_IDLE:
        return "idle";
    case MODEM_READY:
        return "ready";
    case MODEM_REGISTERED:
        return "registered";
    case MODEM_DATA:
        return "data";
    case MODEM_FAULT:
        return "fault";
    default:
        return "unknown";
    }
}

const char *modem_reg_name(int reg_status)
{
    switch (reg_status) {
    case MODEM_REG_NONE:
        return "none";
    case MODEM_REG_HOME:
        return "home";
    case MODEM_REG_SEARCHING:
        return "searching";
    case MODEM_REG_DENIED:
        return "denied";
    case MODEM_REG_ROAMING:
        return "roaming";
    case MODEM_REG_UNKNOWN:
    default:
        return "unknown";
    }
}

static int md_ready(const struct modem_inputs *in)
{
    return in->boot_readable && in->md1_state == MODEM_MD1_READY && in->port_open;
}

static int registered(const struct modem_inputs *in)
{
    return in->reg_status == MODEM_REG_HOME || in->reg_status == MODEM_REG_ROAMING;
}

enum modem_state modem_fsm_next(enum modem_state cur, const struct modem_inputs *in)
{
    if (in == NULL) {
        return MODEM_FAULT;
    }
    if (!in->boot_readable) {
        /* No CCCI sysfs at all: the driver is missing, which is a fault, not
         * a modem that is still booting. */
        return MODEM_FAULT;
    }
    if (in->md1_state == MODEM_MD1_EXCEPTION) {
        return MODEM_FAULT;
    }
    if (!md_ready(in)) {
        return MODEM_IDLE;
    }
    if (in->data_if_up && registered(in)) {
        return MODEM_DATA;
    }
    if (in->data_if_up && cur == MODEM_DATA) {
        /* Keep reporting data while the interface is up even if the
         * registration poll is transiently unknown. */
        return MODEM_DATA;
    }
    if (registered(in)) {
        return MODEM_REGISTERED;
    }
    return MODEM_READY;
}

int modem_state_allows_data(enum modem_state st)
{
    return st == MODEM_READY || st == MODEM_REGISTERED || st == MODEM_DATA;
}

const char *lg_redial_trigger_name(enum lg_redial_trigger why)
{
    switch (why) {
    case LG_RT_REG_RETURN: return "reg-return";
    case LG_RT_SIM_RETURN: return "sim-return";
    case LG_RT_NO_BEARER: return "no-bearer";
    case LG_RT_FLIGHT_RECOVERY: return "flight-recovery";
    case LG_RT_NONE:
    default: return "none";
    }
}

enum lg_redial_decision lg_redial_want(struct lg_redial_budget *b,
                                       unsigned long long now_ms, int registered_in,
                                       int sim_ready, int bearer_up, unsigned max_attempts,
                                       unsigned long long window_ms,
                                       unsigned long long reg_settle_ms,
                                       unsigned long long no_bearer_settle_ms,
                                       unsigned long long busy_ms,
                                       enum lg_redial_trigger *why)
{
    enum lg_redial_trigger trigger = LG_RT_NONE;

    if (b == NULL) {
        return LG_REDIAL_NONE;
    }
    if (why != NULL) {
        *why = LG_RT_NONE;
    }
    if (now_ms < b->busy_until_ms) {
        return LG_REDIAL_WAIT; /* the chain is running; watch, do not stack dials */
    }
    if (b->window_start_ms == 0 || now_ms - b->window_start_ms >= window_ms) {
        b->window_start_ms = now_ms;
        b->attempts = 0;
    }
    if (!registered_in) {
        if (b->reg_was_real) {
            b->reg_lost = 1; /* a real registration was lost: the call died with it */
        }
        b->reg_since_ms = 0;
        b->no_bearer_since_ms = 0;
        if (sim_ready == 0) {
            b->sim_was_absent = 1;
            b->sim_ready_since_ms = 0;
        }
        return LG_REDIAL_NONE;
    }
    if (!b->reg_was_real) {
        /* the first real registration is not a loss returning */
        b->reg_was_real = 1;
        b->reg_lost = 0;
        b->reg_since_ms = now_ms;
    } else if (b->reg_since_ms == 0) {
        b->reg_since_ms = now_ms;
    }
    /* A card that was positively absent or locked and is ready again needs a
     * fresh data call: the netdev can still carry the old address, so the
     * bearer fact alone cannot see that it is stale. SIM_RETURN redials even
     * while bearer_up is true. A transient COPS loss with the card in does
     * NOT redial a live bearer - that second dial is what killed a working
     * 0x0202 on 2026-11-23. */
    if (sim_ready < 0) {
        /* unknown is not a claim: leave the history alone */
    } else if (!sim_ready) {
        b->sim_was_absent = 1;
        b->sim_ready_since_ms = 0;
    } else if (b->sim_was_absent) {
        if (b->sim_ready_since_ms == 0) {
            b->sim_ready_since_ms = now_ms;
        }
        if (now_ms - b->sim_ready_since_ms >= reg_settle_ms) {
            trigger = LG_RT_SIM_RETURN;
        }
    }
    if (trigger == LG_RT_NONE && b->reg_lost && !bearer_up &&
        now_ms - b->reg_since_ms >= reg_settle_ms) {
        trigger = LG_RT_REG_RETURN;
    }
    if (!bearer_up) {
        if (b->no_bearer_since_ms == 0) {
            b->no_bearer_since_ms = now_ms;
        }
        if (trigger == LG_RT_NONE && now_ms - b->no_bearer_since_ms >= no_bearer_settle_ms) {
            trigger = LG_RT_NO_BEARER;
        }
    } else {
        b->no_bearer_since_ms = 0;
    }
    if (trigger == LG_RT_NONE) {
        return LG_REDIAL_NONE;
    }
    if (b->attempts >= max_attempts) {
        return LG_REDIAL_NONE; /* spent: a human or a reboot re-arms the window */
    }
    b->attempts++;
    b->reg_lost = 0;
    b->no_bearer_since_ms = 0;
    b->sim_was_absent = 0;
    b->sim_ready_since_ms = 0;
    b->busy_until_ms = now_ms + busy_ms;
    if (why != NULL) {
        *why = trigger;
    }
    return LG_REDIAL_DIAL;
}

enum lg_redial_decision lg_flight_recovery_want(struct lg_redial_budget *b,
                                                unsigned long long now_ms, int cfun,
                                                int flight_allowed, unsigned max_attempts,
                                                unsigned long long window_ms,
                                                unsigned long long flight_settle_ms,
                                                unsigned long long busy_ms)
{
    if (b == NULL) {
        return LG_REDIAL_NONE;
    }
    if (now_ms < b->busy_until_ms) {
        return LG_REDIAL_WAIT;
    }
    if (b->window_start_ms == 0 || now_ms - b->window_start_ms >= window_ms) {
        b->window_start_ms = now_ms;
        b->attempts = 0;
    }
    if (cfun != 0 || flight_allowed) {
        b->flight_since_ms = 0;
        return LG_REDIAL_NONE;
    }
    if (b->flight_since_ms == 0) {
        b->flight_since_ms = now_ms;
    }
    if (now_ms - b->flight_since_ms < flight_settle_ms) {
        return LG_REDIAL_WAIT;
    }
    if (b->attempts >= max_attempts) {
        return LG_REDIAL_NONE;
    }
    b->attempts++;
    b->flight_since_ms = 0;
    b->busy_until_ms = now_ms + busy_ms;
    return LG_REDIAL_DIAL;
}
