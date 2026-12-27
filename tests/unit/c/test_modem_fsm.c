/* Host unit tests for the lg6151m-modemd state machine. Original code, MIT. */
#include "modem_fsm.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

static void expect(enum modem_state got, enum modem_state want, const char *what)
{
    checks++;
    if (got != want) {
        failures++;
        printf("FAIL %s: got %s want %s\n", what, modem_state_name(got),
               modem_state_name(want));
    }
}

static struct modem_inputs base(void)
{
    struct modem_inputs in;

    memset(&in, 0, sizeof in);
    in.boot_readable = 1;
    in.md1_state = 4;
    in.port_open = 1;
    in.reg_status = MODEM_REG_UNKNOWN;
    in.data_if_up = 0;
    return in;
}

static void test_names(void)
{
    ok(strcmp(modem_state_name(MODEM_IDLE), "idle") == 0, "idle name");
    ok(strcmp(modem_state_name(MODEM_READY), "ready") == 0, "ready name");
    ok(strcmp(modem_state_name(MODEM_REGISTERED), "registered") == 0, "registered name");
    ok(strcmp(modem_state_name(MODEM_DATA), "data") == 0, "data name");
    ok(strcmp(modem_state_name(MODEM_FAULT), "fault") == 0, "fault name");
    ok(strcmp(modem_md1_name(4), "ready") == 0, "md1 4 is ready");
    ok(strcmp(modem_md1_name(5), "exception") == 0, "md1 5 is exception");
    ok(strcmp(modem_md1_name(-1), "unknown") == 0, "unknown md1");
    ok(strcmp(modem_reg_name(MODEM_REG_HOME), "home") == 0, "home registration name");
}

static void test_idle_transitions(void)
{
    struct modem_inputs in = base();

    in.md1_state = 0;
    expect(modem_fsm_next(MODEM_IDLE, &in), MODEM_IDLE, "md1 0 stays idle");
    in.md1_state = 3;
    expect(modem_fsm_next(MODEM_IDLE, &in), MODEM_IDLE, "md1 3 stays idle");
    in.md1_state = 4;
    in.port_open = 0;
    expect(modem_fsm_next(MODEM_IDLE, &in), MODEM_IDLE, "no port keeps idle");
    in.port_open = 1;
    expect(modem_fsm_next(MODEM_IDLE, &in), MODEM_READY, "md1 4 with port is ready");
}

static void test_fault(void)
{
    struct modem_inputs in = base();

    in.boot_readable = 0;
    expect(modem_fsm_next(MODEM_READY, &in), MODEM_FAULT, "missing ccci sysfs is fault");
    in = base();
    in.md1_state = 5;
    expect(modem_fsm_next(MODEM_READY, &in), MODEM_FAULT, "md1 5 exception is fault");
    expect(modem_fsm_next(MODEM_DATA, &in), MODEM_FAULT, "exception overrides data");
    in = base();
    in.md1_state = -1;
    expect(modem_fsm_next(MODEM_IDLE, &in), MODEM_IDLE, "unknown md1 stays idle");
}

static void test_registered(void)
{
    struct modem_inputs in = base();

    in.reg_status = MODEM_REG_HOME;
    expect(modem_fsm_next(MODEM_READY, &in), MODEM_REGISTERED, "home registration");
    in.reg_status = MODEM_REG_ROAMING;
    expect(modem_fsm_next(MODEM_READY, &in), MODEM_REGISTERED, "roaming registration");
    in.reg_status = MODEM_REG_SEARCHING;
    expect(modem_fsm_next(MODEM_REGISTERED, &in), MODEM_READY, "searching downgrades");
    in.reg_status = MODEM_REG_DENIED;
    expect(modem_fsm_next(MODEM_REGISTERED, &in), MODEM_READY, "denied downgrades");
    in.reg_status = MODEM_REG_NONE;
    in.port_open = 0;
    expect(modem_fsm_next(MODEM_REGISTERED, &in), MODEM_IDLE, "lost port downgrades");
}

static void test_data(void)
{
    struct modem_inputs in = base();

    in.reg_status = MODEM_REG_HOME;
    in.data_if_up = 1;
    expect(modem_fsm_next(MODEM_REGISTERED, &in), MODEM_DATA, "data with registration");
    in.reg_status = MODEM_REG_UNKNOWN;
    expect(modem_fsm_next(MODEM_DATA, &in), MODEM_DATA, "data holds on unknown reg");
    expect(modem_fsm_next(MODEM_REGISTERED, &in), MODEM_READY,
           "unknown reg does not promote to data");
    in.reg_status = MODEM_REG_HOME;
    in.data_if_up = 0;
    expect(modem_fsm_next(MODEM_DATA, &in), MODEM_REGISTERED, "data down returns to registered");
}

static void test_allows_data(void)
{
    ok(modem_state_allows_data(MODEM_READY) == 1, "ready allows data");
    ok(modem_state_allows_data(MODEM_REGISTERED) == 1, "registered allows data");
    ok(modem_state_allows_data(MODEM_DATA) == 1, "data allows data");
    ok(modem_state_allows_data(MODEM_IDLE) == 0, "idle blocks data");
    ok(modem_state_allows_data(MODEM_FAULT) == 0, "fault blocks data");
}

static void test_flight_recovery(void)
{
    struct lg_redial_budget b;

    memset(&b, 0, sizeof b);
    ok(strcmp(lg_redial_trigger_name(LG_RT_FLIGHT_RECOVERY), "flight-recovery") == 0,
       "flight recovery trigger name");
    ok(lg_flight_recovery_want(&b, 1000, 1, 0, 2, 60000, 12000, 30000) == LG_REDIAL_NONE,
       "cfun=1 needs no recovery");
    ok(lg_flight_recovery_want(&b, 2000, 0, 1, 2, 60000, 12000, 30000) == LG_REDIAL_NONE,
       "explicit flight mode suppresses recovery");
    ok(lg_flight_recovery_want(&b, 10000, 0, 0, 2, 60000, 12000, 30000) == LG_REDIAL_WAIT,
       "first unexpected cfun=0 starts settle wait");
    ok(lg_flight_recovery_want(&b, 15000, 1, 0, 2, 60000, 12000, 30000) == LG_REDIAL_NONE &&
       b.flight_since_ms == 0, "returning to cfun=1 clears settle timer");
    ok(lg_flight_recovery_want(&b, 20000, 0, 0, 2, 60000, 12000, 30000) == LG_REDIAL_WAIT,
       "re-entering cfun=0 restarts settle wait");
    ok(lg_flight_recovery_want(&b, 32000, 0, 0, 2, 60000, 12000, 30000) == LG_REDIAL_DIAL,
       "sustained cfun=0 triggers recovery");
    ok(lg_flight_recovery_want(&b, 40000, 0, 0, 2, 60000, 12000, 30000) == LG_REDIAL_WAIT,
       "busy window blocks repeated recovery");
    ok(lg_flight_recovery_want(&b, 62000, 0, 0, 2, 60000, 12000, 30000) == LG_REDIAL_WAIT,
       "after busy window waits settle again");
    ok(lg_flight_recovery_want(&b, 74000, 0, 0, 1, 60000, 12000, 30000) == LG_REDIAL_DIAL,
       "window rollover re-arms attempt budget");
    ok(lg_flight_recovery_want(&b, 105000, 0, 0, 1, 60000, 12000, 30000) == LG_REDIAL_WAIT,
       "settle after second attempt");
    ok(lg_flight_recovery_want(&b, 118000, 0, 0, 1, 60000, 12000, 30000) == LG_REDIAL_NONE,
       "max attempts caps recovery inside window");
}

int main(void)
{
    test_names();
    test_idle_transitions();
    test_fault();
    test_registered();
    test_data();
    test_allows_data();
    test_flight_recovery();
    printf("modem_fsm host tests: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
