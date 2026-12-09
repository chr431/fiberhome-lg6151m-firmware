/* reap - the one rule the GUI's serve loop follows for its children.
 *
 * Original code, MIT.
 *
 * v5webd forks for every helper it runs (run_tool) and for every control
 * apply (ADR-0034). A helper has a deadline; when it passes the child is sent
 * SIGKILL and waited for. A task inside an uninterruptible kernel wait cannot
 * take that signal until the wait ends, so a blocking waitpid() parks the
 * serve loop for exactly as long as the kernel holds the child. On
 * 2026-11-23 that was the rest of the boot: one helper that would not die
 * took the GUI down at 10:36:56 and nothing brought it back
 * (docs/investigations/wedge-2026-11-23.md).
 *
 * So: the child is asked without waiting, for a bounded grace; a child still
 * alive after the grace is parked in a table and reaped by a later sweep. The
 * loop never waits for a child it has given up on. Nothing here forks, kills
 * or logs - it is one waitpid() policy, and pure on purpose, so a host test
 * can run it against real children (tests/unit/c/test_reap.c).
 */
#ifndef V5WEB_REAP_H
#define V5WEB_REAP_H

#include <sys/types.h>

/* Parked children are the ones the kernel would not let die. More than a
 * handful means the box is in the state the table exists to survive, not a
 * state to keep bookkeeping for. */
#define V5_REAP_MAX 32

struct v5_reap_table {
    pid_t pid[V5_REAP_MAX];
    int count;
};

enum {
    V5_REAP_NONE = -1, /* no such child: already reaped, or never ours */
    V5_REAP_DEAD = 0,  /* waited for: it is gone, and *status is its wait status */
    V5_REAP_ALIVE = 1  /* asked without waiting: still running */
};

/* One non-blocking waitpid(). status may be NULL. */
int v5_reap_poll(pid_t pid, int *status);

/* Ask until the child is gone or grace_ms has passed, sleeping step_ms
 * between asks (step_ms 0 means 10). V5_REAP_DEAD and V5_REAP_NONE both mean
 * the loop need not think about the child again; V5_REAP_ALIVE means the
 * grace ran out and the caller must park it. */
int v5_reap_wait(pid_t pid, unsigned grace_ms, unsigned step_ms, int *status);

/* Remember a child the loop must not wait for. 0 on success, -1 when the
 * table is full: the caller then leaves it to init, where it stays a zombie
 * until the daemon exits. */
int v5_reap_park(struct v5_reap_table *t, pid_t pid);

/* Ask every parked child once. Returns how many were reaped; those are
 * removed from the table. */
unsigned v5_reap_sweep(struct v5_reap_table *t);

#endif /* V5WEB_REAP_H */
