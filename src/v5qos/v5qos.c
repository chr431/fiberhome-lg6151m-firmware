/* v5qos - the egress shaping owner: one document, tc, and the kernel's answer.
 *
 * Why this daemon exists: docs/reference/capability-inventory.md row 39. The
 * kernel has carried HTB and fq_codel since the first V5 build and iproute2's
 * tc has been in the image since alpha.29, but nothing read a limit, nothing
 * rendered one, and nothing noticed when the kernel stopped agreeing with it -
 * which is the same failure port-surface.md F4 found on the firewall. So the
 * shape is v5fw's: a cadence, the tool's own read-back, one fact, and a bounded
 * repair - plus the whole answer as a file, because the fact's value is bounded
 * to 192 bytes (v5state.h) and a per-device verdict does not fit in it.
 *
 * What it writes: queue disciplines only. Addresses, routes, links and rules
 * stay v5netd's (ADR-0007); tc is exec'd because it is the canonical encoder for
 * qdisc/class messages exactly as nft is for the ruleset (v5nft execs nft for
 * the same reason: the encoder is not the decision).
 *
 * What it never does: publish a verdict it did not read. An unparsable answer
 * publishes nothing, so the row goes stale and reads unknown - the truth - and
 * never a fake ok.
 */
#define _GNU_SOURCE
#include "qos_core.h"
#include "lg_ipc.h"
#include "lg_json.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define QOS_JSON_MAX 8192
#define QOS_OUT_MAX 4096
/* The longest line qos_render can produce - a class with rate, ceil, burst,
 * cburst and quantum is nineteen words - and a command carried through the split
 * below is either whole or refused: a truncated "filter add ... matchall
 * action mirred egress redirect dev ifb0" is a filter with no action, which the
 * kernel accepts and which redirects nothing. Measured on the box 2026-11-20:
 * with a cap of 12 the daemon sent exactly that, the redirect never existed, and
 * every verdict still read plausible. */
#define QOS_MAX_ARGS 32
/* Every named device, plus the one stage the aggregate shape adds, plus the
 * synthetic verdict that names a default route the document does not list. */
#define QOS_PLAN_MAX (QOS_MAX_DEVS + 2)

struct dev_status {
    struct qos_dev dev;
    struct qos_verdict verdict;
    int applied;
};

struct pass_result {
    int parsed;
    size_t ndevs;
    struct dev_status devs[QOS_PLAN_MAX];
    size_t applied;
    int ok;            /* 1 when every device already says what the document says */
    int judged;        /* 1 when at least one device answered; 0 = publish nothing */
    char uplink[IF_NAMESIZE]; /* the path this pass judged (aggregate mode) */
};

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s <command> [options]\n"
            "commands:\n"
            "  check    validate the document and print the commands it renders\n"
            "  apply    make the kernel match the document (one pass)\n"
            "  status   print what the kernel says about every device (no writes)\n"
            "  run      daemon: apply, keep converged, publish net.qos_ok\n"
            "  version  print the version\n"
            "options:\n"
            "  --config PATH              the shipped document (default /etc/v5/net/qos.json)\n"
            "  --user-config PATH         the operator's copy, preferred when it exists\n"
            "                             (default /data/v5/etc/qos.json; empty disables)\n"
            "  --tc PATH                  tc binary (default /sbin/tc)\n"
            "  --route-file PATH          the route table \"uplink\":\"auto\" reads\n"
            "                             (default /proc/net/route)\n"
            "  --state-file PATH          the per-device answer this pass read, for\n"
            "                             the GUI (default /run/v5/qos.json; empty off)\n"
            "  --state-socket PATH        v5state socket (default /run/v5/state.sock)\n"
            "  --interval-ms MS           cadence (default 15000)\n"
            "  --min-reapply-ms MS        gap between repairs (default 5000)\n"
            "  --max-reapplies-per-hour N repair ceiling (default 60)\n"
            "  --once                     one pass, then exit (run)\n"
            "  --dry-run                  print the commands, run none (apply)\n",
            argv0);
}

/* tc's one-line form separates records with \r, and this daemon needs all of
 * them (the root qdisc and the AQM leaf are two records of one read). The
 * shared lg_spawn_capture_rc stops at the first line break by design - its
 * callers judge one-line JSON - so this is the same fork/exec/read without that
 * truncation, bounded by |outsz|. */
static int run_capture(const char *const *argv, char *out, size_t outsz, int *rc)
{
    int fds[2];
    pid_t pid;
    size_t used = 0;
    int status = 0;

    if (rc != NULL) {
        *rc = -1;
    }
    out[0] = '\0';
    if (pipe(fds) != 0) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        (void)close(fds[0]);
        (void)close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        (void)close(fds[0]);
        (void)dup2(fds[1], STDOUT_FILENO);
        (void)close(fds[1]);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    (void)close(fds[1]);
    for (;;) {
        ssize_t n;

        if (used + 1 >= outsz) {
            break;
        }
        n = read(fds[0], out + used, outsz - used - 1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
    }
    (void)close(fds[0]);
    out[used] = '\0';
    (void)waitpid(pid, &status, 0);
    if (rc != NULL) {
        if (WIFEXITED(status)) {
            *rc = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            *rc = 128 + WTERMSIG(status);
        }
    }
    return 0;
}

static int run_tc(const char *tc, char *const extra[], char *out, size_t outsz, int *rc)
{
    const char *argv[QOS_MAX_ARGS + 4];
    size_t n = 0;

    argv[n++] = tc;
    for (size_t i = 0; extra[i] != NULL && n < QOS_MAX_ARGS + 3; i++) {
        argv[n++] = extra[i];
    }
    argv[n] = NULL;
    return run_capture(argv, out, outsz, rc);
}

static void note_line(const char *fmt, ...);

/* Run one rendered command line: the first token is the verb, the rest are the
 * arguments. tc's words never contain a space, so a split is exact. */
static int run_rendered(const char *tc, const char *line, char *out, size_t outsz, int *rc)
{
    char buf[1024];
    char *extra[QOS_MAX_ARGS];
    size_t n = 0;
    size_t len = strlen(line);
    char *p;

    if (len >= sizeof(buf)) {
        return -1;
    }
    memcpy(buf, line, len + 1);
    p = buf;
    while (*p != '\0') {
        while (*p == ' ') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (n >= QOS_MAX_ARGS - 1) {
            note_line("v5qos: a rendered line has more than %d words; refusing to "
                      "send a truncated command\n", QOS_MAX_ARGS - 1);
            return -1;
        }
        extra[n++] = p;
        while (*p != '\0' && *p != ' ') {
            p++;
        }
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
    }
    extra[n] = NULL;
    if (n == 0) {
        return -1;
    }
    return run_tc(tc, extra, out, outsz, rc);
}

static int tc_available(const char *tc)
{
    return access(tc, X_OK) == 0;
}

static void note_line(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

/* The uplink this pass judges: "auto" reads the default route out of the route
 * table (the table the arbiter installs into, ADR-0020), anything else is the
 * document's own name. Returns 0 when an "auto" document cannot read the table,
 * and then nothing may be published: the path is unknown, not absent. */
static int resolve_uplink(const struct qos_model *m, const char *route_file, char *out,
                          size_t outsz)
{
    char routes[8192];
    size_t len = 0;
    int rc;

    if (out != NULL && outsz > 0) {
        out[0] = '\0';
    }
    if (m->mode != QOS_MODE_AGGREGATE) {
        return 1;
    }
    if (strcmp(m->uplink, "auto") != 0) {
        snprintf(out, outsz, "%s", m->uplink);
        return 1;
    }
    if (lg_read_file(route_file, routes, sizeof(routes), &len) != 0) {
        return 0;
    }
    rc = qos_default_dev(routes, out, outsz);
    return rc >= 0 ? 1 : 0;
}

/* Is the aggregate stage administratively up? /sys/class/net/<dev>/flags bit 0
 * is IFF_UP, which needs no netlink and no privilege: an ifb that is down never
 * starts the tasklet that re-injects what it shaped, so a queue on it delays
 * packets that are then dropped. |present| says whether the device exists. */
static int stage_up_state(const char *stage, int *present)
{
    char path[128];
    char text[32];
    size_t len = 0;

    *present = if_nametoindex(stage) != 0;
    if (!*present) {
        return 0;
    }
    snprintf(path, sizeof(path), "/sys/class/net/%s/flags", stage);
    if (lg_read_file(path, text, sizeof(text), &len) != 0) {
        return 0;
    }
    return (strtoul(text, NULL, 16) & 0x1UL) != 0;
}

/* One entry of the plan, judged from what tc says about it. The aggregate
 * uplink has two halves - the egress shaper and the ingress redirect - and this
 * is where they become one verdict: an egress shaper that is right while the
 * redirect is missing would otherwise read as shaped on a box whose download is
 * not limited at all. */
static struct qos_verdict judge_entry(const struct qos_model *m, const char *tc,
                                      const struct qos_dev *d, int present, int stage_up)
{
    char qd[QOS_OUT_MAX] = "";
    char cd[QOS_OUT_MAX] = "";
    struct qos_verdict v;
    int rc = 0;

    if (present) {
        char *qargs[] = { "-o", "qdisc", "show", "dev", (char *)d->name, NULL };
        char *cargs[] = { "-o", "class", "show", "dev", (char *)d->name, NULL };

        if (run_tc(tc, qargs, qd, sizeof(qd), &rc) != 0 || rc != 0) {
            qd[0] = '\0';
        }
        if (run_tc(tc, cargs, cd, sizeof(cd), &rc) != 0 || rc != 0) {
            cd[0] = '\0';
        }
    }
    v = qos_judge(qd, cd, d->rate_kbit, present);
    if (d->mirror && present) {
        char fd[QOS_OUT_MAX] = "";
        char *fargs[] = { "-o", "filter", "show", "dev", (char *)d->name,
                          "parent", "ffff:", NULL };
        struct qos_verdict mv;

        if (run_tc(tc, fargs, fd, sizeof(fd), &rc) != 0) {
            fd[0] = '\0';
        }
        mv = qos_judge_mirror(qd, fd, m->stage, stage_up, 1);
        v = qos_mirror_verdict(v, mv);
    } else if (d->role == QOS_ROLE_STAGE && d->rate_kbit > 0 && present && !stage_up) {
        v.state = QOS_NO_DEVICE;
        v.code = "stage-down";
    }
    return v;
}

/* Every command that makes one entry true, in one buffer. In aggregate mode a
 * WAN candidate carries two things: its egress shaper (or the removal of one)
 * and the ingress redirect (or the removal of one). */
static int render_entry(const struct qos_model *m, const struct qos_dev *d, char *out,
                        size_t outsz)
{
    char part[QOS_RENDER_MAX];
    int lines;
    int extra;

    lines = qos_render(m, d->name, d->rate_kbit, out, outsz);
    if (lines < 0) {
        return -1;
    }
    if (m->mode == QOS_MODE_AGGREGATE && d->role == QOS_ROLE_WAN) {
        extra = qos_render_mirror(d->name, m->stage, d->mirror, part, sizeof(part));
        if (extra < 0 || strlen(out) + strlen(part) + 1 > outsz) {
            return -1;
        }
        strcat(out, part);
        lines += extra;
    }
    return lines;
}

/* One pass over the document's devices: read, judge, and (when asked) repair.
 * Pure I/O around the core, so every decision here is qos_core's and testable. */
static int one_pass(struct qos_model *m, const char *tc, const char *route_file, int do_apply,
                    int dry_run, long long *last_apply, long long min_reapply_ms,
                    int *applied_in_hour, long long *hour_start, int max_per_hour,
                    struct pass_result *res)
{
    struct qos_dev plan[QOS_PLAN_MAX];
    char uplink[IF_NAMESIZE] = "";
    size_t n;
    int have_tc = tc_available(tc);
    int stage_up = 0;
    int path_unlisted = 0;
    int pass_applied = 0;

    memset(res, 0, sizeof(*res));
    res->parsed = 1;
    res->ok = 1;
    if (m->mode == QOS_MODE_AGGREGATE) {
        int known = 0;
        int stage_present = 0;

        if (!resolve_uplink(m, route_file, uplink, sizeof(uplink))) {
            return 0; /* the path is unknown, so nothing may be published */
        }
        for (size_t i = 0; i < m->ndevs; i++) {
            if (m->devs[i].role == QOS_ROLE_WAN && strcmp(m->devs[i].name, uplink) == 0) {
                known = 1;
            }
        }
        if (uplink[0] != '\0' && !known) {
            /* The default route left through a device the document does not
             * list: the limit cannot be placed there, and a green fact about an
             * unlimited box is worse than a red one that says why. */
            path_unlisted = 1;
        }
        stage_up = stage_up_state(m->stage, &stage_present);
        n = qos_plan_agg(m, path_unlisted ? "" : uplink, plan, QOS_PLAN_MAX);
        snprintf(res->uplink, sizeof(res->uplink), "%s", uplink);
    } else {
        n = qos_plan(m, plan, QOS_PLAN_MAX);
    }
    for (size_t i = 0; i < n; i++) {
        struct dev_status *d = &res->devs[res->ndevs];
        char out[QOS_OUT_MAX] = "";
        char rendered[QOS_RENDER_MAX] = "";
        int present = if_nametoindex(plan[i].name) != 0;

        d->dev = plan[i];
        if (!have_tc) {
            d->verdict.state = QOS_NO_TC;
            d->verdict.code = "no-tc";
            d->verdict.have_kbit = -1;
            res->ndevs++;
            res->ok = 0;
            continue;
        }
        d->verdict = judge_entry(m, tc, &plan[i], present, stage_up);
        if (d->verdict.state == QOS_UNJUDGED) {
            /* The tool answered with nothing this daemon could read: publish
             * nothing rather than a verdict the answer does not support. */
            res->ndevs++;
            res->ok = 0;
            continue;
        }
        res->judged = 1;
        if (do_apply && qos_repairable(d->verdict)) {
            long long now = (long long)lg_now_ms();

            if (hour_start != NULL && (*hour_start == 0 || now - *hour_start > 3600000)) {
                *hour_start = now;
                if (applied_in_hour != NULL) {
                    *applied_in_hour = 0;
                }
            }
            /* The gap is between *passes*, not between the objects of one pass:
             * a plan with an uplink and a stage needs both repaired, and holding
             * the second behind the first's 5 s would leave the aggregate half
             * installed for a tick (measured 2026-11-20: the stage read "missing"
             * 20 s after the document landed). The hourly ceiling still bounds
             * the churn, and a failure still waits out the next gap. */
            if (qos_may_reapply(d->verdict, now,
                                pass_applied ? 0 : (last_apply != NULL ? *last_apply : 0),
                                min_reapply_ms,
                                applied_in_hour != NULL ? *applied_in_hour : 0,
                                max_per_hour)) {
                int lines = render_entry(m, &d->dev, rendered, sizeof(rendered));

                if (lines < 0) {
                    note_line("v5qos: %s: the commands did not render\n", d->dev.name);
                } else {
                    char *line = rendered;

                    d->applied = 1;
                    res->applied++;
                    for (int k = 0; k < lines; k++) {
                        char *nl = strchr(line, '\n');
                        if (nl != NULL) {
                            *nl = '\0';
                        }
                        if (dry_run) {
                            note_line("v5qos: dry-run: tc %s\n", line);
                        } else {
                            int lrc = 0;
                            int sres = run_rendered(tc, line, out, sizeof(out), &lrc);
                            /* tc's exit status is a footnote: the verdict is the
                             * kernel's state, read back below. A device that
                             * cannot be shaped is caught there, not here. */
                            (void)sres;
                            (void)lrc;
                        }
                        if (nl == NULL) {
                            break;
                        }
                        line = nl + 1;
                    }
                    pass_applied = 1;
                    if (last_apply != NULL) {
                        *last_apply = now;
                    }
                    if (applied_in_hour != NULL) {
                        (*applied_in_hour)++;
                    }
                    if (!dry_run) {
                        /* One immediate re-read: the fact must carry the outcome
                         * of the repair, not the drift that caused it. */
                        d->verdict = judge_entry(m, tc, &d->dev, present, stage_up);
                    }
                }
            }
        }
        if (!qos_ok(d->verdict)) {
            res->ok = 0;
        }
        res->ndevs++;
    }
    if (path_unlisted && res->ndevs < QOS_PLAN_MAX) {
        struct dev_status *d = &res->devs[res->ndevs];

        memset(d, 0, sizeof(*d));
        snprintf(d->dev.name, sizeof(d->dev.name), "%s", uplink);
        d->dev.role = QOS_ROLE_WAN;
        d->verdict.state = QOS_NO_UPLINK;
        d->verdict.code = "path-unlisted";
        d->verdict.have_kbit = -1;
        res->ndevs++;
        res->judged = 1;
        res->ok = 0;
    }
    if (res->ndevs == 0) {
        res->ok = res->parsed;
    }
    return 0;
}

static const char *role_word(enum qos_role role)
{
    if (role == QOS_ROLE_WAN) {
        return "wan";
    }
    if (role == QOS_ROLE_STAGE) {
        return "stage";
    }
    return "lan";
}

static int status_json(const struct qos_model *m, const char *config,
                       const struct pass_result *res, char *out, size_t outsz)
{
    struct lg_buf b;

    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":\"v5.qos.status.v1\",\"version\":1,\"config\":");
    lg_buf_put_json_string(&b, config);
    lg_buf_puts(&b, ",\"enabled\":");
    lg_buf_puts(&b, m->enabled ? "true" : "false");
    lg_buf_puts(&b, ",\"mode\":");
    lg_buf_put_json_string(&b, m->mode == QOS_MODE_AGGREGATE ? "aggregate" : "per-device");
    lg_buf_puts(&b, ",\"uplink\":");
    lg_buf_put_json_string(&b, res->uplink);
    lg_buf_puts(&b, ",\"stage\":");
    lg_buf_put_json_string(&b, m->stage);
    lg_buf_puts(&b, ",\"upload_kbit\":");
    lg_buf_putf(&b, "%llu", m->upload_kbit);
    lg_buf_puts(&b, ",\"download_kbit\":");
    lg_buf_putf(&b, "%llu", m->download_kbit);
    lg_buf_puts(&b, ",\"devices\":[");
    for (size_t i = 0; i < res->ndevs; i++) {
        const struct dev_status *d = &res->devs[i];

        if (i > 0) {
            lg_buf_putc(&b, ',');
        }
        lg_buf_puts(&b, "{\"dev\":");
        lg_buf_put_json_string(&b, d->dev.name);
        lg_buf_puts(&b, ",\"role\":");
        lg_buf_put_json_string(&b, role_word(d->dev.role));
        lg_buf_puts(&b, ",\"mirror\":");
        lg_buf_puts(&b, d->dev.mirror ? "true" : "false");
        lg_buf_puts(&b, ",\"want_kbit\":");
        lg_buf_putf(&b, "%llu", d->dev.rate_kbit);
        lg_buf_puts(&b, ",\"state\":");
        lg_buf_put_json_string(&b, qos_state_word(d->verdict.state));
        lg_buf_puts(&b, ",\"code\":");
        lg_buf_put_json_string(&b, d->verdict.code);
        lg_buf_puts(&b, ",\"have_kbit\":");
        lg_buf_putf(&b, "%lld", d->verdict.have_kbit);
        lg_buf_puts(&b, ",\"ok\":");
        lg_buf_puts(&b, qos_ok(d->verdict) ? "true" : "false");
        lg_buf_puts(&b, ",\"applied\":");
        lg_buf_puts(&b, d->applied ? "true" : "false");
        lg_buf_puts(&b, "}");
    }
    lg_buf_puts(&b, "],\"ok\":");
    lg_buf_puts(&b, res->ok ? "true" : "false");
    lg_buf_puts(&b, ",\"judged\":");
    lg_buf_puts(&b, res->judged ? "true" : "false");
    lg_buf_puts(&b, ",\"applied\":");
    lg_buf_putf(&b, "%zu", res->applied);
    lg_buf_puts(&b, "}");
    if (b.failed || b.len + 1 > outsz) {
        lg_buf_free(&b);
        if (outsz > 0) {
            out[0] = '\0';
        }
        return -1;
    }
    memcpy(out, b.data, b.len);
    out[b.len] = '\0';
    lg_buf_free(&b);
    return 0;
}

static int check_json(const struct qos_model *m, const char *route_file, char *out,
                      size_t outsz)
{
    struct lg_buf b;
    struct qos_dev plan[QOS_PLAN_MAX];
    char uplink[IF_NAMESIZE] = "";
    size_t n;

    (void)resolve_uplink(m, route_file, uplink, sizeof(uplink));
    n = m->mode == QOS_MODE_AGGREGATE ? qos_plan_agg(m, uplink, plan, QOS_PLAN_MAX)
                                      : qos_plan(m, plan, QOS_PLAN_MAX);
    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":\"v5.qos.check.v1\",\"version\":1,\"ok\":true,\"path\":");
    lg_buf_put_json_string(&b, uplink);
    lg_buf_puts(&b, ",\"model\":");
    {
        char model_json[QOS_JSON_MAX];

        if (qos_model_json(m, model_json, sizeof(model_json)) != 0) {
            lg_buf_free(&b);
            return -1;
        }
        lg_buf_puts(&b, model_json);
    }
    lg_buf_puts(&b, ",\"plan\":[");
    for (size_t i = 0; i < n; i++) {
        char rendered[QOS_RENDER_MAX];
        int lines = render_entry(m, &plan[i], rendered, sizeof(rendered));
        char *line = rendered;
        int first = 1;

        if (i > 0) {
            lg_buf_putc(&b, ',');
        }
        lg_buf_puts(&b, "{\"dev\":");
        lg_buf_put_json_string(&b, plan[i].name);
        lg_buf_puts(&b, ",\"role\":");
        lg_buf_put_json_string(&b, role_word(plan[i].role));
        lg_buf_puts(&b, ",\"mirror\":");
        lg_buf_puts(&b, plan[i].mirror ? "true" : "false");
        lg_buf_puts(&b, ",\"want_kbit\":");
        lg_buf_putf(&b, "%llu", plan[i].rate_kbit);
        lg_buf_puts(&b, ",\"commands\":[");
        for (int k = 0; k < lines; k++) {
            char *nl = strchr(line, '\n');

            if (nl != NULL) {
                *nl = '\0';
            }
            if (!first) {
                lg_buf_putc(&b, ',');
            }
            first = 0;
            lg_buf_put_json_string(&b, line);
            if (nl == NULL) {
                break;
            }
            line = nl + 1;
        }
        lg_buf_puts(&b, "]}");
    }
    lg_buf_puts(&b, "]}");
    if (b.failed || b.len + 1 > outsz) {
        lg_buf_free(&b);
        if (outsz > 0) {
            out[0] = '\0';
        }
        return -1;
    }
    memcpy(out, b.data, b.len);
    out[b.len] = '\0';
    lg_buf_free(&b);
    return 0;
}

/* The per-device answer, where a fact cannot carry it. A fact's value is
 * bounded to 192 bytes (v5state.h), and this document is three times that with
 * one device - so `net.qos` was never published at all (measured on dev.10
 * 2026-11-20: state.json carried net.qos_ok and no net.qos). The state plane
 * keeps the one-byte verdict; the whole answer is this file, written by whichever
 * process ran a pass (the daemon on its cadence, or one `apply`), and read by
 * the GUI as the owner's own document. A write that fails is said once, to
 * stderr, rather than every tick.
 *
 * The two writers are two processes of *this* binary, so a shared temp cannot
 * mix two formats; the shared atomic writer still gives the pid-suffixed temp,
 * the fsync and the directory fsync the hand-rolled copy here lacked (audit
 * A25/A28). */
static void write_state_file(const char *path, const char *json)
{
    static int warned;
    char dir[256];
    const char *slash;
    size_t n;

    if (path == NULL || path[0] == '\0') {
        return;
    }
    slash = strrchr(path, '/');
    if (slash != NULL && slash != path) {
        n = (size_t)(slash - path);
        if (n < sizeof(dir)) {
            memcpy(dir, path, n);
            dir[n] = '\0';
            (void)mkdir(dir, 0755);
        }
    }
    if (lg_atomic_write_path(path, json, strlen(json)) != 0 && !warned) {
        warned = 1;
        fprintf(stderr, "v5qos: cannot write %s: %s\n", path, strerror(errno));
    }
}

static void publish(const char *state_socket, const char *state_file,
                    const struct pass_result *res, const struct qos_model *m,
                    const char *config)
{
    char json[QOS_JSON_MAX];
    char ok[4];

    if (!res->judged || status_json(m, config, res, json, sizeof(json)) != 0) {
        return;
    }
    write_state_file(state_file, json);
    snprintf(ok, sizeof(ok), "%d", res->ok ? 1 : 0);
    (void)lg_state_push(state_socket, "net.qos_ok", ok, 400);
}

/* The document this pass judges: the operator's copy when it exists, else the
 * shipped model. A broken operator document is an error, never a silent
 * fallback - the box would then shape by a limit nobody asked for. */
static int load_document(struct qos_model *m, const char *config, const char *user,
                         const char **used)
{
    if (user != NULL && user[0] != '\0' && access(user, R_OK) == 0) {
        *used = user;
        return qos_parse_file(m, user);
    }
    *used = config;
    return qos_parse_file(m, config);
}

int main(int argc, char **argv)
{
    const char *command = "run";
    const char *config = "/etc/v5/net/qos.json";
    /* The operator's copy of the document, preferred when it exists - the same
     * shape S35lan uses for dhcp.json and wifi.env: the image ships a default
     * under the read-only rootfs, and a live box keeps its own under /data. */
    const char *user_config = "/data/v5/etc/qos.json";
    const char *tc = "/sbin/tc";
    const char *route_file = "/proc/net/route";
    const char *state_socket = "/run/v5/state.sock";
    /* The full answer as a file, because a fact value is 192 bytes and this
     * document is not. The GUI reads it; nothing else has to. */
    const char *state_file = "/run/v5/qos.json";
    unsigned long long interval_ms = 15000;
    unsigned long long min_reapply_ms = 5000;
    unsigned long long max_per_hour = 60;
    int once = 0;
    int dry_run = 0;
    int argi = 1;
    struct qos_model model;
    const char *used_config = config;
    struct sigaction sa;
    unsigned long long last_pass = 0;
    long long last_apply = 0;
    long long hour_start = 0;
    int applied_in_hour = 0;

    if (argc > 1 && argv[1][0] != '-') {
        command = argv[1];
        argi = 2;
    }
    for (int i = argi; i < argc; i++) {
        const char *a = argv[i];

        if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            config = argv[++i];
        } else if (strcmp(a, "--user-config") == 0 && i + 1 < argc) {
            user_config = argv[++i];
        } else if (strcmp(a, "--tc") == 0 && i + 1 < argc) {
            tc = argv[++i];
        } else if (strcmp(a, "--route-file") == 0 && i + 1 < argc) {
            route_file = argv[++i];
        } else if (strcmp(a, "--state-socket") == 0 && i + 1 < argc) {
            state_socket = argv[++i];
        } else if (strcmp(a, "--state-file") == 0 && i + 1 < argc) {
            state_file = argv[++i];
        } else if (strcmp(a, "--interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &interval_ms) != 0 || interval_ms < 2000 ||
                interval_ms > 3600000) {
                fprintf(stderr, "v5qos: invalid --interval-ms (2000..3600000)\n");
                return 2;
            }
        } else if (strcmp(a, "--min-reapply-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &min_reapply_ms) != 0 || min_reapply_ms < 1000) {
                fprintf(stderr, "v5qos: invalid --min-reapply-ms (>= 1000)\n");
                return 2;
            }
        } else if (strcmp(a, "--max-reapplies-per-hour") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &max_per_hour) != 0) {
                fprintf(stderr, "v5qos: invalid --max-reapplies-per-hour\n");
                return 2;
            }
        } else if (strcmp(a, "--once") == 0) {
            once = 1;
        } else if (strcmp(a, "--dry-run") == 0) {
            dry_run = 1;
        } else if (strcmp(a, "--version") == 0) {
            puts("v5qos 0.1.0 (egress shaping)");
            return 0;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5qos: unknown argument %s\n", a);
            return 2;
        }
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    /* version answers without a document: a probe asking what is installed on a
     * box whose document is missing must still get an answer. */
    if (strcmp(command, "version") == 0) {
        puts("v5qos 0.1.0 (egress shaping)");
        return 0;
    }
    if (load_document(&model, config, user_config, &used_config) != 0) {
        struct lg_buf b;

        lg_buf_init(&b);
        lg_buf_puts(&b, "{\"schema\":\"v5.qos.check.v1\",\"version\":1,\"ok\":false,\"error\":");
        lg_buf_put_json_string(&b, model.err);
        lg_buf_puts(&b, "}");
        printf("%s\n", lg_buf_cstr(&b));
        lg_buf_free(&b);
        fflush(stdout);
        return 2;
    }

    if (strcmp(command, "check") == 0) {
        char out[QOS_JSON_MAX];

        if (check_json(&model, route_file, out, sizeof(out)) != 0) {
            fprintf(stderr, "v5qos: check: the plan did not fit\n");
            return 1;
        }
        puts(out);
        return 0;
    }
    if (strcmp(command, "apply") == 0) {
        struct pass_result res;
        int rc;

        (void)one_pass(&model, tc, route_file, 1, dry_run, &last_apply,
                       (long long)min_reapply_ms, &applied_in_hour, &hour_start,
                       (int)max_per_hour, &res);
        {
            char out[QOS_JSON_MAX];

            if (status_json(&model, used_config, &res, out, sizeof(out)) == 0) {
                puts(out);
            }
        }
        publish(state_socket, state_file, &res, &model, used_config);
        rc = res.ok ? 0 : 1;
        return rc;
    }
    if (strcmp(command, "status") == 0) {
        struct pass_result res;
        char out[QOS_JSON_MAX];

        (void)one_pass(&model, tc, route_file, 0, 0, NULL, 0, NULL, NULL, 0, &res);
        if (status_json(&model, used_config, &res, out, sizeof(out)) != 0) {
            fprintf(stderr, "v5qos: status: the answer did not fit\n");
            return 1;
        }
        puts(out);
        return res.ok ? 0 : 1;
    }
    if (strcmp(command, "run") != 0) {
        fprintf(stderr, "v5qos: unknown command %s\n", command);
        usage(argv[0]);
        return 2;
    }

    printf("v5qos: config=%s tc=%s interval=%llums repair>=%llums max=%llu/h%s\n",
           config, tc, interval_ms, min_reapply_ms, max_per_hour,
           once ? " once" : "");
    fflush(stdout);
    for (;;) {
        struct pass_result res;
        unsigned long long now_mono = lg_mono_ms();
        const char *code = "n/a";

        if (last_pass != 0 && now_mono - last_pass < interval_ms) {
            struct timespec req = {0, 50 * 1000 * 1000};

            if (stop_requested) {
                break;
            }
            nanosleep(&req, NULL);
            continue;
        }
        last_pass = now_mono;
        /* Re-read the document before every pass: an operator's control (the
         * GUI) or a hand edit lands as a file, and the daemon must follow it
         * without a restart, exactly as v5netd follows its plan files. */
        {
            struct qos_model fresh;

            const char *fresh_path = used_config;

            if (load_document(&fresh, config, user_config, &fresh_path) == 0) {
                model = fresh;
                used_config = fresh_path;
            } else {
                fprintf(stderr, "v5qos: %s\n", fresh.err);
            }
        }
        (void)one_pass(&model, tc, route_file, 1, dry_run, &last_apply,
                       (long long)min_reapply_ms, &applied_in_hour, &hour_start,
                       (int)max_per_hour, &res);
        if (res.ndevs > 0) {
            code = res.devs[0].verdict.code;
        }
        if (!res.judged) {
            fprintf(stderr, "v5qos: unjudged (%s) - publishing nothing\n", code);
            if (once) {
                return 1;
            }
            continue;
        }
        publish(state_socket, state_file, &res, &model, used_config);
        if (res.applied > 0) {
            printf("v5qos: repaired %zu device(s), now %s\n", res.applied,
                   res.ok ? "converged" : "not converged");
            fflush(stdout);
        }
        if (once) {
            return res.ok ? 0 : 1;
        }
        if (stop_requested) {
            break;
        }
    }
    printf("v5qos: stopping\n");
    fflush(stdout);
    return 0;
}
