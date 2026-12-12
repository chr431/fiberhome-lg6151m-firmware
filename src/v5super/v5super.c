/* v5super - minimal V5 service supervisor.
 *
 * Start children from the service manifests, reap, respawn with bounded
 * exponential backoff (<= backoff_max_ms, default 5s), reload on SIGHUP, and
 * report facts to v5state and JSON lines to v5logd. Control socket:
 * PING | STATUS [name] | START name | STOP name | RESTART name | RELOAD.
 */
#define _GNU_SOURCE
#include "v5super.h"
#include "lg_ipc.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/ioctl.h>
#ifdef __linux__
#include <linux/watchdog.h>
#endif
/* Toolchain-independent fallbacks for the ioctls and the option flag the
 * watchdog feeder needs; musl-cross ships the header, the guards are for
 * host builds against older headers. */
#ifndef WDIOC_SETOPTIONS
#define WDIOC_SETOPTIONS 0x80045704
#define WDIOC_SETTIMEOUT 0x80045706
#define WDIOC_GETTIMEOUT 0x80045707
#define WDIOS_DISABLECARD 0x0001
#endif

#define MAX_CLIENTS 8
#define MAX_LINE 1024
#define REPLY_MAX 8192
/* One action slot per manifest service, so a full manifest's first wave
 * starts in one tick instead of overflowing silently (audit A9: the
 * 16-vs-20 gap was the same shape as the roster/fact-table caps that
 * each bought an incident). */
#define MAX_ACTIONS LG_MANIFEST_MAX_SERVICES

static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t reload_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void on_hup(int sig)
{
    (void)sig;
    reload_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--manifest-dir DIR] [--socket PATH] [--state-socket PATH]\n"
            "          [--log-socket PATH] [--no-state] [--no-log] [--verbose] [--version]\n"
            "          [--watchdog PATH] [--watchdog-timeout S]\n"
            "  Supervisor skeleton: no procd, no ubus, no hotplug. The watchdog\n"
            "  is fed only when --watchdog names a device or the enable marker\n"
            "  /run/v5/watchdog.enable exists at startup (deliberately opt-in).\n",
            argv0);
}

struct client {
    int fd;
    char buf[MAX_LINE];
    size_t len;
};

static void log_msg(const char *sock, int verbose, const char *level, const char *fmt, ...)
{
    char msg[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (verbose) {
        fprintf(stderr, "v5super: %s: %s\n", level, msg);
    }
    (void)lg_log_line(sock, "v5super", level, msg, 150);
}

static const char *state_sock(const char *sock, int disabled)
{
    return (disabled || sock == NULL || sock[0] == '\0') ? NULL : sock;
}

/* One readiness test (ADR-0036): a unix stream socket that accepts a
 * connection. A connect, not a stat - a stale socket file with no listener
 * answers ECONNREFUSED, and that must not read ready. */
static int probe_socket_accepts(const char *path)
{
    struct sockaddr_un sa;
    int fd, ok;

    size_t plen;

    if (path == NULL) {
        return 0;
    }
    plen = strlen(path);
    if (plen == 0 || plen >= sizeof(sa.sun_path)) {
        return 0;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return 0;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, plen + 1);
    ok = connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0;
    (void)close(fd);
    return ok;
}

/* A7: facts are boot-scoped (/run is tmpfs) but not service-scoped. A service
 * that leaves the roster through a SIGHUP reload would keep its last state for
 * the boot's life - the bus cannot know who owns a key, so retirement is the
 * producer's job. */
static void retire_service_facts(const char *sock, const char *name)
{
    static const char *const facets[] = {"state", "ready", "pid", "restarts", "since_ms"};

    for (size_t i = 0; i < sizeof(facets) / sizeof(facets[0]); i++) {
        char cmd[192];
        char reply[64];

        snprintf(cmd, sizeof(cmd), "DEL services.%.95s.%.31s", name, facets[i]);
        (void)lg_request(sock, cmd, reply, sizeof(reply), 250);
    }
}

/* One bound for the four arrays: four header facts plus five per service
 * (state, ready, pid, restarts, since_ms), which is what the loop below
 * writes. The value pointer array used to be computed as
 * LG_MANIFEST_MAX_SERVICES * 4 + 4 - four short, so from the seventeenth
 * service on the copy loop wrote past its end and the publish was built out of
 * whatever the stack held. On 2026-11-22 that was "SET 0=<pid>", five times a
 * second, refused as invalid-key: the rejected row was this overflow, and no
 * amount of stopping daemons could name a producer because the producer was
 * the supervisor. */
#define PUB_MAX (LG_MANIFEST_MAX_SERVICES * 5 + 4)

/* Publish the whole supervisor/service fact set in one connection. */
static void publish_facts(const struct v5_super *s, const char *sock, int verbose)
{
    static char keys[PUB_MAX][96];
    static char values[PUB_MAX][64];
    static char last_names[LG_MANIFEST_MAX_SERVICES][LG_NAME_MAX];
    static int last_n;
    const char *kp[PUB_MAX];
    const char *vp[PUB_MAX];
    size_t n = 0;

    if (state_sock(sock, 0) == NULL) {
        return;
    }
    /* Retire the facts of services that are no longer in the roster. */
    for (int j = 0; j < last_n; j++) {
        int still = 0;

        for (int i = 0; i < s->count; i++) {
            if (strcmp(s->svc[i].spec.name, last_names[j]) == 0) {
                still = 1;
                break;
            }
        }
        if (!still) {
            retire_service_facts(sock, last_names[j]);
        }
    }
    snprintf(keys[n], sizeof(keys[n]), "super.state");
    snprintf(values[n], sizeof(values[n]), "running");
    n++;
    snprintf(keys[n], sizeof(keys[n]), "super.pid");
    snprintf(values[n], sizeof(values[n]), "%ld", (long)getpid());
    n++;
    snprintf(keys[n], sizeof(keys[n]), "super.services");
    snprintf(values[n], sizeof(values[n]), "%d", s->count);
    n++;
    snprintf(keys[n], sizeof(keys[n]), "super.schema");
    snprintf(values[n], sizeof(values[n]), "v5.super.v1");
    n++;
    for (int i = 0; i < s->count; i++) {
        const struct v5_svc_runtime *rt = &s->svc[i];
        snprintf(keys[n], sizeof(keys[n]), "services.%s.state", rt->spec.name);
        snprintf(values[n], sizeof(values[n]), "%s", v5_svc_state_name(rt->state));
        n++;
        snprintf(keys[n], sizeof(keys[n]), "services.%s.ready", rt->spec.name);
        snprintf(values[n], sizeof(values[n]), "%d", rt->ready ? 1 : 0);
        n++;
        snprintf(keys[n], sizeof(keys[n]), "services.%s.pid", rt->spec.name);
        snprintf(values[n], sizeof(values[n]), "%ld", (long)rt->pid);
        n++;
        snprintf(keys[n], sizeof(keys[n]), "services.%s.restarts", rt->spec.name);
        snprintf(values[n], sizeof(values[n]), "%u", rt->restarts);
        n++;
        snprintf(keys[n], sizeof(keys[n]), "services.%s.since_ms", rt->spec.name);
        snprintf(values[n], sizeof(values[n]), "%llu", rt->started_at_ms);
        n++;
    }
    for (size_t i = 0; i < n; i++) {
        kp[i] = keys[i];
        vp[i] = values[i];
    }
    if (lg_state_push_many(sock, kp, vp, n, 250) != 0 && verbose) {
        fprintf(stderr, "v5super: state push failed\n");
    }
    /* Remember this roster so the next pass can retire what left it. */
    last_n = 0;
    for (int i = 0; i < s->count && last_n < LG_MANIFEST_MAX_SERVICES; i++) {
        snprintf(last_names[last_n], sizeof(last_names[last_n]), "%s", s->svc[i].spec.name);
        last_n++;
    }
}

static pid_t spawn_service(const struct lg_service_spec *spec, int capture, int *log_read)
{
    char *argv[LG_MANIFEST_MAX_ARGS + 2];
    pid_t pid;
    struct sigaction sa;
    int pipefd[2] = { -1, -1 };

    *log_read = -1;
    if (lg_service_argv(spec, argv, LG_MANIFEST_MAX_ARGS + 2) < 0) {
        return -1;
    }
    if (capture && pipe2(pipefd, O_CLOEXEC) != 0) {
        pipefd[0] = -1;
        pipefd[1] = -1;
    }
    if (pipefd[1] >= 0) {
        /* A child must never deadlock on a full log pipe: the supervisor is
         * the only reader, and a stalled read (a slow sink) would otherwise
         * freeze the very service it is trying to observe. The write end is
         * non-blocking; a burst beyond the pipe is dropped, not waited on. */
        (void)fcntl(pipefd[1], F_SETFL, O_NONBLOCK);
    }
    pid = fork();
    if (pid < 0) {
        if (pipefd[0] >= 0) {
            (void)close(pipefd[0]);
        }
        if (pipefd[1] >= 0) {
            (void)close(pipefd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        pid_t parent = getppid();
        int nullfd;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_DFL;
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
        (void)sigaction(SIGHUP, &sa, NULL);
        (void)sigaction(SIGPIPE, &sa, NULL);
        /* A supervised service owns no terminal and no working directory: it
         * must not be signalled by a Ctrl-C on the console, and it must not
         * inherit the supervisor's fds (audit A5). The supervisor's own stdio
         * is the serial console under BusyBox init; a daemon that forgot to
         * redirect writes management traffic into the recovery channel
         * (dnsmasq.svc's note). stdout/stderr go to a pipe the supervisor
         * forwards to v5logd, so an uninstrumented daemon is still in the
         * record; stdin is /dev/null. */
        (void)setsid();
        (void)setpgid(0, 0);
        {
            /* chdir is warn_unused_result: a cast does not silence it, and
             * refusing to start a service because / is unreadable would be
             * worse than keeping the inherited directory. */
            int dir_rc = chdir("/");
            (void)dir_rc;
        }
        (void)umask(022);
        nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            (void)dup2(nullfd, STDIN_FILENO);
        }
        if (pipefd[1] >= 0) {
            (void)dup2(pipefd[1], STDOUT_FILENO);
            (void)dup2(pipefd[1], STDERR_FILENO);
        } else if (nullfd >= 0) {
            (void)dup2(nullfd, STDOUT_FILENO);
            (void)dup2(nullfd, STDERR_FILENO);
        }
        if (nullfd > STDERR_FILENO) {
            (void)close(nullfd);
        }
        if (pipefd[0] >= 0) {
            (void)close(pipefd[0]);
        }
        if (pipefd[1] > STDERR_FILENO) {
            (void)close(pipefd[1]);
        }
#ifdef __linux__
        /* A supervised child must not outlive its supervisor: otherwise an
         * init-respawned supervisor would start a second instance and the
         * process set would contain duplicates. */
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) {
            _exit(0); /* supervisor died before the death signal was armed */
        }
#endif
        execv(argv[0], argv);
        _exit(127);
    }
    if (pipefd[1] >= 0) {
        (void)close(pipefd[1]);
    }
    if (pipefd[0] >= 0) {
        (void)fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
        *log_read = pipefd[0];
    }
    return pid;
}

/* Forward one child line to the sink. The stream is opened once and reused;
 * a failed write falls back to the one-shot path, which spools on failure.
 * The child's text has no level of its own, so the words carry it: a line
 * that says it failed is a warn and reaches the important sink, where an
 * info line would roll out of the window in a day or two. */
static void forward_child_line(int *stream, const char *sock, const char *src,
                               const char *line)
{
    const char *level = lg_log_text_level(line);

    if (sock == NULL || sock[0] == '\0') {
        return;
    }
    if (*stream < 0) {
        *stream = lg_log_stream_open(sock, 200);
        if (*stream >= 0) {
            (void)fcntl(*stream, F_SETFL, O_NONBLOCK);
        }
    }
    if (*stream >= 0 && lg_log_stream_write(*stream, sock, src, level, line) == 0) {
        return;
    }
    if (*stream >= 0) {
        (void)close(*stream);
        *stream = -1;
    }
    (void)lg_log_line(sock, src, level, line, 50);
}

/* A file beside the supervisor's own socket, the way a producer's spool is
 * beside the log socket: /run/v5 on the box, a venue's directory in a test,
 * with no second knob to keep in step. */
static int beside_socket(const char *socket_path, const char *name, char *out, size_t outsz)
{
    const char *slash = strrchr(socket_path, '/');
    int n;

    if (slash == NULL) {
        n = snprintf(out, outsz, "./%s", name);
    } else if (slash == socket_path) {
        n = snprintf(out, outsz, "/%s", name);
    } else {
        n = snprintf(out, outsz, "%.*s/%s", (int)(slash - socket_path), socket_path, name);
    }
    return n < 0 || (size_t)n >= outsz ? -1 : 0;
}

/* The supervisor's own death is invisible otherwise: init respawns it and
 * says nothing, and the children it had simply start again. Each instance
 * leaves where and when it started on a file beside the socket; the next one
 * in the same boot says how long the last one ran - a crash like any other,
 * at the level a crash gets. */
static void note_instance(const char *socket_path, const char *log_sock, const char *intake,
                          int verbose)
{
    char path[256];
    char body[256];
    char boot[40];
    char prev_boot[40] = "";
    unsigned long long prev_start = 0;
    unsigned long long prev_pid = 0;
    unsigned long long now = lg_mono_ms();

    if (beside_socket(socket_path, "super.start", path, sizeof(path)) != 0) {
        return;
    }
    boot[0] = '\0';
    (void)lg_boot_id(boot, sizeof(boot));
    if (boot[0] != '\0' && lg_read_file(path, body, sizeof(body), NULL) == 0) {
        (void)sscanf(body, "boot=%39s\nstart_ms=%llu\npid=%llu", prev_boot, &prev_start,
                     &prev_pid);
    }
    if (boot[0] != '\0' && strcmp(prev_boot, boot) == 0 && prev_start > 0 && now >= prev_start) {
        log_msg(log_sock, verbose, "crit",
                "supervisor restarted: the previous instance (pid %llu) ran %llu ms of this boot",
                prev_pid, now - prev_start);
        (void)lg_incident_intake(intake, "SEV1", "process", "v5super", now - prev_start,
                                 "critical.log", "the supervisor restarted inside one boot");
    }
    snprintf(body, sizeof(body), "boot=%s\nstart_ms=%llu\npid=%ld\n", boot, now,
             (long)getpid());
    (void)lg_atomic_write_path(path, body, strlen(body));
}

/* Read one pipe chunk and forward the complete lines in it. Returns 1 when
 * bytes were read, 0 when the pipe is empty, and leaves log_fd = -1 at EOF. */
static int drain_child(struct v5_svc_runtime *rt, const char *sock, int *stream)
{
    char tmp[512];
    ssize_t n;

    if (rt->log_fd < 0) {
        return 0;
    }
    n = read(rt->log_fd, tmp, sizeof(tmp));
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            (void)close(rt->log_fd);
            rt->log_fd = -1;
            rt->log_len = 0;
        }
        return 0;
    }
    if (n == 0) {
        (void)close(rt->log_fd);
        rt->log_fd = -1;
        rt->log_len = 0;
        return 0;
    }
    for (ssize_t i = 0; i < n; i++) {
        if (tmp[i] == '\n') {
            if (rt->log_len > 0 && rt->log_buf[rt->log_len - 1] == '\r') {
                rt->log_len--;
            }
            rt->log_buf[rt->log_len] = '\0';
            if (rt->log_len > 0) {
                forward_child_line(stream, sock, rt->spec.name, rt->log_buf);
            }
            rt->log_len = 0;
        } else if (rt->log_len + 1 < sizeof(rt->log_buf)) {
            rt->log_buf[rt->log_len++] = tmp[i];
        } else {
            /* An unterminated burst longer than the buffer: keep the prefix,
             * do not grow without bound. */
            rt->log_buf[rt->log_len] = '\0';
            forward_child_line(stream, sock, rt->spec.name, rt->log_buf);
            rt->log_len = 0;
        }
    }
    return 1;
}

/* The process group a unit was started in (spawn_service: setsid and setpgid,
 * so the group is the unit's own pid), for a unit that declares kill_group.
 *
 * SIGKILL, and only where nothing else is left: SIGTERM goes to the unit
 * alone, because a unit that forks workers is the one that knows how to shut
 * them down in order (dnsmasq ends each of its TCP workers on SIGTERM). This
 * is for a unit that was killed or died and cannot: workers that outlive it
 * keep its listening sockets, and the replacement cannot bind until they
 * leave - 146 s of no resolver on 2026-11-25, a worker's CHILD_LIFETIME.
 *
 * The group number is safe to signal after the unit is gone: a pid number is
 * released for reuse only when its last reference drops, and a process group
 * holds one (kernel/pid.c, free_pid), so kill(-pid) cannot reach a process
 * that merely got the number next. A group with no member answers ESRCH. */
static void kill_group(const struct v5_svc_runtime *rt, pid_t leader, const char *log_sock,
                       int verbose, const char *why)
{
    if (!rt->spec.kill_group || leader <= 0) {
        return;
    }
    if (kill(-leader, SIGKILL) == 0) {
        log_msg(log_sock, verbose, "warn", "killed %s's process group %ld (%s)", rt->spec.name,
                (long)leader, why);
    } else if (errno != ESRCH) {
        log_msg(log_sock, verbose, "warn", "could not signal %s's process group %ld: %s",
                rt->spec.name, (long)leader, strerror(errno));
    }
}

static void execute_actions(struct v5_super *s, const struct v5_super_action *actions, int n,
                            const char *log_sock, const char *state_sockp, int verbose)
{
    for (int i = 0; i < n; i++) {
        const struct v5_super_action *a = &actions[i];
        struct v5_svc_runtime *rt = &s->svc[a->index];

        switch (a->kind) {
        case V5_ACTION_START: {
            int log_read = -1;
            pid_t pid;

            if (rt->log_fd >= 0) {
                (void)close(rt->log_fd);
                rt->log_fd = -1;
                rt->log_len = 0;
            }
            pid = spawn_service(&rt->spec, log_sock != NULL && log_sock[0] != '\0', &log_read);
            if (pid >= 0) {
                rt->log_fd = log_read;
                rt->log_len = 0;
            }
            if (pid < 0) {
                log_msg(log_sock, verbose, "error", "spawn %s failed: %s", rt->spec.name, strerror(errno));
                v5_super_on_spawn_failed(s, a->index, lg_mono_ms());
            } else {
                v5_super_on_spawned(s, a->index, pid, lg_mono_ms());
                log_msg(log_sock, verbose, "info", "started %s pid=%ld", rt->spec.name, (long)pid);
            }
            break;
        }
        case V5_ACTION_SIGTERM:
            if (rt->pid > 0) {
                (void)kill(rt->pid, SIGTERM);
                log_msg(log_sock, verbose, "info", "stopping %s pid=%ld", rt->spec.name, (long)rt->pid);
            }
            break;
        case V5_ACTION_SIGKILL:
            if (rt->pid > 0) {
                (void)kill(rt->pid, SIGKILL);
                log_msg(log_sock, verbose, "warn", "killing %s pid=%ld", rt->spec.name, (long)rt->pid);
                kill_group(rt, rt->pid, log_sock, verbose, "the unit had to be killed");
            }
            break;
        case V5_ACTION_NONE:
        default:
            break;
        }
    }
    publish_facts(s, state_sockp, verbose);
}

static int handle_command(struct v5_super *s, const char *line, char *reply, size_t replysz,
                          const char *manifest_dir, int verbose, const char *log_sock)
{
    if (strcmp(line, "PING") == 0) {
        snprintf(reply, replysz, "OK");
        return 1;
    }
    if (strcmp(line, "QUIT") == 0) {
        snprintf(reply, replysz, "BYE");
        return 0;
    }
    if (strcmp(line, "STATUS") == 0) {
        v5_super_status_json(s, reply + 3, replysz - 4);
        memmove(reply, reply + 3, strlen(reply + 3) + 1);
        {
            char tmp[REPLY_MAX];
            snprintf(tmp, sizeof(tmp), "OK %s", reply);
            snprintf(reply, replysz, "%s", tmp);
        }
        return 1;
    }
    if (strncmp(line, "STATUS ", 7) == 0) {
        int idx = v5_super_find_name(s, line + 7);
        char one[512];
        if (idx < 0) {
            snprintf(reply, replysz, "ERR unknown");
        } else if (v5_super_service_json(s, idx, one, sizeof(one)) != 0) {
            snprintf(reply, replysz, "ERR internal");
        } else {
            snprintf(reply, replysz, "OK %s", one);
        }
        return 1;
    }
    if (strncmp(line, "RESTART ", 8) == 0) {
        int idx = v5_super_find_name(s, line + 8);
        if (idx < 0) {
            snprintf(reply, replysz, "ERR unknown");
        } else {
            v5_super_request_restart(s, idx, lg_mono_ms());
            log_msg(log_sock, verbose, "info", "restart requested for %s", line + 8);
            snprintf(reply, replysz, "OK");
        }
        return 1;
    }
    if (strncmp(line, "STOP ", 5) == 0) {
        int idx = v5_super_find_name(s, line + 5);
        if (idx < 0) {
            snprintf(reply, replysz, "ERR unknown");
        } else {
            v5_super_request_stop(s, idx, lg_mono_ms());
            snprintf(reply, replysz, "OK");
        }
        return 1;
    }
    if (strncmp(line, "START ", 6) == 0) {
        int idx = v5_super_find_name(s, line + 6);
        if (idx < 0) {
            snprintf(reply, replysz, "ERR unknown");
        } else {
            v5_super_request_start(s, idx, lg_mono_ms());
            snprintf(reply, replysz, "OK");
        }
        return 1;
    }
    if (strcmp(line, "RELOAD") == 0) {
        struct lg_manifest next;
        struct v5_reload_report rep;
        char err[200];
        if (lg_manifest_load_dir(manifest_dir, &next, err, sizeof(err)) != 0 && next.count == 0) {
            snprintf(reply, replysz, "ERR manifest %s", err);
            return 1;
        }
        (void)v5_super_reload(s, &next, lg_mono_ms(), &rep);
        log_msg(log_sock, verbose, "info", "reload added=%d removed=%d changed=%d",
                rep.added, rep.removed, rep.changed);
        snprintf(reply, replysz, "OK {\"added\":%d,\"removed\":%d,\"changed\":%d}",
                 rep.added, rep.removed, rep.changed);
        return 1;
    }
    snprintf(reply, replysz, "ERR command");
    return 1;
}

/* The hardware watchdog, fed from the loop that must never hang. Arming is
 * opt-in twice over: an explicit --watchdog PATH or the runtime marker
 * /run/v5/watchdog.enable must exist at startup, so an image never ships a
 * fed dog nobody asked for. On a clean stop the card is disabled and the
 * handle closed with the 'V' magic - a soft reboot (a flash session's LK
 * dwell) must not be bitten by a watchdog the departing supervisor left
 * armed. The deliberate-hang proof is an attended-window drill, recorded in
 * docs/archive/reference/health-plane.md. */
struct wdt {
    int fd;
    int timeout_s;
};

static int wdt_arm(struct wdt *w, const char *path, int timeout_s)
{
    int t = timeout_s;

    w->fd = open(path, O_WRONLY | O_CLOEXEC);
    if (w->fd < 0) {
        return -1;
    }
    if (ioctl(w->fd, WDIOC_SETTIMEOUT, &t) != 0 || t <= 0) {
        (void)close(w->fd);
        w->fd = -1;
        return -1;
    }
    w->timeout_s = t;
    return 0; /* the SETTIMEOUT itself pats the dog on most drivers */
}

static void wdt_feed(struct wdt *w)
{
    if (w->fd >= 0) {
        /* a feed that fails must not spin the loop; the next pass tries again */
        ssize_t n = write(w->fd, "", 1);
        (void)n;
    }
}

static void wdt_disarm(struct wdt *w)
{
    int off = WDIOS_DISABLECARD;

    if (w->fd < 0) {
        return;
    }
    (void)ioctl(w->fd, WDIOC_SETOPTIONS, &off);
    {
        ssize_t n = write(w->fd, "V", 1);
        if (n != 1) {
            /* nowayout would explain this; the ioctl above is the primary disarm */
        }
    }
    (void)close(w->fd);
    w->fd = -1;
}

int main(int argc, char **argv)
{
    const char *manifest_dir = "/etc/v5/services";
    const char *socket_arg = "/run/v5/super.sock";
    const char *state_socket = "/run/v5/state.sock";
    const char *log_socket = "/run/v5/log.sock";
    int no_state = 0;
    int no_log = 0;
    int verbose = 0;
    const char *watchdog_path = NULL;
    int watchdog_timeout = 60;
    struct wdt wdt;
    struct v5_super super;
    char err[220];
    int listen_fd = -1;
    struct client clients[MAX_CLIENTS];
    struct sigaction sa;
    char *reply = NULL;
    unsigned long long last_publish = 0;
    int status = 0;
    int log_stream = -1;
    const char *intake = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--manifest-dir") == 0 && i + 1 < argc) {
            manifest_dir = argv[++i];
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            socket_arg = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            state_socket = argv[++i];
        } else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc) {
            log_socket = argv[++i];
        } else if (strcmp(argv[i], "--no-state") == 0) {
            no_state = 1;
        } else if (strcmp(argv[i], "--no-log") == 0) {
            no_log = 1;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "--watchdog") == 0 && i + 1 < argc) {
            watchdog_path = argv[++i];
        } else if (strcmp(argv[i], "--watchdog-timeout") == 0 && i + 1 < argc) {
            watchdog_timeout = atoi(argv[++i]);
            if (watchdog_timeout < 10 || watchdog_timeout > 120) {
                fprintf(stderr, "v5super: invalid --watchdog-timeout\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("v5super 0.3.0 (skeleton, procd deferred; deaths named)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5super: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (no_log) {
        log_socket = NULL;
    }
    if (no_state) {
        state_socket = NULL;
    }
    /* Where a crash is handed to the incident ledger: beside the supervisor's
     * socket, so the box and a host venue agree without a knob. */
    {
        static char intake_path[256];

        intake_path[0] = '\0';
        (void)beside_socket(socket_arg, "incidents.intake", intake_path, sizeof(intake_path));
        intake = intake_path;
    }
    /* P2 inittab handover (v5super_core.c): init respawns this process
     * after rcS, and S05v5logd's bootstrap sink owns the log socket until
     * then. Take the sockets over before the supervised v5logd/v5state
     * bind them; a stale or absent pidfile is the common case. */
    {
        char serr[160];

        v5_takeover_sink("/run/v5/bootstrap.logd.pid", log_socket,
                         state_socket, "v5logd", serr, sizeof(serr));
        if (serr[0] != '\0') {
            fprintf(stderr, "v5super: %s\n", serr);
        }
    }
    v5_super_init(&super);
    {
        struct lg_manifest m;
        if (lg_manifest_load_dir(manifest_dir, &m, err, sizeof(err)) != 0 && m.count == 0) {
            fprintf(stderr, "v5super: manifest load failed: %s\n", err);
            return 1;
        }
        for (int i = 0; i < m.count; i++) {
            (void)v5_super_add(&super, &m.svc[i]);
        }
        if (err[0] != '\0') {
            log_msg(log_socket, verbose, "warn", "manifest: %s", err);
        }
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_hup;
    (void)sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &sa, NULL);
    {
        char serr[160];
        listen_fd = lg_unix_listen(socket_arg, 8, serr, sizeof(serr));
        if (listen_fd < 0) {
            fprintf(stderr, "v5super: %s\n", serr);
            return 1;
        }
    }
    reply = malloc(REPLY_MAX);
    if (reply == NULL) {
        fprintf(stderr, "v5super: out of memory\n");
        return 1;
    }
    note_instance(socket_arg, log_socket, intake, verbose);
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].len = 0;
    }
    log_msg(log_socket, verbose, "info", "supervisor start pid=%ld services=%d manifest=%s",
            (long)getpid(), super.count, manifest_dir);
    wdt.fd = -1;
    wdt.timeout_s = 0;
    if (watchdog_path == NULL && access("/run/v5/watchdog.enable", F_OK) == 0) {
        watchdog_path = "/dev/watchdog";
    }
    if (watchdog_path != NULL) {
        if (wdt_arm(&wdt, watchdog_path, watchdog_timeout) == 0) {
            char t_text[16];
            log_msg(log_socket, verbose, "info", "watchdog armed %s timeout=%ds",
                    watchdog_path, wdt.timeout_s);
            snprintf(t_text, sizeof(t_text), "%d", wdt.timeout_s);
            if (state_socket != NULL) {
                (void)lg_state_push(state_socket, "super.watchdog", "1", 400);
                (void)lg_state_push(state_socket, "super.watchdog_timeout_s", t_text, 400);
            }
        } else {
            log_msg(log_socket, verbose, "warn", "watchdog arm failed %s errno=%d",
                    watchdog_path, errno);
        }
    }
    publish_facts(&super, state_socket, verbose);
    last_publish = lg_mono_ms();
    printf("v5super: pid=%ld services=%d socket=%s\n", (long)getpid(), super.count, socket_arg);
    fflush(stdout);

    while (!stop_requested) {
        struct pollfd pfds[MAX_CLIENTS + LG_MANIFEST_MAX_SERVICES + 1];
        int nfds = 1;
        unsigned long long now = lg_mono_ms();
        unsigned long long deadline = v5_super_next_deadline(&super, now);
        int timeout;
        int actions_n;
        int probe_transitions;
        struct v5_super_action actions[MAX_ACTIONS];
        pid_t pid;

        if (deadline > now + 200) {
            deadline = now + 200;
        }
        wdt_feed(&wdt);
        timeout = deadline <= now ? 0 : (int)(deadline - now);
        pfds[0].fd = listen_fd;
        pfds[0].events = POLLIN;
        for (size_t i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                pfds[nfds].fd = clients[i].fd;
                pfds[nfds].events = POLLIN;
                nfds++;
            }
        }
        for (int i = 0; i < super.count; i++) {
            if (super.svc[i].log_fd >= 0) {
                pfds[nfds].fd = super.svc[i].log_fd;
                pfds[nfds].events = POLLIN;
                nfds++;
            }
        }
        if (poll(pfds, (nfds_t)nfds, timeout) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        now = lg_mono_ms();
        while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
            /* Judged before on_exit(): that is where the runtime forgets the
             * unit meant to keep running. The name comes from the wait
             * status, the level from what the unit was asked to do. */
            int idx = v5_super_find_pid(&super, pid);
            struct v5_super_death death;
            unsigned long long ran = 0;

            memset(&death, 0, sizeof(death));
            death.level = "info";
            if (idx >= 0) {
                v5_super_death_describe(&super.svc[idx], status, &death);
                if (now >= super.svc[idx].start_ms) {
                    ran = now - super.svc[idx].start_ms;
                }
            }
            idx = v5_super_on_exit(&super, pid, status, now);
            if (idx >= 0) {
                log_msg(log_socket, verbose, death.level, "%s %s after %llu ms; restarts=%u",
                        super.svc[idx].spec.name, death.name, ran, super.svc[idx].restarts);
                if (death.crash) {
                    (void)lg_incident_intake(intake, "SEV2", "process",
                                             super.svc[idx].spec.name, ran, "critical.log",
                                             death.name);
                }
                /* A unit that forks workers may leave them behind; they are
                 * not reaped here (they are not this process's children) and
                 * would outlive their unit. */
                kill_group(&super.svc[idx], pid, log_socket, verbose, "the unit exited");
                /* Last words: the pipe can still hold complete lines the
                 * child wrote before it died. Drain them, then close. */
                while (super.svc[idx].log_fd >= 0 &&
                       drain_child(&super.svc[idx], log_socket, &log_stream)) {
                }
                if (super.svc[idx].log_fd >= 0) {
                    (void)close(super.svc[idx].log_fd);
                    super.svc[idx].log_fd = -1;
                    super.svc[idx].log_len = 0;
                }
            }
        }
        v5_super_prune(&super);
        if (reload_requested) {
            struct lg_manifest next;
            struct v5_reload_report rep;
            reload_requested = 0;
            if (lg_manifest_load_dir(manifest_dir, &next, err, sizeof(err)) == 0 || next.count > 0) {
                (void)v5_super_reload(&super, &next, now, &rep);
                log_msg(log_socket, verbose, "info", "reload added=%d removed=%d changed=%d",
                        rep.added, rep.removed, rep.changed);
            } else {
                log_msg(log_socket, verbose, "error", "reload failed: %s", err);
            }
        }
        /* ADR-0036: answer the pending readiness probes before this tick's
         * plan, so a dependency that became ready releases its dependents
         * in the same pass. The connect is here, the bookkeeping is core. */
        probe_transitions = 0;
        for (int i = 0; i < super.count; i++) {
            char probe[LG_PATH_MAX];
            int rc;

            if (!v5_super_probe_pending(&super, i, probe, sizeof(probe))) {
                continue;
            }
            rc = v5_super_on_probe(&super, i, probe_socket_accepts(probe), now);
            if (rc == 0) {
                log_msg(log_socket, verbose, "info", "svc: %s ready (probe socket:%s)",
                        super.svc[i].spec.name, probe);
                probe_transitions++;
            } else if (rc == 2) {
                log_msg(log_socket, verbose, "warn",
                        "svc: %s probe timed out after %ums; dependents released (degraded)",
                        super.svc[i].spec.name, (unsigned)V5_PROBE_TIMEOUT_MS);
                probe_transitions++;
            }
        }
        actions_n = v5_super_plan(&super, now, actions, MAX_ACTIONS);
        execute_actions(&super, actions, actions_n, log_socket, state_socket, verbose);
        if (actions_n > 0 || probe_transitions > 0 || now - last_publish >= 5000) {
            publish_facts(&super, state_socket, verbose);
            last_publish = now;
        }
        if (pfds[0].revents & POLLIN) {
            for (;;) {
                int cfd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                int placed = 0;
                if (cfd < 0) {
                    break;
                }
                for (size_t i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].fd < 0) {
                        clients[i].fd = cfd;
                        clients[i].len = 0;
                        placed = 1;
                        break;
                    }
                }
                if (!placed) {
                    (void)lg_write_all(cfd, "ERR busy\n", 9);
                    (void)close(cfd);
                }
            }
        }
        for (size_t i = 0; i < MAX_CLIENTS; i++) {
            int slot = -1;
            ssize_t n;
            char *start;
            char *nl;

            if (clients[i].fd < 0) {
                continue;
            }
            for (int j = 1; j < nfds; j++) {
                if (pfds[j].fd == clients[i].fd) {
                    slot = j;
                    break;
                }
            }
            if (slot < 0 || !(pfds[slot].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            n = recv(clients[i].fd, clients[i].buf + clients[i].len,
                     sizeof(clients[i].buf) - clients[i].len - 1, 0);
            if (n <= 0) {
                close(clients[i].fd);
                clients[i].fd = -1;
                clients[i].len = 0;
                continue;
            }
            clients[i].len += (size_t)n;
            clients[i].buf[clients[i].len] = '\0';
            start = clients[i].buf;
            while ((nl = strchr(start, '\n')) != NULL) {
                int keep;
                *nl = '\0';
                if (nl > start && nl[-1] == '\r') {
                    nl[-1] = '\0';
                }
                keep = handle_command(&super, start, reply, REPLY_MAX, manifest_dir,
                                      verbose, log_socket);
                (void)lg_write_all(clients[i].fd, reply, strlen(reply));
                (void)lg_write_all(clients[i].fd, "\n", 1);
                start = nl + 1;
                if (!keep) {
                    close(clients[i].fd);
                    clients[i].fd = -1;
                    clients[i].len = 0;
                    break;
                }
            }
            if (clients[i].fd >= 0 && start != clients[i].buf) {
                size_t left = strlen(start);
                memmove(clients[i].buf, start, left + 1);
                clients[i].len = left;
            }
        }
        for (int i = 0; i < super.count; i++) {
            int slot = -1;

            if (super.svc[i].log_fd < 0) {
                continue;
            }
            for (int j = 1; j < nfds; j++) {
                if (pfds[j].fd == super.svc[i].log_fd) {
                    slot = j;
                    break;
                }
            }
            if (slot < 0 || !(pfds[slot].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            /* Bounded per tick: one chatty child may not starve the others
             * or the control socket. */
            for (int k = 0; k < 8; k++) {
                if (!drain_child(&super.svc[i], log_socket, &log_stream)) {
                    break;
                }
            }
        }
    }
    /* Stop phase: SIGTERM each child, reap it individually with a bounded
     * wait, then SIGKILL whatever is left. waitpid(-1) is not used here
     * because after ECHILD it cannot tell which pid is still tracked. */
    for (int i = 0; i < super.count; i++) {
        if (super.svc[i].pid > 0) {
            (void)kill(super.svc[i].pid, SIGTERM);
        }
    }
    {
        unsigned long long deadline = lg_mono_ms() + 5000;
        for (;;) {
            int alive = 0;
            for (int i = 0; i < super.count; i++) {
                pid_t child = super.svc[i].pid;
                if (child <= 0) {
                    continue;
                }
                if (waitpid(child, &status, WNOHANG) == child) {
                    /* Final words: a child may have written its exit reason
                     * between the last tick and SIGTERM. */
                    while (super.svc[i].log_fd >= 0 &&
                           drain_child(&super.svc[i], log_socket, &log_stream)) {
                    }
                    if (super.svc[i].log_fd >= 0) {
                        (void)close(super.svc[i].log_fd);
                        super.svc[i].log_fd = -1;
                    }
                    super.svc[i].pid = 0;
                    continue;
                }
                alive++;
            }
            if (alive == 0 || lg_mono_ms() >= deadline) {
                break;
            }
            (void)poll(NULL, 0, 10);
        }
    }
    wdt_disarm(&wdt);
    if (log_stream >= 0) {
        (void)close(log_stream);
        log_stream = -1;
    }
    for (int i = 0; i < super.count; i++) {
        if (super.svc[i].log_fd >= 0) {
            (void)close(super.svc[i].log_fd);
            super.svc[i].log_fd = -1;
        }
        if (super.svc[i].pid > 0) {
            pid_t leader = super.svc[i].pid;

            (void)kill(leader, SIGKILL);
            (void)waitpid(leader, &status, 0);
            super.svc[i].pid = 0;
            kill_group(&super.svc[i], leader, log_socket, verbose, "the supervisor is stopping");
        }
    }
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0) {
            (void)close(clients[i].fd);
        }
    }
    (void)close(listen_fd);
    (void)unlink(socket_arg);
    free(reply);
    return 0;
}
