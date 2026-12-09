/* reap - the GUI's waitpid() policy. Original code, MIT. See reap.h. */
#define _POSIX_C_SOURCE 200809L

#include "reap.h"

#include <errno.h>
#include <time.h>
#include <sys/wait.h>

int v5_reap_poll(pid_t pid, int *status)
{
    int st = 0;
    pid_t r;

    if (pid <= 0) {
        return V5_REAP_NONE;
    }
    do {
        r = waitpid(pid, &st, WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == pid) {
        if (status != NULL) {
            *status = st;
        }
        return V5_REAP_DEAD;
    }
    if (r < 0) {
        /* ECHILD: not ours any more (reaped elsewhere, or SIGCHLD is set to
         * SIG_IGN and the kernel collected it). Either way it is gone. */
        return V5_REAP_NONE;
    }
    return V5_REAP_ALIVE;
}

int v5_reap_wait(pid_t pid, unsigned grace_ms, unsigned step_ms, int *status)
{
    unsigned waited = 0;
    unsigned step = step_ms == 0 ? 10 : step_ms;
    int r = v5_reap_poll(pid, status);

    while (r == V5_REAP_ALIVE && waited < grace_ms) {
        struct timespec ts;

        ts.tv_sec = 0;
        ts.tv_nsec = (long)step * 1000000L;
        (void)nanosleep(&ts, NULL);
        waited += step;
        r = v5_reap_poll(pid, status);
    }
    return r;
}

int v5_reap_park(struct v5_reap_table *t, pid_t pid)
{
    if (t == NULL || pid <= 0) {
        return -1;
    }
    for (int i = 0; i < t->count; i++) {
        if (t->pid[i] == pid) {
            return 0;
        }
    }
    if (t->count >= V5_REAP_MAX) {
        return -1;
    }
    t->pid[t->count++] = pid;
    return 0;
}

unsigned v5_reap_sweep(struct v5_reap_table *t)
{
    unsigned reaped = 0;

    if (t == NULL) {
        return 0;
    }
    for (int i = 0; i < t->count;) {
        if (v5_reap_poll(t->pid[i], NULL) == V5_REAP_ALIVE) {
            i++;
            continue;
        }
        t->pid[i] = t->pid[t->count - 1];
        t->count--;
        reaped++;
    }
    return reaped;
}
