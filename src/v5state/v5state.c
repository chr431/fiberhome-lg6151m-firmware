/* v5state - V5 state publisher (schema v1).
 *
 * Single writer for state.json. Atomic publish (tmp + fsync + rename), line
 * protocol on a Unix socket, generation continuity across restart, migration
 * from the P1 flat schema, and publish latency recorded in every file.
 */
#define _GNU_SOURCE
#include "v5state.h"
#include "lg_ipc.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 8
#define MAX_LINE 2048
#define REPLY_MAX 65536

struct client {
    int fd;
    int peer; /* SO_PEERCRED at accept: who to name when a line is refused */
    char buf[MAX_LINE];
    size_t len;
};

static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t publish_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void on_usr1(int sig)
{
    (void)sig;
    publish_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--state-dir DIR] [--socket PATH] [--state-file NAME]\n"
            "          [--events-file PATH] [--no-events] [--publish-interval-ms N]\n"
            "          [--heartbeat-ms N] [--init-only] [--version]\n"
            "  schema v1: atomic state.json + Unix socket SET/GET/DEL/PING/DUMP/\n"
            "  STATE/STATS/PUBLISH. P1 SET/DEL/PING/DUMP semantics are unchanged.\n",
            argv0);
}

static void append_event(const char *path, const struct v5_state *st)
{
    char line[256];
    char stamp[32];
    int fd;
    int n;

    if (path == NULL || path[0] == '\0') {
        return;
    }
    lg_iso8601(stamp, sizeof(stamp));
    n = snprintf(line, sizeof(line), "%s\t%llu\t%zu\t%llu\t%llu\n",
                 stamp, st->generation, st->count, st->publishes, st->last_publish_us);
    if (n < 0 || (size_t)n >= sizeof(line)) {
        return;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        return;
    }
    if (lg_write_all(fd, line, (size_t)n) != 0) {
        /* Event loss must never stop state publication. */
    }
    (void)close(fd);
}

static int send_reply(int fd, const char *reply)
{
    if (lg_write_all(fd, reply, strlen(reply)) != 0) {
        return -1;
    }
    return lg_write_all(fd, "\n", 1);
}

int main(int argc, char **argv)
{
    const char *state_dir = "/run/v5";
    const char *socket_arg = NULL;
    const char *state_name = "state.json";
    const char *events_path = NULL;
    char events_default[512];
    unsigned long long publish_interval_ms = 50;
    unsigned long long heartbeat_ms = 5000;
    int no_events = 0;
    int init_only = 0;
    char socket_path[108];
    char state_path[512];
    struct v5_state state;
    char *reply = NULL;
    int listen_fd = -1;
    struct client clients[MAX_CLIENTS];
    struct sigaction sa;

    events_default[0] = '\0';
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            socket_arg = argv[++i];
        } else if (strcmp(argv[i], "--state-file") == 0 && i + 1 < argc) {
            state_name = argv[++i];
        } else if (strcmp(argv[i], "--events-file") == 0 && i + 1 < argc) {
            events_path = argv[++i];
        } else if (strcmp(argv[i], "--no-events") == 0) {
            no_events = 1;
        } else if (strcmp(argv[i], "--publish-interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &publish_interval_ms) != 0 || publish_interval_ms > 60000) {
                fprintf(stderr, "v5state: invalid --publish-interval-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--heartbeat-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &heartbeat_ms) != 0 || heartbeat_ms > 3600000) {
                fprintf(stderr, "v5state: invalid --heartbeat-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--init-only") == 0) {
            init_only = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("v5state 0.2.0 (schema v5.state.v1)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5state: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (!no_events && events_path == NULL) {
        if (lg_path_join(events_default, sizeof(events_default), state_dir, "state_events.tsv") == 0) {
            events_path = events_default;
        }
    }
    if (lg_mkdir_p(state_dir, 0755) != 0) {
        fprintf(stderr, "v5state: mkdir %s: %s\n", state_dir, strerror(errno));
        return 1;
    }
    if (lg_path_join(state_path, sizeof(state_path), state_dir, state_name) != 0) {
        fprintf(stderr, "v5state: state path too long\n");
        return 1;
    }
    v5_state_init(&state);
    (void)v5_state_load(&state, state_path); /* absent or broken file is not fatal */
    state.generation++;
    if (v5_state_publish(&state, state_dir, state_name) != 0) {
        fprintf(stderr, "v5state: initial publish failed: %s\n", state.last_error);
        return 1;
    }
    append_event(events_path, &state);
    if (init_only) {
        printf("%s\n", state_path);
        return 0;
    }
    if (socket_arg != NULL) {
        if (snprintf(socket_path, sizeof(socket_path), "%s", socket_arg) >= (int)sizeof(socket_path)) {
            fprintf(stderr, "v5state: socket path too long\n");
            return 1;
        }
    } else if (lg_path_join(socket_path, sizeof(socket_path), state_dir, "state.sock") != 0) {
        fprintf(stderr, "v5state: socket path too long\n");
        return 1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    reply = malloc(REPLY_MAX);
    if (reply == NULL) {
        fprintf(stderr, "v5state: out of memory\n");
        return 1;
    }
    {
        char err[160];
        listen_fd = lg_unix_listen(socket_path, 8, err, sizeof(err));
        if (listen_fd < 0) {
            fprintf(stderr, "v5state: %s\n", err);
            free(reply);
            return 1;
        }
    }
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].len = 0;
    }
    printf("v5state: generation=%llu socket=%s state=%s schema=%s\n",
           state.generation, socket_path, state_path, V5_STATE_SCHEMA);
    fflush(stdout);

    while (!stop_requested) {
        struct pollfd pfds[MAX_CLIENTS + 1];
        int nfds = 1;
        unsigned long long now = lg_mono_ms();
        unsigned long long due = state.last_publish_ms;
        int timeout;

        if (publish_requested) {
            due = now;
        } else if (state.dirty) {
            unsigned long long target = state.last_publish_ms + publish_interval_ms;
            due = target > now ? target : now;
        } else {
            due = state.last_publish_ms + heartbeat_ms;
        }
        timeout = due <= now ? 0 : (int)(due - now);
        if (timeout > 500) {
            timeout = 500;
        }
        pfds[0].fd = listen_fd;
        pfds[0].events = POLLIN;
        for (size_t i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                pfds[nfds].fd = clients[i].fd;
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
        {
            int do_publish = 0;
            if (publish_requested) {
                publish_requested = 0;
                do_publish = 1;
            } else if (state.dirty && now >= state.last_publish_ms + publish_interval_ms) {
                do_publish = 1;
            } else if (now >= state.last_publish_ms + heartbeat_ms) {
                do_publish = 1;
            }
            if (do_publish) {
                if (v5_state_publish(&state, state_dir, state_name) == 0) {
                    append_event(events_path, &state);
                } else {
                    fprintf(stderr, "v5state: publish failed: %s\n", state.last_error);
                }
            }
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
                        struct ucred cr;
                        socklen_t clen = sizeof(cr);

                        clients[i].fd = cfd;
                        clients[i].len = 0;
                        clients[i].peer = 0;
                        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cr, &clen) == 0) {
                            clients[i].peer = (int)cr.pid;
                        }
                        placed = 1;
                        break;
                    }
                }
                if (!placed) {
                    (void)send_reply(cfd, "ERR busy");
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
                /* The refusal recorder needs the peer of the line it is
                 * recording, and the handler has no socket to ask. */
                state.peer_pid = clients[i].peer;
                keep = v5_state_handle_line(&state, start, reply, REPLY_MAX, state_dir, state_name);
                if (send_reply(clients[i].fd, reply) != 0) {
                    keep = 0;
                }
                if (state.dirty && publish_interval_ms == 0) {
                    (void)v5_state_publish(&state, state_dir, state_name);
                }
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
    }
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0) {
            (void)close(clients[i].fd);
        }
    }
    (void)close(listen_fd);
    (void)unlink(socket_path);
    free(reply);
    return 0;
}
