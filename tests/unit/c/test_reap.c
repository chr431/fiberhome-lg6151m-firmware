/* Host unit tests for the GUI's waitpid() policy. Original code, MIT.
 *
 * Every case runs against real children, so what is proved is the kernel's
 * own answer to the calls, not a model of it: a child that is asked about
 * without being waited for stays alive, a killed child is reaped with its
 * signal in the status, and a child that does not die holds the caller for
 * the grace and not a tick longer. */
#define _POSIX_C_SOURCE 200809L

#include "reap.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* A child that does nothing until it is killed. */
static pid_t spawn_pauser(void)
{
    pid_t pid = fork();

    if (pid == 0) {
        for (;;) {
            pause();
        }
        _exit(0);
    }
    return pid;
}

static int alive(pid_t pid)
{
    return kill(pid, 0) == 0;
}

static void test_a_live_child_is_not_reaped_by_being_asked(void)
{
    pid_t pid = spawn_pauser();
    int st = -1;

    ok(pid > 0, "pauser forked");
    ok(v5_reap_poll(pid, &st) == V5_REAP_ALIVE, "a live child answers alive to a non-blocking ask");
    ok(alive(pid), "and is still running after it");
    ok(st == -1, "no status is written for a child that did not end");
    ok(kill(pid, SIGKILL) == 0, "SIGKILL sent");
    ok(v5_reap_wait(pid, 2000, 10, &st) == V5_REAP_DEAD, "a killed child is reaped inside the grace");
    ok(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "with its signal in the status");
    ok(v5_reap_poll(pid, &st) == V5_REAP_NONE, "a reaped child answers 'no such child' ever after");
}

static void test_a_child_that_does_not_die_holds_the_caller_for_the_grace(void)
{
    /* The 2026-11-23 shape: the child was told to die and has not. Nothing
     * here can put a child into an uninterruptible wait on purpose, so the
     * stand-in is a child that was simply never killed - to the policy they
     * are the same child, one that is still alive after the caller's
     * patience. What must hold is that the wait ends by itself. */
    pid_t pid = spawn_pauser();
    long long t0, t1;
    int st = -1;

    t0 = now_ms();
    ok(v5_reap_wait(pid, 60, 10, &st) == V5_REAP_ALIVE, "a child that will not die answers alive when the grace runs out");
    t1 = now_ms();
    ok(t1 - t0 >= 60, "the grace was given in full");
    ok(t1 - t0 < 2000, "and the caller came back without the child (no blocking wait)");
    ok(alive(pid), "the child is untouched: the policy kills nothing");
    ok(kill(pid, SIGKILL) == 0, "SIGKILL sent");

    t0 = now_ms();
    ok(v5_reap_wait(pid, 0, 10, &st) == V5_REAP_DEAD || v5_reap_wait(pid, 100, 10, &st) == V5_REAP_DEAD,
       "a grace of zero asks once; a second short ask collects a killed child");
    t1 = now_ms();
    ok(t1 - t0 < 2000, "the kill is collected without a long wait");
}

static void test_a_child_that_exits_by_itself_reports_its_own_status(void)
{
    pid_t pid = fork();
    int st = -1;

    if (pid == 0) {
        struct timespec ts = { 0, 40 * 1000 * 1000L };
        nanosleep(&ts, NULL);
        _exit(7);
    }
    ok(pid > 0, "a child that will exit on its own forked");
    ok(v5_reap_wait(pid, 5000, 10, &st) == V5_REAP_DEAD, "it is reaped once it has exited");
    ok(WIFEXITED(st) && WEXITSTATUS(st) == 7, "with the status it chose, not a failure");
}

static void test_no_pid_is_no_child(void)
{
    ok(v5_reap_poll(0, NULL) == V5_REAP_NONE, "pid 0 is not a child to wait for");
    ok(v5_reap_poll(-1, NULL) == V5_REAP_NONE, "a negative pid is not either");
    ok(v5_reap_wait(-1, 1000, 10, NULL) == V5_REAP_NONE, "and waiting on one returns at once");
}

static void test_the_table_holds_the_living_and_releases_the_dead(void)
{
    struct v5_reap_table t;
    pid_t a = spawn_pauser(), b = spawn_pauser();

    memset(&t, 0, sizeof t);
    ok(v5_reap_park(&t, a) == 0 && t.count == 1, "a child is parked");
    ok(v5_reap_park(&t, a) == 0 && t.count == 1, "parking it twice does not take two places");
    ok(v5_reap_park(&t, b) == 0 && t.count == 2, "a second child takes the second place");
    ok(v5_reap_park(&t, 0) == -1 && t.count == 2, "pid 0 is refused");
    ok(v5_reap_park(NULL, a) == -1, "a missing table is refused");
    ok(v5_reap_sweep(&t) == 0 && t.count == 2, "a sweep over living children reaps nothing and keeps both");
    ok(alive(a) && alive(b), "and leaves them alive");

    ok(kill(b, SIGKILL) == 0, "SIGKILL sent to the second child");
    {
        unsigned reaped = 0;
        for (int i = 0; i < 200 && t.count == 2; i++) {
            reaped += v5_reap_sweep(&t);
            if (t.count == 2) {
                struct timespec ts = { 0, 5 * 1000 * 1000L };
                nanosleep(&ts, NULL);
            }
        }
        ok(reaped == 1 && t.count == 1, "the sweep reaps the dead child exactly once");
    }
    ok(t.pid[0] == a, "and the living one is still in the table");
    ok(v5_reap_poll(b, NULL) == V5_REAP_NONE, "the reaped child is gone for good");

    ok(kill(a, SIGKILL) == 0, "SIGKILL sent to the first child");
    for (int i = 0; i < 200 && v5_reap_sweep(&t) == 0; i++) {
        struct timespec ts = { 0, 5 * 1000 * 1000L };
        nanosleep(&ts, NULL);
    }
    ok(t.count == 0, "the table empties when the last parked child dies");
    ok(v5_reap_sweep(&t) == 0, "sweeping an empty table is a no-op");
}

static void test_a_full_table_says_so_and_still_sweeps(void)
{
    struct v5_reap_table t;
    pid_t extra;

    memset(&t, 0, sizeof t);
    for (int i = 0; i < V5_REAP_MAX; i++) {
        ok(v5_reap_park(&t, spawn_pauser()) == 0, "the table fills up to its bound");
    }
    extra = spawn_pauser();
    ok(v5_reap_park(&t, extra) == -1 && t.count == V5_REAP_MAX, "one more is refused, and nothing is overwritten");
    ok(kill(extra, SIGKILL) == 0, "the refused child is killed by the caller's own hand");

    for (int i = 0; i < t.count; i++) {
        (void)kill(t.pid[i], SIGKILL);
    }
    for (int round = 0; round < 400 && t.count > 0; round++) {
        (void)v5_reap_sweep(&t);
        if (t.count > 0) {
            struct timespec ts = { 0, 5 * 1000 * 1000L };
            nanosleep(&ts, NULL);
        }
    }
    ok(t.count == 0, "a full table drains once its children die");
}

int main(void)
{
    test_a_live_child_is_not_reaped_by_being_asked();
    test_a_child_that_does_not_die_holds_the_caller_for_the_grace();
    test_a_child_that_exits_by_itself_reports_its_own_status();
    test_no_pid_is_no_child();
    test_the_table_holds_the_living_and_releases_the_dead();
    test_a_full_table_says_so_and_still_sweeps();
    printf("reap host tests: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
