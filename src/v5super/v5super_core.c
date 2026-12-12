/* v5super - supervisor state machine (pure logic, host testable). */
#define _GNU_SOURCE
#include "v5super.h"
#include "lg_json.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void v5_super_init(struct v5_super *s)
{
    if (s == NULL) {
        return;
    }
    memset(s, 0, sizeof(*s));
    lg_manifest_init(&s->man);
    for (int i = 0; i < LG_MANIFEST_MAX_SERVICES; i++) {
        s->svc[i].log_fd = -1;
    }
    s->boot_ms = lg_mono_ms();
}

/* Read a decimal pid from a one-line pidfile. Anything unparsable, absurd
 * (pid < 2 or > 2^22) or absent is -1: a stale pidfile is the normal case
 * on a boot whose bootstrap sink already exited. */
pid_t v5_parse_pidfile(const char *path)
{
    FILE *f;
    char buf[32];
    char *end;
    long v;

    if (path == NULL) {
        return -1;
    }
    f = fopen(path, "r");
    if (f == NULL) {
        return -1;
    }
    if (fgets(buf, sizeof(buf), f) == NULL) {
        fclose(f);
        return -1;
    }
    fclose(f);
    errno = 0;
    v = strtol(buf, &end, 10);
    if (errno != 0 || end == buf || v < 2 || v > (1L << 22)) {
        return -1;
    }
    return (pid_t)v;
}

/* P2 inittab handover. Init respawns this supervisor after rcS completes;
 * S05v5logd keeps an early log sink alive until then (the supervisor starts
 * too late in the boot order to be the first log owner). Before the
 * supervised v5logd/v5state bind their sockets, terminate that sink
 * (SIGTERM, bounded 3 s wait, then SIGKILL), consume its pidfile and unlink
 * the socket files it left. A pidfile that does not exist means no sink was
 * ever staged: the sockets are then NOT touched - they may belong to a
 * running v5logd/v5state this process must not disturb (the host scenario
 * exercises exactly that shape, and so does any manual v5super start beside
 * a live service plane). */
/* argv[0] basename of a live pid, read raw: the identity a takeover may
 * kill on must not pass through lg_read_cmdline's per-argument display cap
 * (LG_ARG_MAX-1), which amputates a deep install path mid-name - the host
 * suite's content-addressed cache is ~140 chars, CI's ~150 - and turned
 * "p2_unit" into 60 hexadecimal characters of key. Exact argv[0] basename,
 * the lg_proc doctrine; anything else is an innocent process on a recycled
 * pid and is left alone. */
static int argv0_is(pid_t pid, const char *expect)
{
    char path[64];
    char buf[4096];
    const char *slash;
    const char *nul;
    ssize_t n;
    int fd;

    if (snprintf(path, sizeof(path), "/proc/%ld/cmdline", (long)pid)
        >= (int)sizeof(path)) {
        return 0;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    (void)close(fd);
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';
    nul = memchr(buf, '\0', (size_t)n);
    if (nul == buf) {
        return 0; /* empty argv[0]: a kernel thread or a zombie mid-reap */
    }
    slash = nul != NULL ? memrchr(buf, '/', (size_t)(nul - buf)) : NULL;
    return strcmp(slash != NULL ? slash + 1 : buf, expect) == 0;
}

int v5_takeover_sink(const char *pidfile, const char *log_socket,
                     const char *state_socket, const char *expect_argv0,
                     char *err, size_t errsz)
{
    pid_t pid = v5_parse_pidfile(pidfile);
    int had_pidfile = 0;

    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    if (pidfile != NULL && unlink(pidfile) == 0) {
        had_pidfile = 1;
    } else if (errno != ENOENT && pidfile != NULL && err != NULL && errsz > 0) {
        snprintf(err, errsz, "unlink %s: %s", pidfile, strerror(errno));
    }
    if (pid > 0 && pid != getpid() && kill(pid, 0) == 0) {
        int i;
        int ours = 1;

        /* PID-reuse guard (audit A9): the pidfile is stale advice,
         * /proc is the truth. */
        if (expect_argv0 != NULL && expect_argv0[0] != '\0') {
            ours = argv0_is(pid, expect_argv0);
        }
        if (!ours) {
            if (err != NULL && errsz > 0) {
                snprintf(err, errsz,
                         "pid %ld is not %s, left alone",
                         (long)pid, expect_argv0);
            }
            return 0;
        }
        kill(pid, SIGTERM);
        for (i = 0; i < 30 && kill(pid, 0) == 0; i++) {
            usleep(100000);
        }
        if (kill(pid, 0) == 0) {
            kill(pid, SIGKILL);
        }
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "stopped bootstrap sink pid %ld", (long)pid);
        }
    }
    /* Deliberately no unlink here (2026-11-22). The socket file is not
     * proof of ownership: the bootstrap sink binds only log.sock, yet the
     * old code removed state.sock too - a socket another service owns - and
     * removing log.sock opened a window in which every producer's line was
     * refused. lg_unix_listen already unlinks a stale log.sock after a
     * connect proves nobody is home, so the next sink can bind without this
     * helper deleting anything it did not create. */
    (void)had_pidfile;
    (void)log_socket;
    (void)state_socket;
    return 0;
}

const char *v5_svc_state_name(enum v5_svc_state state)
{
    switch (state) {
    case V5_SVC_STARTING: return "starting";
    case V5_SVC_RUNNING: return "running";
    case V5_SVC_BACKOFF: return "backoff";
    case V5_SVC_STOPPING: return "stopping";
    case V5_SVC_STOPPED:
    default: return "stopped";
    }
}

static const char *signal_name(int sig)
{
    switch (sig) {
    case SIGHUP: return "SIGHUP";
    case SIGINT: return "SIGINT";
    case SIGQUIT: return "SIGQUIT";
    case SIGILL: return "SIGILL";
    case SIGTRAP: return "SIGTRAP";
    case SIGABRT: return "SIGABRT";
    case SIGBUS: return "SIGBUS";
    case SIGFPE: return "SIGFPE";
    case SIGKILL: return "SIGKILL";
    case SIGUSR1: return "SIGUSR1";
    case SIGSEGV: return "SIGSEGV";
    case SIGUSR2: return "SIGUSR2";
    case SIGPIPE: return "SIGPIPE";
    case SIGALRM: return "SIGALRM";
    case SIGTERM: return "SIGTERM";
    case SIGXCPU: return "SIGXCPU";
    case SIGXFSZ: return "SIGXFSZ";
    case SIGVTALRM: return "SIGVTALRM";
    case SIGPROF: return "SIGPROF";
    case SIGSYS: return "SIGSYS";
    default: return NULL;
    }
}

void v5_super_exit_name(int status, char *out, size_t outsz)
{
    int sig = status & 0x7f;
    int code = (status >> 8) & 0xff;
    const char *name;

    /* The bits are read directly rather than through the W* macros: the same
     * three fields on every libc, and WCOREDUMP is not everywhere. */
    if (sig == 0) {
        snprintf(out, outsz, "exited %d", code);
        return;
    }
    name = signal_name(sig);
    if (name != NULL) {
        snprintf(out, outsz, "killed by %s (%d%s)", name, sig,
                 (status & 0x80) ? ", core dumped" : "");
    } else {
        snprintf(out, outsz, "killed by signal %d (%d%s)", sig, sig,
                 (status & 0x80) ? ", core dumped" : "");
    }
}

void v5_super_death_describe(const struct v5_svc_runtime *rt, int status,
                             struct v5_super_death *out)
{
    int sig = status & 0x7f;
    int code = (status >> 8) & 0xff;
    int asked;

    if (rt == NULL || out == NULL) {
        return;
    }
    asked = rt->state == V5_SVC_STOPPING || !rt->want_running || rt->remove_after_stop ||
            rt->restart_after_stop;
    v5_super_exit_name(status, out->name, sizeof(out->name));
    out->crash = 0;
    out->level = "info";
    if (asked) {
        return; /* the unit was told to go, and went */
    }
    if (sig != 0) {
        out->level = "crit";
        out->crash = 1;
        return;
    }
    if (code == 0) {
        /* A service that is meant to stay up has no business leaving. */
        out->level = (rt->spec.respawn == LG_RESPAWN_ALWAYS) ? "warn" : "info";
        return;
    }
    /* 127 is the child's own word for "execv failed". */
    out->level = (rt->spec.respawn == LG_RESPAWN_NEVER) ? "warn" : "error";
}

int v5_super_add(struct v5_super *s, const struct lg_service_spec *spec)
{
    struct v5_svc_runtime *rt;

    if (s == NULL || spec == NULL || s->count >= LG_MANIFEST_MAX_SERVICES) {
        return -1;
    }
    rt = &s->svc[s->count];
    memset(rt, 0, sizeof(*rt));
    rt->log_fd = -1;
    rt->spec = *spec;
    rt->state = V5_SVC_STOPPED;
    rt->want_running = 1;
    rt->pid = 0;
    rt->last_change_ms = lg_mono_ms();
    lg_backoff_init(&rt->backoff, spec->backoff_base_ms, spec->backoff_max_ms, spec->stable_ms);
    s->man.svc[s->man.count++] = *spec;
    s->count++;
    return s->count - 1;
}

int v5_super_find_name(const struct v5_super *s, const char *name)
{
    if (s == NULL || name == NULL) {
        return -1;
    }
    for (int i = 0; i < s->count; i++) {
        if (strcmp(s->svc[i].spec.name, name) == 0) {
            return i;
        }
    }
    return -1;
}

int v5_super_find_pid(const struct v5_super *s, pid_t pid)
{
    if (s == NULL || pid <= 0) {
        return -1;
    }
    for (int i = 0; i < s->count; i++) {
        if (s->svc[i].pid == pid) {
            return i;
        }
    }
    return -1;
}

static int deps_ready(const struct v5_super *s, const struct v5_svc_runtime *rt)
{
    for (int d = 0; d < rt->spec.ndepends; d++) {
        int idx = v5_super_find_name(s, rt->spec.depends[d]);
        /* ADR-0036: a dependency that exists but cannot serve yet (its
         * socket probe is unanswered) is not ready. */
        if (idx < 0 || s->svc[idx].state != V5_SVC_RUNNING || !s->svc[idx].ready) {
            return 0; /* fail closed: a missing dependency is not "ready" */
        }
    }
    return 1;
}

int v5_super_plan(struct v5_super *s, unsigned long long now_ms,
                  struct v5_super_action *actions, int max)
{
    int n = 0;

    if (s == NULL || actions == NULL || max <= 0) {
        return 0;
    }
    for (int i = 0; i < s->count && n < max; i++) {
        struct v5_svc_runtime *rt = &s->svc[i];

        switch (rt->state) {
        case V5_SVC_RUNNING:
            if (!rt->want_running) {
                rt->state = V5_SVC_STOPPING;
                rt->stop_deadline_ms = now_ms + rt->spec.stop_timeout_ms;
                rt->kill_sent = 0;
                rt->last_change_ms = now_ms;
                actions[n].kind = V5_ACTION_SIGTERM;
                actions[n].index = i;
                n++;
            }
            break;
        case V5_SVC_STOPPING:
            if (rt->pid > 0 && !rt->kill_sent && now_ms >= rt->stop_deadline_ms) {
                rt->kill_sent = 1;
                actions[n].kind = V5_ACTION_SIGKILL;
                actions[n].index = i;
                n++;
            }
            break;
        case V5_SVC_STARTING:
            break; /* waiting for on_spawned / on_spawn_failed */
        case V5_SVC_STOPPED:
        case V5_SVC_BACKOFF:
            if (rt->want_running && rt->pid == 0 && now_ms >= rt->next_start_ms &&
                deps_ready(s, rt)) {
                rt->state = V5_SVC_STARTING;
                rt->last_change_ms = now_ms;
                actions[n].kind = V5_ACTION_START;
                actions[n].index = i;
                n++;
            }
            break;
        default:
            break;
        }
    }
    return n;
}

void v5_super_on_spawned(struct v5_super *s, int index, pid_t pid, unsigned long long now_ms)
{
    struct v5_svc_runtime *rt;
    char probe[LG_PATH_MAX];

    if (s == NULL || index < 0 || index >= s->count) {
        return;
    }
    rt = &s->svc[index];
    rt->pid = pid;
    rt->state = V5_SVC_RUNNING;
    rt->start_ms = now_ms;
    rt->started_at_ms = lg_now_ms();
    rt->kill_sent = 0;
    rt->last_change_ms = now_ms;
    /* ADR-0036: readiness starts over with every spawn. A service without a
     * socket probe is ready at fork (the old contract, honestly kept); one
     * with a probe waits for the first accept, bounded. */
    rt->probe_released = 0;
    if (lg_service_is_socket_probe(&rt->spec, probe, sizeof(probe))) {
        rt->ready = 0;
        rt->probe_deadline_ms = now_ms + V5_PROBE_TIMEOUT_MS;
    } else {
        rt->ready = 1;
        rt->probe_deadline_ms = 0;
    }
}

int v5_super_probe_pending(const struct v5_super *s, int index, char *path, size_t pathsz)
{
    const struct v5_svc_runtime *rt;

    if (s == NULL || index < 0 || index >= s->count) {
        return 0;
    }
    rt = &s->svc[index];
    if (rt->state != V5_SVC_RUNNING || rt->ready) {
        return 0;
    }
    return lg_service_is_socket_probe(&rt->spec, path, pathsz);
}

int v5_super_on_probe(struct v5_super *s, int index, int ok, unsigned long long now_ms)
{
    struct v5_svc_runtime *rt;

    if (s == NULL || index < 0 || index >= s->count) {
        return -1;
    }
    rt = &s->svc[index];
    if (rt->state != V5_SVC_RUNNING || rt->ready) {
        return -1;
    }
    if (ok) {
        rt->ready = 1;
        return 0;
    }
    if (now_ms >= rt->probe_deadline_ms) {
        /* One broken daemon may not deadlock the boot: release the
         * dependents, say so, and let the health plane judge the service
         * by its own rows. */
        rt->ready = 1;
        rt->probe_released = 1;
        return 2;
    }
    return 1;
}

void v5_super_on_spawn_failed(struct v5_super *s, int index, unsigned long long now_ms)
{
    struct v5_svc_runtime *rt;
    unsigned delay;

    if (s == NULL || index < 0 || index >= s->count) {
        return;
    }
    rt = &s->svc[index];
    rt->pid = 0;
    rt->last_status = 127;
    rt->restarts++;
    rt->last_change_ms = now_ms;
    if (rt->spec.respawn == LG_RESPAWN_NEVER || !rt->want_running) {
        rt->state = V5_SVC_STOPPED;
        return;
    }
    delay = lg_backoff_on_exit(&rt->backoff, 0);
    rt->state = V5_SVC_BACKOFF;
    rt->next_start_ms = now_ms + delay;
}

int v5_super_on_exit(struct v5_super *s, pid_t pid, int status, unsigned long long now_ms)
{
    int index;
    struct v5_svc_runtime *rt;
    unsigned long long uptime = 0;

    if (s == NULL) {
        return -1;
    }
    index = v5_super_find_pid(s, pid);
    if (index < 0) {
        return -1;
    }
    rt = &s->svc[index];
    if (rt->start_ms <= now_ms) {
        uptime = now_ms - rt->start_ms;
    }
    rt->pid = 0;
    rt->last_status = status;
    rt->last_change_ms = now_ms;
    if (rt->remove_after_stop) {
        rt->state = V5_SVC_STOPPED;
        rt->want_running = 0;
        return index;
    }
    if (rt->restart_after_stop) {
        rt->restart_after_stop = 0;
        rt->state = V5_SVC_STOPPED;
        rt->want_running = 1;
        rt->next_start_ms = now_ms;
        rt->restarts++; /* an operator/system restart is still a restart */
        lg_backoff_reset(&rt->backoff);
        return index;
    }
    if (rt->state == V5_SVC_STOPPING || !rt->want_running) {
        rt->state = V5_SVC_STOPPED;
        return index;
    }
    {
        int clean = 0;
        if ((status & 0x7f) == 0 && ((status >> 8) & 0xff) == 0) {
            clean = 1;
        }
        if (rt->spec.respawn == LG_RESPAWN_NEVER ||
            (rt->spec.respawn == LG_RESPAWN_ON_FAILURE && clean)) {
            rt->state = V5_SVC_STOPPED;
            rt->want_running = 0;
            return index;
        }
    }
    {
        unsigned delay = lg_backoff_on_exit(&rt->backoff, uptime);
        rt->state = V5_SVC_BACKOFF;
        rt->next_start_ms = now_ms + delay;
        rt->restarts++;
    }
    return index;
}

void v5_super_request_stop(struct v5_super *s, int index, unsigned long long now_ms)
{
    struct v5_svc_runtime *rt;

    if (s == NULL || index < 0 || index >= s->count) {
        return;
    }
    rt = &s->svc[index];
    rt->want_running = 0;
    rt->restart_after_stop = 0;
    rt->last_change_ms = now_ms;
    if (rt->state == V5_SVC_STOPPED || rt->state == V5_SVC_BACKOFF) {
        rt->state = V5_SVC_STOPPED;
    }
}

void v5_super_request_start(struct v5_super *s, int index, unsigned long long now_ms)
{
    struct v5_svc_runtime *rt;

    if (s == NULL || index < 0 || index >= s->count) {
        return;
    }
    rt = &s->svc[index];
    rt->want_running = 1;
    rt->remove_after_stop = 0;
    rt->last_change_ms = now_ms;
    if (rt->state == V5_SVC_STOPPED) {
        rt->next_start_ms = now_ms;
        lg_backoff_reset(&rt->backoff);
    }
}

void v5_super_request_restart(struct v5_super *s, int index, unsigned long long now_ms)
{
    struct v5_svc_runtime *rt;

    if (s == NULL || index < 0 || index >= s->count) {
        return;
    }
    rt = &s->svc[index];
    rt->want_running = 1;
    rt->remove_after_stop = 0;
    rt->last_change_ms = now_ms;
    if (rt->state == V5_SVC_RUNNING) {
        /* Leave the state RUNNING: plan() is where a unit that must stop
         * turns STOPPING, arms the deadline and queues its SIGTERM. Setting
         * STOPPING here (as this did until 2026-11-26) skipped that branch,
         * so the next action plan() found was the deadline's SIGKILL: every
         * restart the plane or a reload ever asked for was a kill three
         * seconds later, and no unit was asked to shut down. For dnsmasq
         * that left its forked TCP workers alive holding the resolver's
         * sockets, and the replacement could not bind for up to 150 s
         * (docs/investigations/dnsmasq-workers.md). */
        rt->restart_after_stop = 1;
        rt->want_running = 0; /* plan() sends SIGTERM next tick */
        rt->kill_sent = 0;
    } else if (rt->state == V5_SVC_STOPPED || rt->state == V5_SVC_BACKOFF) {
        rt->restart_after_stop = 0;
        rt->next_start_ms = now_ms;
        lg_backoff_reset(&rt->backoff);
    }
}

void v5_super_prune(struct v5_super *s)
{
    int w = 0;

    if (s == NULL) {
        return;
    }
    for (int i = 0; i < s->count; i++) {
        if (s->svc[i].remove_after_stop && s->svc[i].state == V5_SVC_STOPPED &&
            s->svc[i].pid == 0) {
            if (s->svc[i].log_fd >= 0) {
                (void)close(s->svc[i].log_fd);
                s->svc[i].log_fd = -1;
            }
            continue;
        }
        if (w != i) {
            s->svc[w] = s->svc[i];
        }
        w++;
    }
    s->count = w;
    s->man.count = 0;
    for (int i = 0; i < s->count; i++) {
        s->man.svc[s->man.count++] = s->svc[i].spec;
    }
}

unsigned long long v5_super_next_deadline(const struct v5_super *s, unsigned long long now_ms)
{
    unsigned long long best = now_ms + 1000;

    if (s == NULL) {
        return best;
    }
    for (int i = 0; i < s->count; i++) {
        const struct v5_svc_runtime *rt = &s->svc[i];
        if (rt->state == V5_SVC_STOPPING && rt->pid > 0 && !rt->kill_sent) {
            if (rt->stop_deadline_ms < best) {
                best = rt->stop_deadline_ms;
            }
        } else if (rt->want_running && rt->pid == 0 && rt->state != V5_SVC_STARTING) {
            unsigned long long target = rt->next_start_ms == 0 ? now_ms : rt->next_start_ms;
            if (target < best) {
                best = target;
            }
        }
    }
    return best;
}

int v5_super_service_json(const struct v5_super *s, int index, char *out, size_t outsz)
{
    const struct v5_svc_runtime *rt;

    if (s == NULL || index < 0 || index >= s->count || out == NULL) {
        return -1;
    }
    rt = &s->svc[index];
    snprintf(out, outsz,
             "{\"name\":\"%s\",\"state\":\"%s\",\"pid\":%ld,\"restarts\":%u,"
             "\"fails\":%u,\"since_ms\":%llu,\"last_status\":%d,\"want\":%d,"
             "\"ready\":%d,\"probe_released\":%d,\"oneshot\":%s}",
             rt->spec.name, v5_svc_state_name(rt->state), (long)rt->pid,
             rt->restarts, rt->backoff.fails, rt->started_at_ms,
             rt->last_status, rt->want_running,
             rt->ready ? 1 : 0, rt->probe_released ? 1 : 0,
             rt->spec.respawn == LG_RESPAWN_NEVER ? "true" : "false");
    return 0;
}

void v5_super_status_json(const struct v5_super *s, char *out, size_t outsz)
{
    struct lg_buf buf;
    size_t used;

    if (s == NULL || out == NULL || outsz == 0) {
        return;
    }
    lg_buf_init(&buf);
    if (lg_buf_putf(&buf, "{\"super\":{\"pid\":%ld,\"services\":%d,\"uptime_ms\":%llu},\"services\":{",
                    (long)getpid(), s->count,
                    (unsigned long long)(lg_mono_ms() - s->boot_ms)) != 0) {
        lg_buf_free(&buf);
        out[0] = '\0';
        return;
    }
    for (int i = 0; i < s->count; i++) {
        char one[512];
        if (v5_super_service_json(s, i, one, sizeof(one)) != 0) {
            continue;
        }
        if (i > 0 && lg_buf_putc(&buf, ',') != 0) {
            break;
        }
        if (lg_buf_put_json_string(&buf, s->svc[i].spec.name) != 0 ||
            lg_buf_putc(&buf, ':') != 0 ||
            lg_buf_puts(&buf, one) != 0) {
            break;
        }
    }
    (void)lg_buf_putc(&buf, '}');
    (void)lg_buf_putc(&buf, '}');
    used = buf.len + 1 < outsz ? buf.len : outsz - 1;
    memcpy(out, lg_buf_cstr(&buf), used);
    out[used] = '\0';
    lg_buf_free(&buf);
}

int v5_super_reload(struct v5_super *s, const struct lg_manifest *next,
                    unsigned long long now_ms, struct v5_reload_report *rep)
{
    struct v5_reload_report local;
    int added = 0;
    int removed = 0;
    int changed = 0;

    if (s == NULL || next == NULL) {
        return -1;
    }
    memset(&local, 0, sizeof(local));
    /* mark removals and changes */
    for (int i = 0; i < s->count; i++) {
        const struct lg_service_spec *want = lg_manifest_find(next, s->svc[i].spec.name);
        if (want == NULL) {
            s->svc[i].remove_after_stop = 1;
            v5_super_request_stop(s, i, now_ms);
            removed++;
            continue;
        }
        if (!lg_manifest_equal(&s->svc[i].spec, want)) {
            changed++;
            s->svc[i].spec = *want;
            if (s->svc[i].state == V5_SVC_RUNNING || s->svc[i].state == V5_SVC_STARTING) {
                v5_super_request_restart(s, i, now_ms);
            }
        }
    }
    /* additions */
    for (int i = 0; i < next->count; i++) {
        if (v5_super_find_name(s, next->svc[i].name) >= 0) {
            continue;
        }
        if (v5_super_add(s, &next->svc[i]) >= 0) {
            added++;
        }
    }
    if (rep != NULL) {
        rep->added = added;
        rep->removed = removed;
        rep->changed = changed;
    }
    return 0;
}
