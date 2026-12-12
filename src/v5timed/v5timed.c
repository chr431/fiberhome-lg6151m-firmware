/* v5timed - the time service (P6.3, row 60).
 *
 * One SNTP client loop: wait for the bearer to be up (the board's only
 * route), ask a server, validate the answer hard (time_core), step the
 * clock when the decision says so, and publish the facts. It never sets a
 * wrong date silently - before the first sync the clock stays what the boot
 * left it, and every step is a logged line with its offset.
 *
 * Facts (published on transition, logd.disk-style, so absence reads
 * unknown): time.synced 0/1, time.offset_ms, time.source, time.stratum,
 * time.epoch_ms. After the first sync the ledger timestamps become real and
 * the health plane's retention audit stops answering UNKNOWN.
 */
#define _GNU_SOURCE
#include "time_core.h"
#include "lg_ipc.h"
#include "lg_json.h"
#include "lg_util.h"

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STATE_READ_CAP (256 * 1024)
#define SERVERS_MAX 4
#define SERVER_NAME_MAX 64

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--servers-file PATH] [--state-dir DIR] [--state-socket PATH]\n"
            "          [--interval-ms N] [--retry-ms N] [--timeout-ms N] [--port N]\n"
            "          [--once] [--version]\n"
            "  SNTP client: asks a server when the bearer is up, steps the clock\n"
            "  on a validated answer, publishes time.* facts.\n",
            argv0);
}

struct timed_cfg {
    const char *servers_file;
    const char *state_dir;
    const char *state_socket;
    const char *log_socket;
    unsigned long long interval_ms;
    unsigned long long retry_ms;
    unsigned long long timeout_ms;
    int port;
    int once;
    char servers[SERVERS_MAX][SERVER_NAME_MAX];
    int server_count;
};

/* How long to wait before the next query.
 *
 * A synced clock re-asks on the operator's cadence (64 s by default): the
 * service is fine and there is nothing to hurry. A box with no clock has no
 * time at all, and its bearer comes up about a minute into the boot - so
 * waiting a whole cadence after the bearer's facts appear costs a minute of
 * boot for nothing. Measured 2026-11-19: the query at 67 s found no bearer, the
 * next at 131 s set the clock, and the drill's accept then waited one cadence
 * plus one dwell for the row to say so.
 *
 * Before the first sync, try at retry_ms and double the wait per failed query,
 * never past the steady cadence: a box that wants its clock soon must not
 * hammer a server it cannot reach. A bearer that is not up is not a failed
 * query - the gate below reads a fact, it sends nothing. */
static unsigned long long retry_gap(const struct timed_cfg *cfg, int have_sync, int fails)
{
    unsigned long long gap = cfg->retry_ms;

    if (have_sync) {
        return cfg->interval_ms;
    }
    for (int i = 0; i < fails && i < 3; i++) {
        gap *= 2;
    }
    return gap < cfg->interval_ms ? gap : cfg->interval_ms;
}

/* The bearer gate: ask only when the modem says it is registered (home or
 * roaming: modem.registered) and the data interface came up - a query with
 * no route only burns battery and, worse, can look like a server failure. */
static int bearer_up(const char *state_dir, char *body)
{
    char path[512];
    char err[96];
    struct lg_json *root;
    const struct lg_json *facts;
    const char *reg;
    const char *difu;
    int up = 0;

    if (lg_path_join(path, sizeof(path), state_dir, "state.json") != 0) {
        return 0;
    }
    if (lg_read_file(path, body, STATE_READ_CAP, NULL) != 0) {
        return 0;
    }
    root = lg_json_parse(body, err, sizeof(err));
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        return 0;
    }
    facts = lg_json_obj_get(root, "facts");
    if (facts != NULL && facts->type == LG_JSON_OBJ) {
        reg = lg_json_str(lg_json_obj_get(facts, "modem.registered"));
        difu = lg_json_str(lg_json_obj_get(facts, "modem.data_if_up"));
        up = (reg != NULL && strcmp(reg, "1") == 0 && difu != NULL && difu[0] == '1');
    }
    lg_json_free(root);
    return up;
}

/* One exchange. Returns 0 and fills ans/offset on success, -1 on failure
 * (reason logged by the caller). */
static int ask_server(const char *host, int port, unsigned long long timeout_ms,
                      struct v5_ntp_answer *ans, const char **detail)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char port_text[8];
    uint8_t req[V5_NTP_PACKET];
    uint8_t rsp[V5_NTP_PACKET];
    long long t1, t4;
    int fd = -1;
    int rc = -1;
    const char *why = "no route";

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(port_text, sizeof(port_text), "%d", port);
    if (getaddrinfo(host, port_text, &hints, &res) != 0 || res == NULL) {
        *detail = "resolve";
        return -1;
    }
    for (ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, 0);
        if (fd >= 0) {
            break;
        }
    }
    if (fd < 0) {
        *detail = "socket";
        freeaddrinfo(res);
        return -1;
    }
    v5_ntp_request(req);
    t1 = lg_now_ms();
    /* The offset bound exists to reject a wrong answer against a clock we
     * trust. A 1970 boot clock makes every honest answer look decades off,
     * so while the local clock is unsane the bound is the century and the
     * answer's own sane timestamps are the gate; once the clock is real,
     * a 10-year offset means the answer is wrong, not the clock. */
    {
        long long bound = v5_time_epoch_sane(t1)
                              ? 10LL * 365 * 24 * 3600 * 1000
                              : 100LL * 365 * 24 * 3600 * 1000;
        if (sendto(fd, req, sizeof(req), 0, ai->ai_addr, ai->ai_addrlen) != (ssize_t)sizeof(req)) {
            *detail = "send";
        } else {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            if (poll(&pfd, 1, (int)timeout_ms) > 0 && (pfd.revents & POLLIN)) {
                ssize_t n = recv(fd, rsp, sizeof(rsp), 0);
                t4 = lg_now_ms();
                if (n > 0 &&
                    v5_ntp_parse(rsp, (size_t)n, t1, t4, bound, ans, &why) == 0) {
                    rc = 0;
                } else {
                    *detail = n <= 0 ? "recv" : why;
                }
            } else {
                *detail = "timeout";
            }
        }
    }
    close(fd);
    freeaddrinfo(res);
    return rc;
}

static void publish(struct timed_cfg *cfg, int synced, long long offset_ms,
                    const char *source, int stratum, long long epoch_ms)
{
    char off[32];
    char str[8];
    char ep[32];
    const char *keys[5];
    const char *vals[5];

    if (cfg->state_socket == NULL || cfg->state_socket[0] == '\0') {
        return;
    }
    snprintf(off, sizeof(off), "%lld", offset_ms);
    snprintf(str, sizeof(str), "%d", stratum);
    snprintf(ep, sizeof(ep), "%lld", epoch_ms);
    keys[0] = "time.synced";
    vals[0] = synced ? "1" : "0";
    keys[1] = "time.offset_ms";
    vals[1] = off;
    keys[2] = "time.source";
    vals[2] = source;
    keys[3] = "time.stratum";
    vals[3] = str;
    keys[4] = "time.epoch_ms";
    vals[4] = ep;
    (void)lg_state_push_many(cfg->state_socket, keys, vals, 5, 400);
}

static int load_servers(struct timed_cfg *cfg)
{
    char *body;
    size_t len;
    char *line;
    char *next;

    if (cfg->servers_file == NULL || cfg->servers_file[0] == '\0') {
        return -1;
    }
    body = malloc(4096);
    if (body == NULL) {
        return -1;
    }
    if (lg_read_file(cfg->servers_file, body, 4096, &len) != 0) {
        free(body);
        return -1;
    }
    body[len < 4096 ? len : 4095] = '\0';
    cfg->server_count = 0;
    for (line = body; line != NULL && cfg->server_count < SERVERS_MAX; line = next) {
        char *nl = strchr(line, '\n');
        next = nl != NULL ? nl + 1 : NULL;
        if (nl != NULL) {
            *nl = '\0';
        }
        while (*line == ' ' || *line == '\t') {
            line++;
        }
        if (*line == '\0' || *line == '#') {
            continue;
        }
        snprintf(cfg->servers[cfg->server_count], SERVER_NAME_MAX, "%s", line);
        cfg->server_count++;
    }
    free(body);
    return cfg->server_count > 0 ? 0 : -1;
}

int main(int argc, char **argv)
{
    struct timed_cfg cfg;
    struct sigaction sa;
    char *body;
    int have_sync = 0;
    int fails = 0;
    int next_server = 0;
    unsigned long long last_try = 0;
    long long last_offset = 0;
    int last_synced = -1;

    memset(&cfg, 0, sizeof(cfg));
    cfg.servers_file = "/etc/v5/time/servers.conf";
    cfg.state_dir = "/run/v5";
    cfg.state_socket = "/run/v5/state.sock";
    cfg.log_socket = "/run/v5/log.sock";
    cfg.interval_ms = 64000;
    cfg.retry_ms = 10000;
    cfg.timeout_ms = 2500;
    cfg.port = 123;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--servers-file") == 0 && i + 1 < argc) {
            cfg.servers_file = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            cfg.state_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            cfg.state_socket = argv[++i];
        } else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc) {
            cfg.log_socket = argv[++i];
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &cfg.interval_ms) != 0 || cfg.interval_ms < 4000 ||
                cfg.interval_ms > 3600000) {
                fprintf(stderr, "v5timed: invalid --interval-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--retry-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &cfg.retry_ms) != 0 || cfg.retry_ms < 500 ||
                cfg.retry_ms > 60000) {
                fprintf(stderr, "v5timed: invalid --retry-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &cfg.timeout_ms) != 0 || cfg.timeout_ms < 500 ||
                cfg.timeout_ms > 30000) {
                fprintf(stderr, "v5timed: invalid --timeout-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            cfg.port = atoi(argv[++i]);
            if (cfg.port <= 0 || cfg.port > 65535) {
                fprintf(stderr, "v5timed: invalid --port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--once") == 0) {
            cfg.once = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("v5timed 0.1.0 (sntp)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5timed: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (cfg.retry_ms > cfg.interval_ms) {
        cfg.retry_ms = cfg.interval_ms;
    }
    if (load_servers(&cfg) != 0) {
        fprintf(stderr, "v5timed: no servers in %s\n", cfg.servers_file);
        return 1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    body = malloc(STATE_READ_CAP);
    if (body == NULL) {
        return 1;
    }
    printf("v5timed: servers=%d interval=%llums timeout=%llums\n", cfg.server_count,
           cfg.interval_ms, cfg.timeout_ms);
    fflush(stdout);

    while (!stop_requested) {
        unsigned long long now = lg_mono_ms();
        struct v5_ntp_answer ans;

        if (last_try != 0 && now - last_try < retry_gap(&cfg, have_sync, fails)) {
            struct timespec req = {0, 100 * 1000 * 1000};
            nanosleep(&req, NULL);
            continue;
        }
        last_try = now;

        if (!bearer_up(cfg.state_dir, body)) {
            if (cfg.once) {
                fprintf(stderr, "v5timed: bearer down; no query\n");
                break;
            }
            continue;
        }
        {
            const char *host = cfg.servers[next_server % cfg.server_count];
            const char *detail = "none";
            next_server++;

            if (ask_server(host, cfg.port, cfg.timeout_ms, &ans, &detail) == 0) {
                fails = 0;
                last_offset = ans.offset_ms;
                if (v5_time_should_step(have_sync, ans.offset_ms, 500)) {
                    struct timespec ts;
                    long long target = ans.offset_ms + (long long)lg_now_ms();
                    ts.tv_sec = target / 1000;
                    ts.tv_nsec = (target % 1000) * 1000000;
                    if (clock_settime(CLOCK_REALTIME, &ts) == 0) {
                        char msg[128];
                        have_sync = 1;
                        snprintf(msg, sizeof(msg),
                                 "time stepped via %s offset=%lldms stratum=%d", host,
                                 ans.offset_ms, ans.stratum);
                        (void)lg_log_line(cfg.log_socket, "v5timed", "info", msg, 400);
                    } else {
                        char msg[128];
                        snprintf(msg, sizeof(msg), "time step failed errno=%d", errno);
                        (void)lg_log_line(cfg.log_socket, "v5timed", "error", msg, 400);
                    }
                }
                if (!have_sync && v5_time_synced(ans.offset_ms, 2000)) {
                    have_sync = 1; /* a small offset still proves the clock */
                }
                last_synced = 1;
                publish(&cfg, 1, ans.offset_ms, host, ans.stratum,
                        (long long)lg_now_ms());
            } else {
                fails++;
                /* A failed attempt is worth one line: which stage failed is
                 * the difference between "no route", "no server" and "bad
                 * answer", and none of them is visible any other way. */
                if (cfg.once || fails <= 1 || fails % 8 == 0) {
                    fprintf(stderr, "v5timed: query failed via %s: %s\n", host, detail);
                }
                /* Three consecutive failures is a lost service, not a lost
                 * packet: the fact has to say so or a consumer keeps
                 * trusting a dead clock. */
                if (have_sync && fails >= 3 && last_synced != 0) {
                    last_synced = 0;
                    publish(&cfg, 0, last_offset, host, 0, (long long)lg_now_ms());
                    (void)lg_log_line(cfg.log_socket, "v5timed", "warn",
                                      "time service lost after 3 failures", 400);
                }
            }
        }
        if (cfg.once) {
            break;
        }
    }
    free(body);
    return 0;
}
