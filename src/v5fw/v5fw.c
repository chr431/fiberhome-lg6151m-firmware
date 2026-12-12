/* v5fw - the firewall control's schedule.
 *
 * S35lan applies the ruleset once, at boot, and only when both binaries are
 * there; nothing looks at the control again. port-surface.md F4: a box whose
 * apply failed reads `ok` on every health row while its wildcard-bound SSH
 * and DHCP sit open on the WAN, because no row looks. AGENTS.md 7: a gate
 * needs a schedule as much as a threshold does.
 *
 * So: every interval, run the same check a human runs - `v5nft status
 * --config ... --nft ...` - judge the answer in fw_core, publish
 * fw.ruleset_ok (1 when the running set IS the model), and when it drifted or
 * the table vanished, re-apply through the same v5nft that installed it.
 * The re-apply is behind a budget (gap + per-hour ceiling): a model that cannot
 * converge must not become a firewall-reload loop.
 *
 * Nothing is published when the answer does not parse: the row then goes
 * stale and reads unknown, which is the truth - not a fake zero.
 */
#define _GNU_SOURCE
#include "fw_core.h"
#include "lg_ipc.h"
#include "lg_util.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FW_STATUS_MAX 8192

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--config PATH] [--nft PATH] [--v5nft PATH]\n"
            "          [--state-socket PATH] [--interval-ms MS] [--once]\n"
            "          [--min-reapply-ms MS] [--max-reapplies-per-hour N]\n"
            "\n"
            "Runs v5nft status on a cadence, publishes fw.ruleset_ok, and\n"
            "re-applies a drifted ruleset behind a budget.\n",
            argv0);
}

/* One v5nft run. The exit status is NOT the verdict - status exits 1 when the
 * set has drifted, which is a judgement, not a failure; fw_core reads the JSON. */
static int run_v5nft(const char *bin, const char *verb, const char *config,
                     const char *nft, char *out, size_t cap, int *exit_code)
{
    const char *argv[7];

    argv[0] = bin;
    argv[1] = verb;
    argv[2] = "--config";
    argv[3] = config;
    argv[4] = "--nft";
    argv[5] = nft;
    argv[6] = NULL;
    return lg_spawn_capture_rc(argv, out, cap, exit_code);
}

int main(int argc, char **argv)
{
    const char *v5nft = "/usr/sbin/v5nft";
    const char *config = "/etc/v5/net/nft.json";
    const char *nft = "/usr/sbin/nft";
    const char *state_socket = "/run/v5/state.sock";
    unsigned long long interval_ms = 10000;
    unsigned long long min_reapply_ms = 120000;
    unsigned long long max_per_hour = 3;
    int once = 0;
    struct sigaction sa;
    unsigned long long last_pass = 0;
    long long last_apply = 0;
    long long hour_start = 0;
    unsigned long long applied_in_hour = 0;
    const char *last_code = NULL;
    char out[FW_STATUS_MAX];

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config = argv[++i];
        } else if (strcmp(argv[i], "--nft") == 0 && i + 1 < argc) {
            nft = argv[++i];
        } else if (strcmp(argv[i], "--v5nft") == 0 && i + 1 < argc) {
            v5nft = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            state_socket = argv[++i];
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &interval_ms) != 0 || interval_ms < 2000 ||
                interval_ms > 600000) {
                fprintf(stderr, "v5fw: invalid --interval-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--min-reapply-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &min_reapply_ms) != 0 || min_reapply_ms < 1000) {
                fprintf(stderr, "v5fw: invalid --min-reapply-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--max-reapplies-per-hour") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &max_per_hour) != 0) {
                fprintf(stderr, "v5fw: invalid --max-reapplies-per-hour\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--once") == 0) {
            once = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("v5fw 0.1.0 (firewall control)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5fw: unknown argument %s\n", argv[i]);
            return 2;
        }
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    printf("v5fw: config=%s nft=%s interval=%llums reapply>=%llums max=%llu/h%s\n",
           config, nft, interval_ms, min_reapply_ms, max_per_hour,
           once ? " once" : "");
    fflush(stdout);

    while (!stop_requested) {
        unsigned long long now_mono = lg_mono_ms();
        struct fw_verdict verdict;
        char text[8];

        if (last_pass != 0 && now_mono - last_pass < interval_ms) {
            struct timespec req = {0, 50 * 1000 * 1000};
            nanosleep(&req, NULL);
            continue;
        }
        last_pass = now_mono;

        /* v5nft status exits 1 to SAY "not converged" (its source maps
         * converged ? 0 : 1); measured on the box 2026-11-19, an injected
         * rule got exit 1 *with a valid body*, and the old spawn wrapper
         * turned that into "cannot run" - the daemon went blind exactly
         * when the drift it exists to repair was present. So: the body is
         * the verdict, the exit code is a footnote; only a spawn-level
         * failure (or an empty body) stops the tick, and an unparsable
         * body is UNJUDGED below, which publishes nothing. */
        {
            int st_rc = 0;

            if (run_v5nft(v5nft, "status", config, nft, out, sizeof(out),
                          &st_rc) != 0 || out[0] == '\0') {
                fprintf(stderr, "v5fw: cannot run %s (status exit %d)\n",
                        v5nft, st_rc);
                if (once) {
                    return 1;
                }
                continue;
            }
        }
        verdict = fw_judge(out);

        long long now_wall = (long long)lg_now_ms();
        if (hour_start == 0 || now_wall - hour_start > 3600000) {
            hour_start = now_wall;
            applied_in_hour = 0;
        }
        if (fw_may_reapply(verdict, now_wall, last_apply, (long long)min_reapply_ms,
                           (int)applied_in_hour, (int)max_per_hour)) {
            char apply_out[1024];
            int spawn_rc = 0;
            int apply_rc = 0;

            printf("v5fw: %s -> re-applying the model\n", verdict.code);
            fflush(stdout);
            spawn_rc = run_v5nft(v5nft, "apply", config, nft, apply_out,
                                 sizeof(apply_out), &apply_rc);
            last_apply = now_wall;
            applied_in_hour++;
            if (spawn_rc != 0 || apply_rc != 0) {
                fprintf(stderr, "v5fw: apply exited %d\n", apply_rc);
            }
            /* One immediate re-read, so the fact carries the outcome of the
             * repair rather than the drift that caused it. */
            {
                int st_rc = 0;

                if (run_v5nft(v5nft, "status", config, nft, out, sizeof(out),
                              &st_rc) == 0 && out[0] != '\0') {
                    verdict = fw_judge(out);
                }
            }
        }

        if (verdict.state == FW_UNJUDGED) {
            fprintf(stderr, "v5fw: unjudged (%s) - publishing nothing\n", verdict.code);
            if (once) {
                return 1;
            }
            continue;
        }
        snprintf(text, sizeof(text), "%d", fw_ok(verdict));
        (void)lg_state_push(state_socket, "fw.ruleset_ok", text, 400);
        if (last_code == NULL || strcmp(last_code, verdict.code) != 0) {
            printf("v5fw: ruleset %s (%s)\n", fw_ok(verdict) ? "ok" : "not ok",
                   verdict.code);
            fflush(stdout);
            last_code = verdict.code;
        }
        if (once) {
            return fw_ok(verdict) ? 0 : 1;
        }
    }
    printf("v5fw: stopping\n");
    fflush(stdout);
    return 0;
}
