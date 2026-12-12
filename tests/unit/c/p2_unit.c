/* P2 service-plane unit tests (host only).
 *
 * Covers the pure logic: JSON, manifest parsing, exact argv identity, respawn
 * backoff, structured logs, state schema+serialization+migration, health
 * judgment and restart budget, and versioned configuration.
 */
#define _GNU_SOURCE
#include "lg_backoff.h"
#include "v5cfg.h"
#include "v5health.h"
#include "lg_ipc.h"
#include "lg_json.h"
#include "v5logd.h"
#include "lg_manifest.h"
#include "lg_proc.h"
#include "v5state.h"
#include "v5super.h"
#include "lg_util.h"
#include "snapshot.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks;
static int failures;

#define CHECK(cond) do { \
        checks++; \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

static int write_text(const char *path, const char *text)
{
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return -1;
    }
    fputs(text, fp);
    fclose(fp);
    return 0;
}

static int read_text(const char *path, char *buf, size_t cap)
{
    FILE *fp = fopen(path, "rb");
    size_t n;
    if (fp == NULL) {
        return -1;
    }
    n = fread(buf, 1, cap - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    return 0;
}

static void test_json(void)
{
    const char *doc = "{\"a\":1,\"b\":[true,null,\"x\\u00e9\"],\"c\":{\"d\":-2.5}}";
    char err[128];
    struct lg_json *root = lg_json_parse(doc, err, sizeof(err));
    struct lg_buf b;

    CHECK(root != NULL);
    CHECK(lg_json_get_int(root, "a", -1) == 1);
    CHECK(lg_json_len(lg_json_obj_get(root, "b")) == 3);
    CHECK(strcmp(lg_json_str(lg_json_at(lg_json_obj_get(root, "b"), 2)), "x\xc3\xa9") == 0);
    CHECK(lg_json_int(lg_json_obj_get_path(root, "c.d"), 0) == -2); /* -2.5 truncates */

    lg_buf_init(&b);
    CHECK(lg_json_serialize(root, &b) == 0);
    {
        struct lg_json *again = lg_json_parse(lg_buf_cstr(&b), err, sizeof(err));
        CHECK(again != NULL);
        CHECK(lg_json_get_int(again, "a", -1) == 1);
        lg_json_free(again);
    }
    lg_buf_free(&b);
    lg_json_free(root);

    CHECK(lg_json_parse("{\"a\":1,}", err, sizeof(err)) == NULL);
    CHECK(lg_json_parse("{}x", err, sizeof(err)) == NULL);
    CHECK(lg_json_parse("", err, sizeof(err)) == NULL);

    /* Audit A23: strtod accepts hex floats, inf and a trailing '.' - none
     * of them are JSON, and a control POST can put them in a document. */
    CHECK(lg_json_parse("{\"a\":0x10}", err, sizeof(err)) == NULL);
    CHECK(lg_json_parse("{\"a\":1.}", err, sizeof(err)) == NULL);
    CHECK(lg_json_parse("{\"a\":-0x10}", err, sizeof(err)) == NULL);
    CHECK(lg_json_parse("{\"a\":1.5e}", err, sizeof(err)) == NULL);
    {
        struct lg_json *exp = lg_json_parse("{\"a\":1.5e+2}", err, sizeof(err));
        CHECK(exp != NULL);
        if (exp != NULL) {
            CHECK(lg_json_obj_get(exp, "a")->num == 150.0);
            lg_json_free(exp);
        }
    }

    lg_buf_init(&b);
    CHECK(lg_buf_put_json_string(&b, "a\"b\n") == 0);
    CHECK(strcmp(lg_buf_cstr(&b), "\"a\\\"b\\n\"") == 0);
    lg_buf_free(&b);
}

static void test_manifest(void)
{
    const char *text =
        "# comment\n"
        "name = demo\n"
        "exec = /usr/sbin/v5demo\n"
        "args = --one /run/v5 --three\n"
        "respawn = on-failure\n"
        "backoff_base_ms = 150\n"
        "backoff_max_ms = 4000\n"
        "stable_ms = 1234\n"
        "stop_timeout_ms = 2500\n"
        "probe = socket:/run/v5/demo.sock\n"
        "depends = v5logd,v5state\n"
        "required = 0\n"
        "kill_group = 1\n";
    struct lg_service_spec spec;
    char err[220];
    struct lg_cmdline want;
    char dir[] = "/tmp/p2unit-manXXXXXX";
    char path[256];

    CHECK(lg_manifest_parse(text, "demo.svc", &spec, err, sizeof(err)) == 0);
    CHECK(strcmp(spec.name, "demo") == 0);
    CHECK(strcmp(spec.exec, "/usr/sbin/v5demo") == 0);
    CHECK(spec.argc == 3);
    CHECK(strcmp(spec.args[1], "/run/v5") == 0);
    CHECK(spec.respawn == LG_RESPAWN_ON_FAILURE);
    CHECK(spec.backoff_base_ms == 150 && spec.backoff_max_ms == 4000);
    CHECK(spec.stable_ms == 1234 && spec.stop_timeout_ms == 2500);
    CHECK(spec.ndepends == 2 && strcmp(spec.depends[1], "v5state") == 0);
    CHECK(spec.required == 0);
    CHECK(spec.kill_group == 1);
    CHECK(lg_service_is_socket_probe(&spec, path, sizeof(path)) == 1);
    CHECK(strcmp(path, "/run/v5/demo.sock") == 0);

    /* kill_group is a flag like required: absent is 0, and a value that is
     * neither 0 nor 1 fails the file instead of guessing. */
    {
        struct lg_service_spec plain;
        struct lg_service_spec twin;

        CHECK(lg_manifest_parse("name = x\nexec = /bin/true\n", "plain.svc", &plain, err,
                                sizeof(err)) == 0);
        CHECK(plain.kill_group == 0);
        CHECK(lg_manifest_parse("name = x\nexec = /bin/true\nkill_group = 2\n", "bad.svc", &plain,
                                err, sizeof(err)) == -1);
        CHECK(strstr(err, "kill_group must be 0 or 1") != NULL);
        /* a reload that changes the flag is a changed unit */
        twin = spec;
        twin.kill_group = 0;
        CHECK(lg_manifest_equal(&spec, &twin) == 0);
        twin.kill_group = 1;
        CHECK(lg_manifest_equal(&spec, &twin) == 1);
    }

    /* A8: the retired knob is not a key any more; naming it fails the file
     * rather than storing a number nothing reads. */
    {
        const char *dead =
            "name = demo\nexec = /usr/sbin/v5demo\nrestart_budget = 3\n";
        struct lg_service_spec bad;

        CHECK(lg_manifest_parse(dead, "dead.svc", &bad, err, sizeof(err)) == -1);
        CHECK(strstr(err, "unknown key 'restart_budget'") != NULL);
    }

    lg_service_cmdline(&spec, &want);
    CHECK(want.argc == 4);
    CHECK(strcmp(want.argv[0], "/usr/sbin/v5demo") == 0);
    CHECK(strcmp(want.argv[3], "--three") == 0);

    CHECK(lg_manifest_parse("name = x\nbogus = 1\n", "bad.svc", &spec, err, sizeof(err)) == -1);
    CHECK(lg_manifest_parse("exec = /bin/true\n", "bad.svc", &spec, err, sizeof(err)) == -1);
    CHECK(lg_manifest_parse("name = x\nexec = /bin/true\nrespawn = sometimes\n", "bad.svc",
                            &spec, err, sizeof(err)) == -1);
    CHECK(lg_manifest_parse("name = x\nexec = /bin/true\nbackoff_base_ms = 900\n"
                            "backoff_max_ms = 100\n", "bad.svc", &spec, err, sizeof(err)) == -1);

    CHECK(mkdtemp(dir) != NULL);
    CHECK(lg_path_join(path, sizeof(path), dir, "a.svc") == 0);
    CHECK(write_text(path, "name = a\nexec = /bin/sleep\nargs = 30\n") == 0);
    CHECK(lg_path_join(path, sizeof(path), dir, "b.svc") == 0);
    CHECK(write_text(path, "name = b\nexec = /bin/sleep\nunknown_key = 1\n") == 0);
    {
        struct lg_manifest m;
        int rc = lg_manifest_load_dir(dir, &m, err, sizeof(err));
        CHECK(rc == -1);          /* one file was bad */
        CHECK(m.count == 1);      /* the good one still loaded */
        CHECK(strcmp(m.svc[0].name, "a") == 0);
    }
    (void)unlink(path);
}

static void test_identity(void)
{
    struct lg_cmdline want;
    struct lg_cmdline have;
    const char *args[] = { "--state-dir", "/run/v5" };

    CHECK(lg_cmdline_build(&want, "/usr/sbin/v5state", args, 2) == 0);
    have = want;
    CHECK(lg_cmdline_matches(&have, &want) == 1);

    have = want;
    have.argc = 4;
    snprintf(have.argv[3], LG_ARG_MAX, "%s", "--extra");
    CHECK(lg_cmdline_matches(&have, &want) == 0); /* extra token */

    snprintf(have.argv[2], LG_ARG_MAX, "%s", "/run/v6");
    CHECK(lg_cmdline_matches(&have, &want) == 0); /* different value */

    /* A shell wrapper mentioning the path is not the process: the pgrep -f
     * false positive this design exists to avoid. */
    CHECK(lg_cmdline_build(&have, "/bin/sh", (const char *[]){ "-c", "/usr/sbin/v5state" }, 2) == 0);
    CHECK(lg_cmdline_matches(&have, &want) == 0);

    /* argv[0] differs only by a suffix: still not equal. */
    CHECK(lg_cmdline_build(&have, "/usr/sbin/v5state2", args, 2) == 0);
    CHECK(lg_cmdline_matches(&have, &want) == 0);

    {
        struct lg_cmdline self;
        CHECK(lg_read_cmdline(getpid(), &self) == 0);
        CHECK(self.argc > 0 && self.argv[0][0] != '\0');
        CHECK(lg_proc_is_ancestor(getpid()) == 1);
    }
}

static void test_backoff(void)
{
    struct lg_backoff b;

    lg_backoff_init(&b, 200, 5000, 1000);
    CHECK(lg_backoff_on_exit(&b, 0) == 200);
    CHECK(lg_backoff_on_exit(&b, 0) == 400);
    CHECK(lg_backoff_on_exit(&b, 0) == 800);
    CHECK(lg_backoff_on_exit(&b, 0) == 1600);
    CHECK(lg_backoff_on_exit(&b, 0) == 3200);
    CHECK(lg_backoff_on_exit(&b, 0) == 5000);
    CHECK(lg_backoff_on_exit(&b, 0) == 5000);
    /* A run that lasted longer than stable_ms resets the sequence. */
    CHECK(lg_backoff_on_exit(&b, 5000) == 200);
    lg_backoff_init(&b, 5000, 5000, 1000);
    CHECK(lg_backoff_on_exit(&b, 0) == 5000);
}

static void test_logd(void)
{
    struct lg_buf b;
    struct lg_json *j;
    char err[96];

    lg_buf_init(&b);
    CHECK(v5_log_normalize("plain text", &b) == 0);
    j = lg_json_parse(lg_buf_cstr(&b), err, sizeof(err));
    CHECK(j != NULL);
    CHECK(strcmp(lg_json_get_str(j, "msg", ""), "plain text") == 0);
    CHECK(strcmp(lg_json_get_str(j, "level", ""), "info") == 0);
    CHECK(lg_json_get_int(j, "ts_ms", 0) > 0);
    lg_json_free(j);
    lg_buf_free(&b);

    lg_buf_init(&b);
    CHECK(v5_log_normalize("{\"level\":\"warn\",\"msg\":\"x\"}", &b) == 0);
    CHECK(strcmp(lg_buf_cstr(&b), "{\"level\":\"warn\",\"msg\":\"x\"}") == 0);
    lg_buf_free(&b);

    lg_buf_init(&b);
    CHECK(v5_log_normalize("{broken", &b) == 0);
    j = lg_json_parse(lg_buf_cstr(&b), err, sizeof(err));
    CHECK(j != NULL);
    CHECK(strcmp(lg_json_get_str(j, "msg", ""), "{broken") == 0);
    lg_json_free(j);
    lg_buf_free(&b);

    lg_buf_init(&b);
    CHECK(v5_log_alert_json(&b, "disk_low", 10, 20, 3) == 0);
    j = lg_json_parse(lg_buf_cstr(&b), err, sizeof(err));
    CHECK(j != NULL);
    CHECK(strcmp(lg_json_get_str(j, "event", ""), "disk_low") == 0);
    CHECK(lg_json_get_int(j, "free_bytes", 0) == 10);
    CHECK(strcmp(lg_json_get_str(j, "schema", ""), "v5.log.v1") == 0);
    CHECK(lg_json_get_int(j, "pid", 0) > 0);
    lg_json_free(j);
    lg_buf_free(&b);

    /* Level routing and the UTF-8 cap are pure, so they are judged here. */
    CHECK(strcmp(v5_log_level("{\"level\":\"warning\",\"msg\":\"x\"}"), "warn") == 0);
    CHECK(strcmp(v5_log_level("{\"level\":\"ERR\",\"msg\":\"x\"}"), "error") == 0);
    CHECK(strcmp(v5_log_level("{\"level\":\"alert\"}"), "alert") == 0);
    CHECK(strcmp(v5_log_level("{\"msg\":\"x\"}"), "info") == 0);
    CHECK(strcmp(v5_log_level("not json"), "info") == 0);
    CHECK(v5_log_is_important("{\"level\":\"warn\"}") == 1);
    CHECK(v5_log_is_important("{\"level\":\"error\"}") == 1);
    CHECK(v5_log_is_important("{\"level\":\"info\"}") == 0);
    CHECK(v5_log_is_important("{\"level\":\"debug\"}") == 0);

    /* "a" + U+00E9: cutting at 2 bytes would split the two-byte sequence. */
    CHECK(lg_utf8_prefix("a\xc3\xa9z", 2) == 1);
    CHECK(lg_utf8_prefix("a\xc3\xa9z", 3) == 3);
    CHECK(lg_utf8_prefix("\x80" "bad", 10) == 0);
    CHECK(lg_utf8_prefix("plain", 3) == 3);

    {
        struct v5_logd_stats st;
        char stats[640];
        memset(&st, 0, sizeof(st));
        st.truncated = 2;
        st.ingested = 3;
        st.important = 4;
        v5_logd_stats_json(&st, 10, 20, stats, sizeof(stats));
        CHECK(strstr(stats, "\"truncated\":2") != NULL);
        CHECK(strstr(stats, "\"ingested\":3") != NULL);
        CHECK(strstr(stats, "\"important\":4") != NULL);
    }

    CHECK(v5_logd_should_rotate(900, 200, 1000) == 1);
    CHECK(v5_logd_should_rotate(500, 100, 1000) == 0);
    CHECK(v5_logd_disk_low(10, 20) == 1);
    CHECK(v5_logd_disk_low(20, 20) == 0);

    /* The disk fact is a value with a recovery, not a latch: a consumer has to
     * be able to see it clear, and a failed probe is "unknown", not "full". */
    CHECK(strcmp(v5_logd_disk_state(1, 10, 20), "critical") == 0);
    CHECK(strcmp(v5_logd_disk_state(1, 20, 20), "ok") == 0);
    CHECK(strcmp(v5_logd_disk_state(0, 0, 20), "unknown") == 0);
}

/* What a child's text is worth. A daemon with no levels says "failed" and
 * the line must not spend its days as info: on the box, 2026-12-05, 330
 * lines of real failures in three days (NTP timeouts, the uplink login's
 * exit 2, a probe gone down) were in the rolling window and nowhere else. */
static void test_log_text_level(void)
{
    CHECK(strcmp(lg_log_text_level("v5timed: query failed via ntp1: timeout"), "warn") == 0);
    CHECK(strcmp(lg_log_text_level("v5uplink: exit 2: v5-uplink-authd: failed: no EAP-Success"),
                 "warn") == 0);
    CHECK(strcmp(lg_log_text_level("probe: 10.0.0.1 is down (ok 0 / fail 3), applying"), "warn") == 0);
    CHECK(strcmp(lg_log_text_level("dnsmasq: cannot bind eth0: Address in use"), "warn") == 0);
    CHECK(strcmp(lg_log_text_level("Operation FAILED with code 5"), "warn") == 0);
    CHECK(strcmp(lg_log_text_level("assertion failed in foo"), "warn") == 0);

    /* a counter at zero reports health */
    CHECK(strcmp(lg_log_text_level("initial reconcile: attempted=4 ok=4 failed=0 converged=1"),
                 "info") == 0);
    CHECK(strcmp(lg_log_text_level("probe: 10.0.0.1 is up (ok 3 / fail 0), applying"), "info") == 0);
    CHECK(strcmp(lg_log_text_level("errors: 0"), "info") == 0);

    /* a session ending is not a failure of the box */
    CHECK(strcmp(lg_log_text_level("[9900] Dec 05 05:26:05 Exit (root) from <10.0.0.1:6132>: "
                                   "Error: disconnected"), "info") == 0);
    CHECK(strcmp(lg_log_text_level("[3998] Dec 05 05:21:55 Exit before auth from <10.0.0.1:5864>: "
                                   "Error: timeout"), "info") == 0);

    /* a helper's status in its parent's line */
    CHECK(strcmp(lg_log_text_level("helper exit 0: fine"), "info") == 0);
    CHECK(strcmp(lg_log_text_level("helper exit 1: not fine"), "warn") == 0);

    CHECK(strcmp(lg_log_text_level("chatty-line-1"), "info") == 0);
    CHECK(strcmp(lg_log_text_level(""), "info") == 0);
    CHECK(strcmp(lg_log_text_level(NULL), "info") == 0);
}

/* A death is named and has a level. Until 2026-12-05 the supervisor wrote
 * "X exited status=11" at info: a daemon that died of SIGSEGV was one info
 * line among fifty thousand a day, in no sink but the rolling window. */
static void test_exit_names(void)
{
    char name[64];
    struct v5_svc_runtime rt;
    struct v5_super_death d;

    v5_super_exit_name(2 << 8, name, sizeof(name));
    CHECK(strcmp(name, "exited 2") == 0);
    v5_super_exit_name(11, name, sizeof(name));
    CHECK(strcmp(name, "killed by SIGSEGV (11)") == 0);
    v5_super_exit_name(11 | 0x80, name, sizeof(name));
    CHECK(strcmp(name, "killed by SIGSEGV (11, core dumped)") == 0);
    v5_super_exit_name(9, name, sizeof(name));
    CHECK(strcmp(name, "killed by SIGKILL (9)") == 0);
    v5_super_exit_name(40, name, sizeof(name));
    CHECK(strcmp(name, "killed by signal 40 (40)") == 0);

    memset(&rt, 0, sizeof(rt));
    rt.state = V5_SVC_RUNNING;
    rt.want_running = 1;
    rt.spec.respawn = LG_RESPAWN_ALWAYS;

    /* a unit that meant to run and died by a signal: a crash */
    v5_super_death_describe(&rt, 11 | 0x80, &d);
    CHECK(d.crash == 1 && strcmp(d.level, "crit") == 0);
    CHECK(strcmp(d.name, "killed by SIGSEGV (11, core dumped)") == 0);
    v5_super_death_describe(&rt, 3 << 8, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "error") == 0);
    /* a service that is meant to stay up has no business leaving */
    v5_super_death_describe(&rt, 0, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "warn") == 0);
    rt.spec.respawn = LG_RESPAWN_ON_FAILURE;
    v5_super_death_describe(&rt, 0, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "info") == 0);
    v5_super_death_describe(&rt, 127 << 8, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "error") == 0);
    /* a oneshot: success is quiet, a failure is worth seven days */
    rt.spec.respawn = LG_RESPAWN_NEVER;
    v5_super_death_describe(&rt, 0, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "info") == 0);
    v5_super_death_describe(&rt, 1 << 8, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "warn") == 0);

    /* told to go, and went - by any signal */
    rt.spec.respawn = LG_RESPAWN_ALWAYS;
    rt.state = V5_SVC_STOPPING;
    rt.want_running = 0;
    v5_super_death_describe(&rt, 9, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "info") == 0);
    rt.state = V5_SVC_RUNNING;
    rt.want_running = 1;
    rt.restart_after_stop = 1;
    v5_super_death_describe(&rt, 15, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "info") == 0);
    rt.restart_after_stop = 0;
    rt.remove_after_stop = 1;
    v5_super_death_describe(&rt, 11, &d);
    CHECK(d.crash == 0 && strcmp(d.level, "info") == 0);
}

/* One kmsg record, and what the follower does with it. The ring on the box
 * holds twelve minutes (2026-12-05: 128 KiB of ccci chatter), so a kernel
 * error existed only until the next boot - and the kernel's unprefixed
 * lines are level 7 there, which is why a signature takes its context. */
static void test_logd_kmsg(void)
{
    char buf[512];
    struct v5_kmsg_record rec;
    struct v5_logd_kmsg st;
    const char *level;
    int ctx;

    snprintf(buf, sizeof(buf), "6,123,456789,-;ccci: hello world");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0);
    CHECK(rec.level == 6 && rec.seq == 123 && rec.ts_us == 456789);
        CHECK(strcmp(rec.text, "ccci: hello world") == 0 && rec.text_len == 17);
    snprintf(buf, sizeof(buf), "3,124,456800,C;an error");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0);
    CHECK(rec.level == 3 && rec.seq == 124 && strcmp(rec.text, "an error") == 0);
    /* no flags field: the form older kernels write */
    snprintf(buf, sizeof(buf), "4,7,10;wl: a warning");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0);
    CHECK(rec.level == 4 && rec.seq == 7 && strcmp(rec.text, "wl: a warning") == 0);
    /* the marker a record from userspace carries, and a record with no time */
    snprintf(buf, sizeof(buf), "\0015,8,12,-;from a process");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0);
    CHECK(rec.level == 5 && rec.seq == 8);
    snprintf(buf, sizeof(buf), "5,9,-,-;no stamp");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0 && rec.ts_us == 0);
    /* the text may hold what a head is made of */
    snprintf(buf, sizeof(buf), "3,5,1,-;dump; reg A=0x1");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0 && strcmp(rec.text, "dump; reg A=0x1") == 0);
    /* a record written by a process reads back with the LOG_USER bit: 8|3 */
    snprintf(buf, sizeof(buf), "11,1034,111147051,-;v5test: injected kernel error line");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0);
    CHECK(rec.level == 3 && rec.seq == 1034);
    CHECK(strcmp(rec.text, "v5test: injected kernel error line") == 0);
    snprintf(buf, sizeof(buf), "12,1,1,-;from a process at warn");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0 && rec.level == 4);
    /* not a record, and a head that is not whole */
    snprintf(buf, sizeof(buf), "not a record");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == -1);
    snprintf(buf, sizeof(buf), "9,1,1,-;level out of range");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == 0 && rec.level == 1);
    snprintf(buf, sizeof(buf), "16,1,1,-;no such level");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == -1);
    snprintf(buf, sizeof(buf), "3,1");
    CHECK(v5_logd_kmsg_parse(buf, &rec) == -1);
    buf[0] = '\0';
    CHECK(v5_logd_kmsg_parse(buf, &rec) == -1);
    CHECK(v5_logd_kmsg_parse(NULL, &rec) == -1);

    CHECK(strcmp(v5_logd_kmsg_level(0), "crit") == 0);
    CHECK(strcmp(v5_logd_kmsg_level(2), "crit") == 0);
    CHECK(strcmp(v5_logd_kmsg_level(3), "error") == 0);
    CHECK(strcmp(v5_logd_kmsg_level(4), "warn") == 0);
    CHECK(v5_logd_kmsg_level(5) == NULL);
    CHECK(v5_logd_kmsg_level(6) == NULL);
    CHECK(v5_logd_kmsg_level(7) == NULL);

    /* crash signatures, and the chatter that is not one */
    CHECK(v5_logd_kmsg_is_trigger("Internal error: Oops: 96000021 [#1] PREEMPT SMP") == 1);
    CHECK(v5_logd_kmsg_is_trigger("WARNING: CPU: 0 at kernel/foo.c:12 bar+0x10/0x20") == 1);
    CHECK(v5_logd_kmsg_is_trigger("Kernel panic - not syncing: Oops: Fatal exception") == 1);
    CHECK(v5_logd_kmsg_is_trigger("usercopy: Kernel memory overwrite attempt detected") == 1);
    CHECK(v5_logd_kmsg_is_trigger("Out of memory: Killed process 2032 (dnsmasq)") == 1);
    CHECK(v5_logd_kmsg_is_trigger("Call trace:") == 1);
    CHECK(v5_logd_kmsg_is_trigger("INFO: task dnsmasq:2032 blocked for more than 120 seconds") == 1);
    CHECK(v5_logd_kmsg_is_trigger("[ccci1/dpmaif] txq2 rx=905 tx=268") == 0);
    CHECK(v5_logd_kmsg_is_trigger("mtk_soc_eth: stand-down counter 2048 times") == 0);
    CHECK(v5_logd_kmsg_is_end("---[ end trace 0000000000000000 ]---") == 1);
    CHECK(v5_logd_kmsg_is_end("---[ end kernel stack ]---") == 1);
    CHECK(v5_logd_kmsg_is_end("pc : dpmaif_tx_done+0x11c/0xa80") == 0);

    memset(&st, 0, sizeof(st));
    memset(&rec, 0, sizeof(rec));
    /* notice and info are not kept: the ring prints 95 of them a minute */
    rec.level = 6; rec.seq = 1; rec.text = "[ccci1/dpmaif] hello";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 1000, &level, &ctx) == 0);
    /* a signature opens a window; what follows is kept with it, whatever its level */
    rec.level = 7; rec.seq = 2; rec.text = "Call trace:";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 1001, &level, &ctx) == 1);
    CHECK(strcmp(level, "crit") == 0 && ctx == 0 && st.ctx_left == V5_LOGD_KMSG_CTX_MAX);
    rec.level = 7; rec.seq = 3; rec.text = " lr : dpmaif_tx_done+0x11c/0xa80";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 1002, &level, &ctx) == 1);
    CHECK(strcmp(level, "crit") == 0 && ctx == 1 && st.ctx_left == V5_LOGD_KMSG_CTX_MAX - 1);
    rec.level = 7; rec.seq = 4; rec.text = "---[ end trace 0000000000000000 ]---";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 1003, &level, &ctx) == 1);
    CHECK(ctx == 1 && st.ctx_left == V5_LOGD_KMSG_CTX_TAIL);
    /* What the end line leaves open is the next task's header - a hung-task
     * dump prints one trace per task - and then the ring is the ring again. */
    rec.level = 7; rec.seq = 5; rec.text = "task:kworker/1:2 state:D stack: 0 pid: 60";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 1004, &level, &ctx) == 1 && ctx == 1);
    rec.level = 6; rec.seq = 6; rec.text = "back to chatter";
    {
        int kept = 0;

        for (unsigned i = 0; i < V5_LOGD_KMSG_CTX_TAIL; i++) {
            kept += v5_logd_kmsg_decide(&st, &rec, 1004, &level, &ctx) == 1;
        }
        CHECK(kept == (int)V5_LOGD_KMSG_CTX_TAIL - 1 && st.ctx_left == 0);
    }
    CHECK(v5_logd_kmsg_decide(&st, &rec, 1005, &level, &ctx) == 0);
    rec.level = 3; rec.seq = 6; rec.text = "an error";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 1005, &level, &ctx) == 1);
    CHECK(strcmp(level, "error") == 0 && ctx == 0);
    rec.level = 4; rec.seq = 7; rec.text = "a warning";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 1006, &level, &ctx) == 1);
    CHECK(strcmp(level, "warn") == 0 && ctx == 0);
    /* a window that never sees its end line is bounded */
    st.ctx_left = 0;
    rec.text = "WARNING: CPU: 0 at x";
    (void)v5_logd_kmsg_decide(&st, &rec, 1007, &level, &ctx);
    CHECK(st.ctx_left == V5_LOGD_KMSG_CTX_MAX);

    /* the cursor: a record at or before it was handled by an earlier sink */
    memset(&st, 0, sizeof(st));
    st.have_cursor = 1;
    st.cursor = 7;
    rec.level = 3; rec.seq = 7; rec.text = "seen";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 2000, &level, &ctx) == 0);
    rec.seq = 8; rec.text = "new";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 2000, &level, &ctx) == 1);
    /* ... but a record's later line is not behind the head it follows: the
     * head moved the cursor to their shared seq */
    st.cursor = 9;
    rec.level = 3; rec.seq = 9; rec.text = "second line of the record"; rec.cont = 1;
    CHECK(v5_logd_kmsg_decide(&st, &rec, 2001, &level, &ctx) == 1);
    CHECK(strcmp(level, "error") == 0);
    /* ... while a continuation of a record the cursor has passed is a replay:
     * the whole record was handled, its lines included */
    rec.seq = 8;
    CHECK(v5_logd_kmsg_decide(&st, &rec, 2002, &level, &ctx) == 0);
    /* and never behind a signature: what the window still owes is kept */
    st.ctx_left = 2;
    rec.level = 7; rec.seq = 9; rec.text = " pc : foo";
    CHECK(v5_logd_kmsg_decide(&st, &rec, 2001, &level, &ctx) == 1 && ctx == 1);

    /* the storm bound: V5_LOGD_KMSG_RATE lines a second, then a count */
    memset(&st, 0, sizeof(st));
    rec.text = "an error";
    {
        int kept = 0;
        int held = 0;

        for (unsigned i = 0; i <= V5_LOGD_KMSG_RATE; i++) {
            rec.level = 3;
            rec.seq = 1000 + i;
            int rc = v5_logd_kmsg_decide(&st, &rec, 5000, &level, &ctx);

            kept += rc == 1;
            held += rc == -1;
        }
        CHECK(kept == (int)V5_LOGD_KMSG_RATE && held == 1);
        CHECK(st.suppressed == 1);
    }
    /* reported once the window has closed, and only once */
    CHECK(v5_logd_kmsg_suppressed(&st, 5999) == 0);
    CHECK(v5_logd_kmsg_suppressed(&st, 6000) == 1);
    CHECK(v5_logd_kmsg_suppressed(&st, 7000) == 0);
    /* a new second admits again */
    rec.seq = 5000;
    CHECK(v5_logd_kmsg_decide(&st, &rec, 6001, &level, &ctx) == 1);

    /* One read returns what it returns: the device gives a record a read, a
     * pipe may give several or half of one - and a record with newlines in its
     * text is more than one line, of which only the first carries the head. */
    {
        struct v5_kmsg_scan sc;
        struct v5_kmsg_record got[8];
        char two[128];
        int n = 0;
        int rc;

        snprintf(two, sizeof(two),
                 "3,200,1000,-;dump; reg A=0x1\nreg B=0x2\n7,201,1001,-;pc : foo+0x8/0x10\n");
        v5_logd_kmsg_scan_init(&sc, two, strlen(two));
        while ((rc = v5_logd_kmsg_next(&sc, &rec)) == 1 && n < 8) {
            got[n++] = rec;
        }
        CHECK(rc == 0 && n == 3);
        CHECK(got[0].level == 3 && got[0].seq == 200 && got[0].ts_us == 1000);
        CHECK(strcmp(got[0].text, "dump; reg A=0x1") == 0);
        CHECK(got[1].level == 3 && got[1].seq == 200 && got[1].ts_us == 1000);
        CHECK(strcmp(got[1].text, "reg B=0x2") == 0 && got[1].text_len == 9);
        CHECK(got[1].cont == 1 && got[0].cont == 0 && got[2].cont == 0);
        CHECK(got[2].level == 7 && got[2].seq == 201);
        CHECK(strcmp(got[2].text, "pc : foo+0x8/0x10") == 0);

        /* a read that stopped inside a line: the tail waits for the next read.
         * The scan cuts the newlines it returns, so the buffer is laid again. */
        snprintf(two, sizeof(two),
                 "3,200,1000,-;dump; reg A=0x1\nreg B=0x2\n7,201,1001,-;pc : foo+0x8/0x10\n");
        v5_logd_kmsg_scan_init(&sc, two, strlen(two) - 5);
        n = 0;
        while ((rc = v5_logd_kmsg_next(&sc, &rec)) == 1 && n < 8) {
            n++;
        }
        CHECK(rc == -1 && n == 2);
        CHECK(sc.pos == strlen("3,200,1000,-;dump; reg A=0x1\nreg B=0x2\n"));

        /* a line that is neither a record nor one's continuation */
        strcpy(two, "junk\n3,1,1,-;ok\n");
        v5_logd_kmsg_scan_init(&sc, two, strlen(two));
        CHECK(v5_logd_kmsg_next(&sc, &rec) == 1 && rec.level == -1);
        CHECK(strcmp(rec.text, "junk") == 0);
        CHECK(v5_logd_kmsg_next(&sc, &rec) == 1 && rec.level == 3 && rec.seq == 1);
        CHECK(v5_logd_kmsg_next(&sc, &rec) == 0);
    }

    /* the cursor file is this boot's or it is nobody's */
    {
        char text[96];

        CHECK(v5_logd_cursor_format(text, sizeof(text), "abcd-1234", 4567) == 0);
        {
            unsigned long long seq = 0;

            CHECK(v5_logd_cursor_parse(text, "abcd-1234", &seq) == 1 && seq == 4567);
            CHECK(v5_logd_cursor_parse(text, "other-boot", &seq) == 0);
            CHECK(v5_logd_cursor_parse("garbage", "abcd-1234", &seq) == 0);
            CHECK(v5_logd_cursor_parse("", "abcd-1234", &seq) == 0);
        }
    }

    /* The cursor moves forward only. The ring replays from its head for every
     * reader, so a record the load already covered arrives again; letting it
     * pull the cursor back made a restarted sink re-keep the whole ring
     * (measured on the box, 2026-12-06: every kept kernel line twice). */
    memset(&st, 0, sizeof(st));
    v5_logd_kmsg_advance(&st, 115);
    CHECK(st.have_cursor == 1 && st.cursor == 115);
    v5_logd_kmsg_advance(&st, 50);
    CHECK(st.cursor == 115);
    v5_logd_kmsg_advance(&st, 200);
    CHECK(st.cursor == 200 && st.have_cursor == 1);
}

/* Retention by severity, judged on the line's own date. */
static void test_logd_retention(void)
{
    /* a date well inside the sane range; the bands are days from it */
    const long long now = 1800000000LL;
    const long long day = 86400LL;
    char line[256];

#define TS_LINE(lvl, ts) snprintf(line, sizeof(line), \
    "{\"schema\":\"v5.log.v1\",\"ts\":\"%s\",\"level\":\"%s\",\"msg\":\"x\"}", ts, lvl)

    CHECK(v5_logd_retention_days("warn") == 7);
    CHECK(v5_logd_retention_days("error") == 14);
    CHECK(v5_logd_retention_days("alert") == 30);
    CHECK(v5_logd_retention_days("crit") == 30);
    CHECK(v5_logd_retention_days("fatal") == 30);
    CHECK(v5_logd_retention_days("info") == 0);
    CHECK(v5_logd_retention_days("debug") == 0);

    /* the two sinks: warn and error on one side, the crash levels on the other */
    CHECK(v5_log_is_important("{\"level\":\"warn\"}") == 1);
    CHECK(v5_log_is_important("{\"level\":\"error\"}") == 1);
    CHECK(v5_log_is_important("{\"level\":\"info\"}") == 0);
    CHECK(v5_log_is_important("{\"level\":\"crit\"}") == 0);
    CHECK(v5_log_is_critical("{\"level\":\"alert\"}") == 1);
    CHECK(v5_log_is_critical("{\"level\":\"crit\"}") == 1);
    CHECK(v5_log_is_critical("{\"level\":\"fatal\"}") == 1);
    CHECK(v5_log_is_critical("{\"level\":\"error\"}") == 0);
    CHECK(v5_log_is_critical("{\"level\":\"info\"}") == 0);

    /* the line's own date: real, or none */
    TS_LINE("warn", "2026-12-05T15:36:53Z");
    CHECK(v5_logd_line_ts(line, strlen(line)) == lg_iso8601_epoch("2026-12-05T15:36:53Z"));
    TS_LINE("warn", "1970-01-01T00:00:04Z");
    CHECK(v5_logd_line_ts(line, strlen(line)) == -1);
    CHECK(v5_logd_line_ts("{\"level\":\"warn\",\"msg\":\"no date\"}", 36) == -1);
    CHECK(v5_logd_line_ts("not json at all", 15) == -1);
    /* a producer's own JSON is stored as it sent it, spaces included */
    snprintf(line, sizeof(line), "{\"ts\": \"2026-12-05T15:36:53Z\", \"level\": \"warn\"}");
    CHECK(v5_logd_line_ts(line, strlen(line)) == lg_iso8601_epoch("2026-12-05T15:36:53Z"));
    snprintf(line, sizeof(line), "{\"level\": \"warn\", \"msg\": \"ts: not a date\"}");
    CHECK(v5_logd_line_ts(line, strlen(line)) == -1);

    /* the bands, by level */
    TS_LINE("warn", "2026-12-05T00:00:00Z");            /* 8 days before a date */
    CHECK(v5_logd_line_expired(line, strlen(line), lg_iso8601_epoch("2026-12-05T00:00:00Z") + 8 * day,
                               -1) == 1);
    CHECK(v5_logd_line_expired(line, strlen(line), lg_iso8601_epoch("2026-12-05T00:00:00Z") + 6 * day,
                               -1) == 0);
    TS_LINE("error", "2026-12-05T00:00:00Z");
    CHECK(v5_logd_line_expired(line, strlen(line), lg_iso8601_epoch("2026-12-05T00:00:00Z") + 10 * day,
                               -1) == 0);
    CHECK(v5_logd_line_expired(line, strlen(line), lg_iso8601_epoch("2026-12-05T00:00:00Z") + 15 * day,
                               -1) == 1);
    TS_LINE("crit", "2026-12-05T00:00:00Z");
    CHECK(v5_logd_line_expired(line, strlen(line), lg_iso8601_epoch("2026-12-05T00:00:00Z") + 20 * day,
                               -1) == 0);
    CHECK(v5_logd_line_expired(line, strlen(line), lg_iso8601_epoch("2026-12-05T00:00:00Z") + 31 * day,
                               -1) == 1);
    /* info has no band: the main sink's window is bounded by size alone */
    TS_LINE("info", "2026-12-05T00:00:00Z");
    CHECK(v5_logd_line_expired(line, strlen(line), lg_iso8601_epoch("2026-12-05T00:00:00Z") + 400 * day,
                               -1) == 0);

    /* a line written before the clock was stepped is as old as the first
     * real line after it - and is kept when there is none */
    TS_LINE("warn", "1970-01-01T00:00:31Z");
    CHECK(v5_logd_line_expired(line, strlen(line), now, now - 8 * day) == 1);
    CHECK(v5_logd_line_expired(line, strlen(line), now, now - 1 * day) == 0);
    CHECK(v5_logd_line_expired(line, strlen(line), now, -1) == 0);

    /* the clock is not sane: nothing expires, whatever the date says */
    TS_LINE("warn", "2018-01-01T00:00:00Z");            /* not a real date to this clock */
    CHECK(v5_logd_line_ts(line, strlen(line)) == -1);
    TS_LINE("warn", "2023-06-01T00:00:00Z");
    CHECK(v5_logd_line_expired(line, strlen(line), 100, -1) == 0);

    /* the level decides: a line older than every band but crit's survives */
    TS_LINE("crit", "2026-12-05T00:00:00Z");
    CHECK(v5_logd_line_expired(line, strlen(line), lg_iso8601_epoch("2026-12-05T00:00:00Z") + 8 * day,
                               -1) == 0);
#undef TS_LINE
}

/* The ledger's intake: one append per row, fields that cannot break the row. */
static void test_incident_intake(void)
{
    char dir[] = "/tmp/p2unit-intakeXXXXXX";
    char path[256];
    char text[1024];

    CHECK(mkdtemp(dir) != NULL);
    CHECK(lg_path_join(path, sizeof(path), dir, "incidents.intake") == 0);
    CHECK(lg_incident_intake(path, "SEV2", "process", "v5netd", 1234, "critical.log",
                             "killed by SIGSEGV (11)\twith a tab\nand a newline") == 0);
    CHECK(read_text(path, text, sizeof(text)) == 0);
    CHECK(strcmp(text, "SEV2\tprocess\tv5netd\t1234\tcritical.log\t"
                       "killed by SIGSEGV (11) with a tab and a newline\n") == 0);
    CHECK(lg_incident_intake(path, "SEV1", "system", "kernel.panic", 0,
                             "/data/v5/crash/1796141391-dmesg-ramoops-0", "a dump") == 0);
    CHECK(read_text(path, text, sizeof(text)) == 0);
    CHECK(text[strlen(text) - 1] == '\n');
    {
        int lines = 0;

        for (const char *p = text; *p != '\0'; p++) {
            lines += *p == '\n';
        }
        CHECK(lines == 2);
        CHECK(strstr(text, "\nSEV1\tsystem\tkernel.panic\t0\t") != NULL);
    }
    /* refused: a row no ledger can place */
    CHECK(lg_incident_intake(path, NULL, "process", "x", 0, "", "") == -1);
    CHECK(lg_incident_intake(path, "SEV2", "process", "", 0, "", "") == -1);
    CHECK(lg_incident_intake(NULL, "SEV2", "process", "x", 0, "", "") == -1);
    (void)unlink(path);
    (void)rmdir(dir);
}

/* What the judge makes of one line of that intake: a row, or not one. The
 * severity space and the category set are the ledger's own - an intake line
 * cannot add to either - and a component is what a row is about. */
static void test_health_intake_parse(void)
{
    struct v5_health_intake_row row;
    char line[256];

    memset(&row, 0, sizeof(row));
    snprintf(line, sizeof(line), "SEV2\tprocess\tcrashy\t1234\tcritical.log\tkilled by SIGSEGV (11)");
    CHECK(v5_health_intake_parse(line, &row) == 0);
    CHECK(strcmp(row.severity, "SEV2") == 0 && strcmp(row.category, "process") == 0);
    CHECK(strcmp(row.component, "crashy") == 0 && row.duration_ms == 1234);
    CHECK(strcmp(row.evidence_ref, "critical.log") == 0);
    CHECK(strcmp(row.detail, "killed by SIGSEGV (11)") == 0);
    /* the fields the writers leave empty: a duration that is not a number is
     * none, no evidence is no evidence, and a detail may be empty */
    snprintf(line, sizeof(line), "SEV1\tsystem\tkernel.oops\t\t\t");
    CHECK(v5_health_intake_parse(line, &row) == 0);
    CHECK(row.duration_ms == 0 && row.evidence_ref[0] == '\0' && row.detail[0] == '\0');
    snprintf(line, sizeof(line), "SEV3\tsnapshot\tv5netd\t0\thealth.json#v5netd\ta stack");
    CHECK(v5_health_intake_parse(line, &row) == 0);
    /* not a row */
    CHECK(v5_health_intake_parse(NULL, &row) == -1);
    line[0] = '\0';
    CHECK(v5_health_intake_parse(line, &row) == -1);
    snprintf(line, sizeof(line), "not a row at all");
    CHECK(v5_health_intake_parse(line, &row) == -1);
    snprintf(line, sizeof(line), "SEV9\tprocess\ttypo\t0\t-\ta severity that is none of the three");
    CHECK(v5_health_intake_parse(line, &row) == -1);
    snprintf(line, sizeof(line), "SEV2\tbogus\t");
    CHECK(v5_health_intake_parse(line, &row) == -1);
    snprintf(line, sizeof(line), "SEV2\tprocess\t\t0\t-\tno component");
    CHECK(v5_health_intake_parse(line, &row) == -1);
    snprintf(line, sizeof(line), "SEV2\tprocess\tv5netd\t0\t-");
    CHECK(v5_health_intake_parse(line, &row) == -1);
    snprintf(line, sizeof(line), "SEV2\twhatever\tv5netd\t0\t-\ta category the ledger does not have");
    CHECK(v5_health_intake_parse(line, &row) == -1);
    /* the detail is the rest of the line, tabs included: a producer's own
     * tab is the ledger's to replace (v5_health_row_line), not a seventh field */
    snprintf(line, sizeof(line), "SEV2\tprocess\tv5netd\t5\t-\tdeath\tname: with a tab");
    CHECK(v5_health_intake_parse(line, &row) == 0);
    CHECK(strcmp(row.detail, "death\tname: with a tab") == 0);
}

static void test_state(void)
{
    struct v5_state st;
    struct lg_buf b;
    struct lg_json *j;
    char err[128];
    char dir[] = "/tmp/p2unit-stateXXXXXX";
    char path[256];
    char body[8192];

    v5_state_init(&st);
    CHECK(v5_state_set(&st, "services.demo.state", "running") == 0);
    CHECK(v5_state_set(&st, "network.lan.ip", "192.168.9.1") == 0);
    CHECK(v5_state_set(&st, "health.overall", "ok") == 0);
    CHECK(v5_state_set(&st, "Bad-Key", "x") == -1);
    CHECK(strcmp(v5_state_get(&st, "network.lan.ip"), "192.168.9.1") == 0);
    CHECK(v5_state_del(&st, "health.overall") == 0);
    CHECK(v5_state_get(&st, "health.overall") == NULL);

    /* ADR-0033: generation counts content changes, not SET traffic. */
    {
        unsigned long long gen = st.generation;

        CHECK(v5_state_set(&st, "services.demo.state", "running") == 0);
        CHECK(st.generation == gen); /* re-SET of the stored value: no news */
        CHECK(v5_state_set(&st, "services.demo.state", "degraded") == 0);
        CHECK(st.generation == gen + 1);
        CHECK(v5_state_del(&st, "health.overall") == -1); /* already absent */
        CHECK(st.generation == gen + 1);
        CHECK(v5_state_del(&st, "services.demo.state") == 0);
        CHECK(st.generation == gen + 2);
        CHECK(v5_state_set(&st, "services.demo.state", "running") == 0);
        CHECK(st.generation == gen + 3);
    }

    lg_buf_init(&b);
    CHECK(v5_state_serialize(&st, &b) == 0);
    j = lg_json_parse(lg_buf_cstr(&b), err, sizeof(err));
    CHECK(j != NULL);
    CHECK(strcmp(lg_json_get_str(j, "schema", ""), "v5.state.v1") == 0);
    {
        const struct lg_json *node = lg_json_obj_get_path(j, "services.demo.state");
        CHECK(node != NULL && node->type == LG_JSON_STR);
        CHECK(node != NULL && strcmp(lg_json_str(node), "running") == 0);
        node = lg_json_obj_get_path(j, "network.lan.ip");
        CHECK(node != NULL && strcmp(lg_json_str(node), "192.168.9.1") == 0);
        CHECK(strcmp(lg_json_get_str(lg_json_obj_get(j, "facts"), "network.lan.ip", ""),
                     "192.168.9.1") == 0);
    }
    lg_json_free(j);
    lg_buf_free(&b);

    CHECK(mkdtemp(dir) != NULL);
    CHECK(lg_path_join(path, sizeof(path), dir, "state.json") == 0);
    st.generation = 1;
    CHECK(v5_state_publish(&st, dir, "state.json") == 0);
    CHECK(read_text(path, body, sizeof(body)) == 0);
    j = lg_json_parse(body, err, sizeof(err));
    CHECK(j != NULL);
    CHECK(lg_json_get_int(j, "generation", 0) == 1);
    CHECK(lg_json_get_int(j, "publish_us", -1) >= 0);
    /* The invalid key above is a refusal, and the published document carries
     * it - the alarm A3 asked for is in the file, not only in STATS. */
    CHECK(lg_json_get_int(j, "rejected", -1) == 1);
    CHECK(strcmp(lg_json_get_str(j, "error", "x"), "") == 0);
    lg_json_free(j);

    /* A3: a refusal travels in the published document and moves the
     * generation, because the health plane re-parses only on a move. */
    {
        char key[64];
        unsigned long long gen = st.generation;

        for (int i = 0; i < 400; i++) {
            snprintf(key, sizeof(key), "bulk.key_%03d", i);
            (void)v5_state_set(&st, key, "1");
        }
        CHECK(st.rejected > 1);
        CHECK(st.generation > gen);
        lg_buf_init(&b);
        CHECK(v5_state_serialize(&st, &b) == 0);
        j = lg_json_parse(lg_buf_cstr(&b), err, sizeof(err));
        CHECK(j != NULL);
        CHECK(lg_json_get_int(j, "rejected", -1) > 0);
        CHECK(strncmp(lg_json_get_str(j, "error", ""), "full:", 5) == 0);
        lg_json_free(j);
        lg_buf_free(&b);
    }

    /* P1 migration: flat facts, no sections, generation continues. */
    CHECK(write_text(path,
                     "{\"schema\":\"v5.state.v1\",\"generation\":41,\"boot_id\":\"legacy\","
                     "\"updated_at\":\"2026-01-01T00:00:00Z\",\"facts\":{\"a.b\":\"v\",\"c\":\"d\"}}\n") == 0);
    {
        struct v5_state migrated;
        v5_state_init(&migrated);
        CHECK(v5_state_load(&migrated, path) == 0);
        CHECK(migrated.generation == 41);
        CHECK(strcmp(v5_state_get(&migrated, "a.b"), "v") == 0);
        CHECK(strcmp(v5_state_get(&migrated, "c"), "d") == 0);
        migrated.generation++;
        CHECK(v5_state_publish(&migrated, dir, "state.json") == 0);
        CHECK(read_text(path, body, sizeof(body)) == 0);
        j = lg_json_parse(body, err, sizeof(err));
        CHECK(j != NULL);
        CHECK(lg_json_get_int(j, "generation", 0) == 42);
        lg_json_free(j);
    }
}

static void test_observer_scan(void)
{
    struct lg_cmdline self;
    struct lg_cmdline want;
    pid_t pids[4];
    int total = -1;

    CHECK(lg_read_cmdline(getpid(), &self) == 0);
    CHECK(self.argc > 0);
    {
        const char *args[LG_ARGV_MAX - 1];
        for (int i = 1; i < self.argc && i < LG_ARGV_MAX; i++) {
            args[i - 1] = self.argv[i];
        }
        CHECK(lg_cmdline_build(&want, self.argv[0], args, self.argc - 1) == 0);
    }
    CHECK(lg_cmdline_matches(&self, &want));
    /* Ordinary judgment still excludes the observer. */
    CHECK(lg_proc_scan(&want, pids, 4, &total, NULL, 0) == 0);
    CHECK(total == 0);
    /* Attested observer scan counts exactly this process. */
    CHECK(lg_proc_scan_with_observer(&want, pids, 4, &total, NULL, 0) == 0);
    CHECK(total == 1);
    CHECK(pids[0] == getpid());
}

static void test_health(void)
{
    struct v5_restart_budget b;
    char json[160];

    /* The four values and the fixed fold (ADR-0018 rule 3): one unknown
     * check can neither redden nor green the box. */
    CHECK(strcmp(v5_health_value_name(V5_HV_DOWN), "down") == 0);
    CHECK(strcmp(v5_health_value_name(V5_HV_UNKNOWN), "unknown") == 0);
    CHECK(strcmp(v5_health_value_name(V5_HV_DEGRADED), "degraded") == 0);
    CHECK(v5_health_value_worst(V5_HV_OK, V5_HV_UNKNOWN) == V5_HV_UNKNOWN);
    CHECK(v5_health_value_worst(V5_HV_UNKNOWN, V5_HV_OK) == V5_HV_UNKNOWN);
    CHECK(v5_health_value_worst(V5_HV_UNKNOWN, V5_HV_DEGRADED) == V5_HV_DEGRADED);
    CHECK(v5_health_value_worst(V5_HV_DEGRADED, V5_HV_DOWN) == V5_HV_DOWN);
    CHECK(v5_health_value_worst(V5_HV_OK, V5_HV_OK) == V5_HV_OK);
    /* A15: an L3 non-claim does not hold the top signal; L1/L2 silence does. */
    CHECK(v5_health_overall_contribution(V5_HV_UNKNOWN, 1) == V5_HV_OK);
    CHECK(v5_health_overall_contribution(V5_HV_UNKNOWN, 0) == V5_HV_UNKNOWN);
    CHECK(v5_health_overall_contribution(V5_HV_DOWN, 1) == V5_HV_DOWN);
    CHECK(v5_health_overall_contribution(V5_HV_DEGRADED, 1) == V5_HV_DEGRADED);
    CHECK(v5_health_value_from_name("down") == V5_HV_DOWN);
    CHECK(v5_health_value_from_name("nonsense") == V5_HV_UNKNOWN);

    /* Assembly masking, bounded: a check that has never held a real value
     * cannot be down *inside the window* - a sibling the supervisor has not
     * spawned yet reads unknown - and once real it goes down honestly. Outside
     * the window the honest value commits, which is the 2026-11-18 fix: the
     * window used to be unbounded, so a plane that restarted while a producer
     * was already failing read unknown for ever (one fact, two verdicts). */
    CHECK(v5_health_mask_assembly(V5_HV_DOWN, 0, 1) == V5_HV_UNKNOWN);
    CHECK(v5_health_mask_assembly(V5_HV_UNKNOWN, 0, 1) == V5_HV_UNKNOWN);
    CHECK(v5_health_mask_assembly(V5_HV_OK, 0, 1) == V5_HV_OK);
    CHECK(v5_health_mask_assembly(V5_HV_DOWN, 1, 1) == V5_HV_DOWN);
    CHECK(v5_health_mask_assembly(V5_HV_DOWN, 0, 0) == V5_HV_DOWN);
    CHECK(v5_health_mask_assembly(V5_HV_DEGRADED, 0, 1) == V5_HV_DEGRADED);

    /* Sampling a row that has never been real (2026-11-19): the plane's tick
     * inside the assembly window, the row's cadence once it has a value or the
     * window is over. This is what stops a fact that lands a second after a
     * cadence tick from costing the boot a whole cadence. */
    CHECK(v5_health_sample_gap_ms(0, 1000, 5000, 60000, 120000) == V5_HEALTH_ASSEMBLY_TICK_MS);
    CHECK(v5_health_sample_gap_ms(0, 1000, 120999, 60000, 120000) == V5_HEALTH_ASSEMBLY_TICK_MS);
    CHECK(v5_health_sample_gap_ms(0, 1000, 121000, 60000, 120000) == 60000);   /* window over */
    CHECK(v5_health_sample_gap_ms(1, 1000, 5000, 60000, 120000) == 60000);     /* already real */
    CHECK(v5_health_sample_gap_ms(0, 0, 5000, 60000, 120000) == 60000);        /* --once */
    CHECK(v5_health_sample_gap_ms(0, 1000, 5000, 500, 120000) == 500);         /* no speeding up */
    CHECK(v5_health_sample_gap_ms(0, 5000, 1000, 60000, 120000) == 60000);     /* clock went back */

    /* Process judgment: exactly one is healthy; zero is down; more than one
     * is a duplicate instance, which is a fault, not a healthy state. */
    CHECK(v5_health_judge_proc(1, "present") == V5_HV_OK);
    CHECK(v5_health_judge_proc(0, "present") == V5_HV_DOWN);
    CHECK(v5_health_judge_proc(2, "present") == V5_HV_DOWN);
    CHECK(v5_health_judge_proc(0, "absent") == V5_HV_OK);
    CHECK(v5_health_judge_proc(1, "absent") == V5_HV_DOWN);

    CHECK(v5_health_judge_eq("4", "eq:4") == V5_HV_OK);
    CHECK(v5_health_judge_eq("3", "eq:4") == V5_HV_DOWN);
    CHECK(v5_health_judge_eq(NULL, "eq:4") == V5_HV_UNKNOWN);
    /* The plane's four words are reserved, and they mean what they say: a
     * producer that publishes "unknown" has no claim, which is not the same
     * thing as failing. 2026-11-18: uplink.wire read down on the arbiter's own
     * "unknown" (nothing to probe) and the soak showed it flapping. */
    CHECK(v5_health_judge_eq("ok", "eq:ok") == V5_HV_OK);
    CHECK(v5_health_judge_eq("failed", "eq:ok") == V5_HV_DOWN);
    CHECK(v5_health_judge_eq("unknown", "eq:up") == V5_HV_UNKNOWN);
    CHECK(v5_health_judge_eq("up", "eq:up") == V5_HV_OK);
    CHECK(v5_health_judge_eq("down", "eq:up") == V5_HV_DOWN);
    CHECK(v5_health_judge_eq("degraded", "eq:ok") == V5_HV_DEGRADED);
    CHECK(v5_health_judge_eq("", "eq:ok") == V5_HV_UNKNOWN);
    CHECK(v5_health_judge_eq("none", "eq:home") == V5_HV_DOWN);
    CHECK(v5_health_judge_eq("home", "eq:home") == V5_HV_OK);
    CHECK(v5_health_judge_lt(10, 15) == V5_HV_OK);
    CHECK(v5_health_judge_lt(15, 15) == V5_HV_DOWN);
    /* A delta pair judges movement, never one ping: the first sighting is
     * movement, traffic back is ok, offered-but-silent is down, and an
     * idle path is unknown - nothing was asked of it. */
    CHECK(v5_health_judge_delta(0, 999999, 999999, 120000) == V5_HV_OK);
    CHECK(v5_health_judge_delta(1, 119999, 119999, 120000) == V5_HV_OK);
    CHECK(v5_health_judge_delta(1, 120001, 119999, 120000) == V5_HV_DOWN);
    CHECK(v5_health_judge_delta(1, 120001, 120001, 120000) == V5_HV_UNKNOWN);

    /* Severity of a committed transition: the row's sev only for down. */
    {
        struct v5_health_check row;

        memset(&row, 0, sizeof(row));
        snprintf(row.sev, sizeof(row.sev), "SEV1");
        CHECK(strcmp(v5_health_severity_for(&row, V5_HV_DOWN), "SEV1") == 0);
        CHECK(strcmp(v5_health_severity_for(&row, V5_HV_DEGRADED), "SEV3") == 0);
        CHECK(strcmp(v5_health_severity_for(&row, V5_HV_OK), "SEV3") == 0);
    }

    /* The ledger row: R1.1 fields plus boot_id and uptime_ms, and a detail
     * full of tabs and newlines cannot break the one-row-one-line shape. */
    {
        struct v5_health_row_input in;
        char line[256];
        int n;

        memset(&in, 0, sizeof(in));
        in.ts = "2026-11-16T12:00:00Z";
        in.boot_id = "a1b2c3d4";
        in.uptime_ms = 4242;
        in.severity = "SEV2";
        in.category = "process";
        in.component = "service.v5state";
        in.duration_ms = 9090;
        in.evidence_ref = "health.json#service.v5state";
        in.detail = "value=ok->down\targv0=v5state matches=0\ninjected";
        n = v5_health_row_line(line, sizeof(line), &in);
        CHECK(n > 0);
        CHECK(strchr(line, '\n') == line + strlen(line) - 1);
        {
            char copy[256];
            char *fields[12];
            int nf = 0;
            char *save = NULL;
            char *tok;

            snprintf(copy, sizeof(copy), "%s", line);
            for (tok = strtok_r(copy, "\t", &save); tok != NULL && nf < 12;
                 tok = strtok_r(NULL, "\t", &save)) {
                fields[nf++] = tok;
            }
            CHECK(nf == 9); /* ts, boot_id, uptime_ms, severity, category,
                             * component, duration_ms, evidence_ref, detail */
            CHECK(strcmp(fields[3], "SEV2") == 0);
            CHECK(strcmp(fields[4], "process") == 0);
            CHECK(strcmp(fields[5], "service.v5state") == 0);
            CHECK(strstr(fields[8], "matches=0") != NULL);
        }
    }

    /* The per-source rate limit: a flood becomes suppressed=N, not rows. */
    {
        struct v5_health_rate r;

        memset(&r, 0, sizeof(r));
        for (int i = 0; i < 12; i++) {
            CHECK(v5_health_rate_allow(&r, 1000, 12) == 1);
        }
        CHECK(v5_health_rate_allow(&r, 2000, 12) == 0);
        CHECK(v5_health_rate_allow(&r, 3000, 12) == 0);
        CHECK(r.suppressed == 2);
        CHECK(v5_health_rate_allow(&r, 61000, 12) == 1);
        CHECK(r.suppressed == 2); /* the writer reports it on that row */
    }

    /* Retention bands (R1.3) and the no-RTC clock rule (board-facts 5). */
    CHECK(v5_health_retention_days("SEV1") == 90);
    CHECK(v5_health_retention_days("SEV2") == 30);
    CHECK(v5_health_retention_days("SEV3") == 7);
    CHECK(v5_health_ts_epoch("1970-01-01T00:00:00Z") == 0);
    CHECK(v5_health_ts_epoch("1969-12-31T23:59:59Z") == -1);
    CHECK(v5_health_ts_epoch("not a stamp") == -1);
    CHECK(v5_health_ts_epoch("2026-11-16T12:00:00Z") -
              v5_health_ts_epoch("2026-11-16T00:00:00Z") == 43200);
    CHECK(v5_health_clock_sane(0) == 0);
    CHECK(v5_health_clock_sane(v5_health_ts_epoch("2026-11-16T00:00:00Z")) == 1);

    /* R2: the ts column never fabricates 1970. A clockless boot names the
     * condition ("boot+<s>") so the retention audit reports the band as
     * undecidable instead of calling that fabricated date the oldest row;
     * a sane clock still writes the ISO stamp it round-trips through. */
    {
        char ts[32];

        CHECK(v5_health_ledger_ts(ts, sizeof(ts), 0, 4242) > 0);
        CHECK(strcmp(ts, "boot+4s") == 0);
        CHECK(v5_health_ts_epoch(ts) == -1);
        CHECK(v5_health_ledger_ts(ts, sizeof(ts), -5, 61000) > 0);
        CHECK(strcmp(ts, "boot+61s") == 0);
        {
            long long epoch = v5_health_ts_epoch("2026-11-21T12:34:56Z");

            CHECK(epoch > 0);
            CHECK(v5_health_ledger_ts(ts, sizeof(ts), epoch, 999000) > 0);
            CHECK(strcmp(ts, "2026-11-21T12:34:56Z") == 0);
            CHECK(v5_health_ts_epoch(ts) == epoch);
        }
        CHECK(v5_health_ledger_ts(ts, 4, 0, 4242) < 0); /* truncation refused */
        CHECK(v5_health_ledger_ts(NULL, 32, 0, 4242) < 0);
    }

    /* The registry parser: #default lines, derived columns, closed sets,
     * the producer rule, the duplicate rule, the event promise. */
    {
        struct v5_health_table t;
        char err[128];
        const char *ok_table =
            "#default dwell_ms 250\n"
            "#rate_rows_per_min 3\n"
            "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\tstaleness_ms\t"
            "dwell_ms\tcoalesce_ms\tsev\n"
            "service.v5state\tprocess\tL1\tpresent\tproc:v5state\t-\t-\t-\t-\t-\t-\tSEV1\n"
            "bearer.control\tclaim\tL1\teq:4\tfact:modem.md1\tv5modemd\t5000\t-\t9000\t-\t-\tSEV1\n";

        CHECK(v5_health_table_parse(&t, ok_table, err, sizeof(err)) == 0);
        CHECK(t.count == 2);
        CHECK(t.rate_rows_per_min == 3);
        CHECK(t.rows[0].cadence_ms == 1000);
        /* the default promise is cadence + dwell: a committed value must
         * hold the dwell before the plane shows it */
        CHECK(t.rows[0].max_detect_ms == 1250);
        CHECK(t.rows[0].staleness_ms == 3000);
        CHECK(t.rows[0].dwell_ms == 250);
        CHECK(strcmp(t.rows[0].verb, "none") == 0);
        CHECK(t.rows[0].verb_budget_max == 2 && t.rows[0].verb_budget_window_s == 3600);
        CHECK(strcmp(t.rows[0].excludes, "-") == 0);
        CHECK(t.rows[1].cadence_ms == 5000);
        CHECK(t.rows[1].max_detect_ms == 5250);
        CHECK(t.rows[1].staleness_ms == 9000);
        CHECK(strcmp(t.rows[1].producer, "v5modemd") == 0);

        CHECK(v5_health_table_parse(&t, "a.b\tprocess\tL9\tpresent\tproc:x\t-\t-\t-\t-\t-\t-\tSEV1\n",
                                    err, sizeof(err)) != 0);
        CHECK(v5_health_table_parse(&t,
                                    "a.b\tclaim\tL1\teq:4\tfact:modem.md1\t-\t-\t-\t-\t-\t-\tSEV1\n",
                                    err, sizeof(err)) != 0);
        CHECK(strstr(err, "no producer") != NULL);
        CHECK(v5_health_table_parse(&t,
                                    "a.b\tprocess\tL1\tpresent\tproc:x\t-\t-\t-\t-\t-\t-\tSEV1\n"
                                    "a.b\tprocess\tL1\tpresent\tproc:x\t-\t-\t-\t-\t-\t-\tSEV1\n",
                                    err, sizeof(err)) != 0);
        CHECK(strstr(err, "duplicate") != NULL);
        CHECK(v5_health_table_parse(&t,
                                    "a.b\tprocess\tL1\tpresent\tproc:x\t-\tevent\t-\t-\t-\t-\tSEV3\n",
                                    err, sizeof(err)) != 0);
        CHECK(strstr(err, "max_detect_ms") != NULL);
        /* a promise under cadence+dwell is not one the plane can keep */
        CHECK(v5_health_table_parse(&t,
                                    "a.b\tprocess\tL1\tpresent\tproc:x\t-\t1000\t500\t-\t2000\t-\tSEV3\n",
                                    err, sizeof(err)) != 0);
        CHECK(strstr(err, "promise") != NULL);
    }

    v5_health_budget_init(&b, 2, 10, 0);
    CHECK(v5_health_budget_may_restart(&b, 100) == 1);
    CHECK(v5_health_budget_may_restart(&b, 200) == 1);
    CHECK(v5_health_budget_may_restart(&b, 300) == 0);
    CHECK(b.exhausted == 1);
    CHECK(v5_health_budget_may_restart(&b, 11000) == 1); /* window reset */
    v5_health_budget_json(&b, json, sizeof(json));
    CHECK(strstr(json, "\"max\":2") != NULL);

    /* One /proc walk feeds every process row (ADR-0018). A roster slot is
     * either an exact cmdline - a unit's manifest exec plus args, which is what
     * tells an instance from a client of the same binary - or a bare argv[0]
     * token, for a launcher that builds its own cmdline. The walk excludes self
     * and ancestors, so the observer is attested back into any slot its own
     * cmdline matches: a judge is not absent from its own observation. */
    {
        struct lg_proc_roster r;
        struct lg_cmdline want;
        struct lg_cmdline own;
        char err[64];

        lg_proc_roster_init(&r);
        memset(&want, 0, sizeof(want));
        snprintf(want.argv[0], sizeof(want.argv[0]), "/v5-no-such-binary");
        want.argc = 1;
        CHECK(lg_proc_roster_add(&r, &want, LG_PROC_MATCH_EXACT) == 0);
        snprintf(want.argv[1], sizeof(want.argv[1]), "--not-a-client");
        want.argc = 2;
        CHECK(lg_proc_roster_add(&r, &want, LG_PROC_MATCH_EXACT) == 1);
        want.argc = 1;
        snprintf(want.argv[0], sizeof(want.argv[0]), "v5-no-such-argv0");
        CHECK(lg_proc_roster_add(&r, &want, LG_PROC_MATCH_ARGV0) == 2);
        CHECK(lg_proc_roster_scan(&r, err, sizeof(err)) == 0);
        CHECK(r.processes > 0);
        CHECK(lg_proc_roster_count(&r, 0) == 0);
        CHECK(lg_proc_roster_count(&r, 1) == 0);
        CHECK(lg_proc_roster_count(&r, 2) == 0);
        CHECK(lg_proc_roster_count(&r, -1) == 0);
        CHECK(lg_proc_roster_count(&r, 99) == 0);

        lg_proc_roster_init(&r);
        CHECK(lg_read_cmdline(getpid(), &own) == 0 && own.argc > 0);
        CHECK(lg_proc_roster_add(&r, &own, LG_PROC_MATCH_EXACT) == 0);
        CHECK(lg_proc_roster_scan(&r, err, sizeof(err)) == 0);
        CHECK(lg_proc_roster_count(&r, 0) == 1);

        lg_proc_roster_init(&r);
        want = own;
        want.argc = 1;
        CHECK(lg_proc_roster_add(&r, &want, LG_PROC_MATCH_ARGV0) == 0);
        CHECK(lg_proc_roster_scan(&r, err, sizeof(err)) == 0);
        CHECK(lg_proc_roster_count(&r, 0) == 1);

        for (int i = 1; i < LG_PROC_ROSTER_MAX; i++) {
            CHECK(lg_proc_roster_add(&r, &own, LG_PROC_MATCH_EXACT) == i);
        }
        CHECK(lg_proc_roster_add(&r, &own, LG_PROC_MATCH_EXACT) == -1);
        CHECK(lg_proc_roster_add(&r, NULL, LG_PROC_MATCH_EXACT) == -1);

        /* A process an instance forked carries the instance's argv, because a
         * fork does not exec. It is that instance's worker, not a second
         * instance: dnsmasq serves each TCP query in one, up to 30 at a time,
         * and "matches=31" for one healthy resolver was the 2026-11-25 false
         * down (docs/investigations/dnsmasq-workers.md). The parent is what
         * tells them apart. */
        {
            struct lg_proc_seen seen[4];
            int inst = -1;
            int work = -1;

            seen[0].pid = 10;
            seen[0].ppid = 1;       /* the instance */
            seen[1].pid = 11;
            seen[1].ppid = 10;      /* its worker */
            seen[2].pid = 12;
            seen[2].ppid = 10;      /* another */
            lg_proc_classify(seen, 3, &inst, &work);
            CHECK(inst == 1 && work == 2);
            seen[3].pid = 20;
            seen[3].ppid = 1;       /* a second instance, beside its own */
            lg_proc_classify(seen, 4, &inst, &work);
            CHECK(inst == 2 && work == 2);
            /* a worker whose parent is gone is something to report, not to
             * hide: it is the orphan that held the resolver's sockets */
            lg_proc_classify(seen + 1, 1, &inst, &work);
            CHECK(inst == 1 && work == 0);
            /* a parent that could not be read is not proof of a worker */
            seen[1].ppid = -1;
            lg_proc_classify(seen + 1, 1, &inst, &work);
            CHECK(inst == 1 && work == 0);
        }
        /* For real: a forked child keeps this test's own argv while it lives,
         * so a walk taken beside it must still find one instance. */
        {
            struct lg_proc_roster r;
            pid_t pids[4];
            int total = 0;
            pid_t child = fork();

            CHECK(child >= 0);
            if (child == 0) {
                usleep(900000);
                _exit(0);
            }
            usleep(150000);
            lg_proc_roster_init(&r);
            CHECK(lg_proc_roster_add(&r, &own, LG_PROC_MATCH_EXACT) == 0);
            CHECK(lg_proc_roster_scan(&r, err, sizeof(err)) == 0);
            CHECK(lg_proc_roster_count(&r, 0) == 1);
            CHECK(lg_proc_roster_workers(&r, 0) == 1);
            CHECK(lg_proc_roster_count(&r, -1) == 0 && lg_proc_roster_workers(&r, -1) == 0);
            CHECK(lg_proc_scan_with_observer(&own, pids, 4, &total, NULL, 0) == 0);
            CHECK(total == 1 && pids[0] == getpid());
            CHECK(lg_proc_ppid(getpid()) == getppid());
            {
                pid_t gone = fork();

                CHECK(gone >= 0);
                if (gone == 0) {
                    _exit(0);
                }
                CHECK(waitpid(gone, NULL, 0) == gone);
                CHECK(lg_proc_ppid(gone) == -1 || lg_proc_ppid(gone) != getppid());
            }
            CHECK(waitpid(child, NULL, 0) == child);
        }
    }
}

static void test_cfg(void)
{
    char dir[] = "/tmp/p2unit-cfgXXXXXX";
    char path[256];
    char legacy[256];
    char body[4096];
    struct v5_cfg_doc doc;
    struct v5_cfg_doc loaded;
    char err[220];

    CHECK(mkdtemp(dir) != NULL);
    CHECK(lg_path_join(path, sizeof(path), dir, "v5.json") == 0);
    CHECK(lg_path_join(legacy, sizeof(legacy), dir, "legacy.json") == 0);

    v5_cfg_init_doc(&doc);
    CHECK(v5_cfg_set_text(&doc, "lan.ip", "192.168.9.1", err, sizeof(err)) == 0);
    CHECK(v5_cfg_set_text(&doc, "lan.dhcp.enabled", "true", err, sizeof(err)) == 0);
    CHECK(v5_cfg_set_text(&doc, "lan.mtu", "1500", err, sizeof(err)) == 0);
    {
        const struct lg_json *node = v5_cfg_get_node(&doc, "lan.ip");
        CHECK(node != NULL && node->type == LG_JSON_STR);
        node = v5_cfg_get_node(&doc, "lan.dhcp.enabled");
        CHECK(node != NULL && node->type == LG_JSON_BOOL && node->boolean == 1);
        node = v5_cfg_get_node(&doc, "lan.mtu");
        CHECK(node != NULL && node->type == LG_JSON_NUM && lg_json_int(node, 0) == 1500);
    }
    CHECK(v5_cfg_save(path, &doc, err, sizeof(err)) == 0);
    CHECK(v5_cfg_delete(&doc, "lan.mtu", err, sizeof(err)) == 0);
    CHECK(v5_cfg_delete(&doc, "lan.mtu", err, sizeof(err)) == -1);
    v5_cfg_free_doc(&doc);

    v5_cfg_init_doc(&loaded);
    CHECK(v5_cfg_load(path, &loaded, err, sizeof(err)) == 1);
    CHECK(loaded.version == 1);
    {
        const struct lg_json *node = v5_cfg_get_node(&loaded, "lan.ip");
        CHECK(node != NULL && node->type == LG_JSON_STR);
        CHECK(node != NULL && strcmp(lg_json_str(node), "192.168.9.1") == 0);
    }
    CHECK(v5_cfg_validate(&loaded, err, sizeof(err)) == 0);

    /* backup -> mutate -> restore */
    CHECK(v5_cfg_set_text(&loaded, "lan.ip", "10.0.0.1", err, sizeof(err)) == 0);
    CHECK(v5_cfg_save(path, &loaded, err, sizeof(err)) == 0);
    CHECK(v5_cfg_backup(path, err, sizeof(err)) == 0);
    CHECK(v5_cfg_set_text(&loaded, "lan.ip", "172.16.0.1", err, sizeof(err)) == 0);
    CHECK(v5_cfg_save(path, &loaded, err, sizeof(err)) == 0);
    CHECK(v5_cfg_restore(path, err, sizeof(err)) == 0);
    v5_cfg_free_doc(&loaded);
    v5_cfg_init_doc(&loaded);
    CHECK(v5_cfg_load(path, &loaded, err, sizeof(err)) == 1);
    {
        const struct lg_json *node = v5_cfg_get_node(&loaded, "lan.ip");
        CHECK(node != NULL && strcmp(lg_json_str(node), "10.0.0.1") == 0);
    }
    v5_cfg_free_doc(&loaded);

    /* legacy bare object migrates on save */
    CHECK(write_text(legacy, "{\"wan\":{\"mode\":\"dhcp\"}}\n") == 0);
    v5_cfg_init_doc(&loaded);
    CHECK(v5_cfg_load(legacy, &loaded, err, sizeof(err)) == 1);
    CHECK(loaded.version == 0);
    {
        const struct lg_json *node = v5_cfg_get_node(&loaded, "wan.mode");
        CHECK(node != NULL && strcmp(lg_json_str(node), "dhcp") == 0);
    }
    CHECK(v5_cfg_save(legacy, &loaded, err, sizeof(err)) == 0);
    CHECK(read_text(legacy, body, sizeof(body)) == 0);
    CHECK(strstr(body, "\"schema\":\"v5.cfg.v1\"") != NULL);
    CHECK(strstr(body, "\"version\":1") != NULL);
    v5_cfg_free_doc(&loaded);

    /* Corrupt input must fail closed, not be silently accepted. */
    CHECK(write_text(path, "{not json") == 0);
    v5_cfg_init_doc(&loaded);
    CHECK(v5_cfg_load(path, &loaded, err, sizeof(err)) == -1);
    v5_cfg_free_doc(&loaded);
}

/* The manifests that ship in the image must be accepted by the same parser the
 * supervisor uses. A rejected file is a silently missing service: the v2 image
 * booted with v5health absent because its args value was longer than
 * LG_PATH_MAX (128) and v5manifest_parse refused it. */
static void test_real_manifests(const char *dir)
{
    struct lg_manifest m;
    char err[240];
    int rc;
    int file_count = 0;
    DIR *d;
    struct dirent *ent;
    const struct lg_service_spec *health;

    rc = lg_manifest_load_dir(dir, &m, err, sizeof(err));
    checks++;
    if (rc != 0) {
        fprintf(stderr, "FAIL %s: manifest load: %s\n", dir, err);
        failures++;
    }
    CHECK(m.count >= 3);
    CHECK(lg_manifest_find(&m, "v5logd") != NULL);
    CHECK(lg_manifest_find(&m, "v5state") != NULL);
    health = lg_manifest_find(&m, "v5health");
    CHECK(health != NULL);

    for (int i = 0; i < m.count; i++) {
        const struct lg_service_spec *s = &m.svc[i];
        CHECK(strlen(s->exec) > 1 && strlen(s->exec) < LG_PATH_MAX);
        for (int a = 0; a < s->argc; a++) {
            CHECK(strlen(s->args[a]) < LG_PATH_MAX);
        }
    }
    if (health != NULL) {
        int found = 0;
        for (int a = 0; a + 1 < health->argc; a++) {
            if (strcmp(health->args[a], "--incident-file") == 0 &&
                strcmp(health->args[a + 1], "/data/v5/incidents.tsv") == 0) {
                found = 1;
            }
        }
        CHECK(found);
        CHECK(health->respawn == LG_RESPAWN_ALWAYS);
        CHECK(health->required == 1);
    }
    {
        const struct lg_service_spec *state = lg_manifest_find(&m, "v5state");
        char probe[LG_PATH_MAX];
        CHECK(state != NULL && lg_service_is_socket_probe(state, probe, sizeof(probe)) == 1);
        CHECK(state != NULL && strcmp(probe, "/run/v5/state.sock") == 0);
    }
    {
        /* kill_group is the exception, named per unit: dnsmasq is the one
         * shipped unit that forks workers with its own argv. Every other
         * unit keeps the default, so a stop leaves its children to it. */
        const struct lg_service_spec *dns = lg_manifest_find(&m, "dnsmasq");
        int opted = 0;

        for (int i = 0; i < m.count; i++) {
            opted += m.svc[i].kill_group ? 1 : 0;
        }
        CHECK(dns != NULL && dns->kill_group == 1);
        CHECK(opted == 1);
    }

    /* The parser caps a whole value, so the raw args/exec/probe line must fit,
     * not just its individual tokens. */
    d = opendir(dir);
    CHECK(d != NULL);
    while (d != NULL && (ent = readdir(d)) != NULL) {
        char path[512];
        char body[8192];
        size_t namelen = strlen(ent->d_name);
        if (namelen < 5 || strcmp(ent->d_name + namelen - 4, ".svc") != 0) {
            continue;
        }
        file_count++;
        if (lg_path_join(path, sizeof(path), dir, ent->d_name) != 0) {
            CHECK(0);
            continue;
        }
        if (lg_read_file(path, body, sizeof(body), NULL) != 0) {
            CHECK(0);
            continue;
        }
        {
            char *save = NULL;
            char *line = strtok_r(body, "\n", &save);
            while (line != NULL) {
                char copy[1024];
                char *eq;
                snprintf(copy, sizeof(copy), "%.1000s", line);
                eq = strchr(copy, '=');
                if (eq != NULL) {
                    char *key;
                    char *value;
                    *eq = '\0';
                    key = lg_trim(copy);
                    value = lg_trim(eq + 1);
                    if (strcmp(key, "args") == 0 || strcmp(key, "exec") == 0 ||
                        strcmp(key, "probe") == 0 || strcmp(key, "depends") == 0) {
                        checks++;
                        if (strlen(value) >= LG_PATH_MAX) {
                            fprintf(stderr, "FAIL %s: %s value is %zu chars (limit %d)\n",
                                    ent->d_name, key, strlen(value), LG_PATH_MAX - 1);
                            failures++;
                        }
                    }
                }
                line = strtok_r(NULL, "\n", &save);
            }
        }
    }
    if (d != NULL) {
        (void)closedir(d);
    }
    /* No manifest may be skipped: parsed count must equal files on disk. */
    CHECK(file_count == m.count);
    printf("p2_unit: real manifests %s: files=%d parsed=%d\n", dir, file_count, m.count);
}


/* ADR-0036: a service with `probe = socket:PATH` is RUNNING but not ready
 * until the path accepts; deps gate on ready; the wait is bounded and the
 * release is visible. The core does no socket I/O, so the answer is fed. */
static void mk_spec(struct lg_service_spec *spec, const char *name,
                    const char *probe, const char *dep)
{
    memset(spec, 0, sizeof(*spec));
    snprintf(spec->name, sizeof(spec->name), "%s", name);
    snprintf(spec->exec, sizeof(spec->exec), "/bin/sleep");
    snprintf(spec->args[0], sizeof(spec->args[0]), "30");
    spec->argc = 1;
    spec->respawn = LG_RESPAWN_ALWAYS;
    spec->backoff_base_ms = 100;
    spec->backoff_max_ms = 5000;
    spec->stable_ms = 20000;
    spec->stop_timeout_ms = 1000;
    if (probe != NULL) {
        snprintf(spec->probe, sizeof(spec->probe), "%s", probe);
    }
    if (dep != NULL) {
        snprintf(spec->depends[0], sizeof(spec->depends[0]), "%s", dep);
        spec->ndepends = 1;
    }
}

static void test_supervisor_readiness(void)
{
    struct v5_super s;
    struct lg_service_spec spec;
    struct v5_super_action acts[8];
    char path[LG_PATH_MAX];
    char json[512];
    int idx_state, idx_netd, idx_web, n;

    /* 1. No probe: ready at spawn - the old contract, honestly kept. */
    v5_super_init(&s);
    mk_spec(&spec, "v5state", NULL, NULL);
    idx_state = v5_super_add(&s, &spec);
    mk_spec(&spec, "v5netd", "socket:/run/v5netd.sock", "v5state");
    idx_netd = v5_super_add(&s, &spec);
    mk_spec(&spec, "v5webd", "socket:/run/v5/webd.sock", "v5netd");
    idx_web = v5_super_add(&s, &spec);
    CHECK(idx_state == 0 && idx_netd == 1 && idx_web == 2);

    /* Before any spawn nothing is ready, so nothing with a dependency starts. */
    n = v5_super_plan(&s, 1000, acts, 8);
    CHECK(n == 1 && acts[0].index == idx_state); /* only v5state has no depends */

    v5_super_on_spawned(&s, idx_state, 4001, 1000);
    CHECK(s.svc[idx_state].ready == 1);
    n = v5_super_plan(&s, 1001, acts, 8);
    CHECK(n == 1 && acts[0].index == idx_netd); /* state ready => netd starts */

    /* 2. Probed service: RUNNING but not ready until the probe answers. */
    v5_super_on_spawned(&s, idx_netd, 4002, 1001);
    CHECK(s.svc[idx_netd].state == V5_SVC_RUNNING);
    CHECK(s.svc[idx_netd].ready == 0);
    CHECK(v5_super_probe_pending(&s, idx_netd, path, sizeof(path)) == 1);
    CHECK(strcmp(path, "/run/v5netd.sock") == 0);
    n = v5_super_plan(&s, 1002, acts, 8);
    CHECK(n == 0); /* v5webd waits: its dependency is not ready */

    CHECK(v5_super_on_probe(&s, idx_netd, 0, 1200) == 1); /* still waiting */
    n = v5_super_plan(&s, 1200, acts, 8);
    CHECK(n == 0);
    CHECK(v5_super_on_probe(&s, idx_state, 1, 1200) == -1); /* nothing to do */

    CHECK(v5_super_on_probe(&s, idx_netd, 1, 1300) == 0);  /* accept seen */
    CHECK(s.svc[idx_netd].ready == 1);
    n = v5_super_plan(&s, 1300, acts, 8);
    CHECK(n == 1 && acts[0].index == idx_web);

    CHECK(v5_super_service_json(&s, idx_netd, json, sizeof(json)) == 0);
    CHECK(strstr(json, "\"ready\":1") != NULL);
    CHECK(strstr(json, "\"probe_released\":0") != NULL);
    CHECK(strstr(json, "\"oneshot\":false") != NULL);
    {
        struct lg_service_spec one_spec;
        int idx_one;
        mk_spec(&one_spec, "v5disk", NULL, NULL);
        one_spec.respawn = LG_RESPAWN_NEVER;
        idx_one = v5_super_add(&s, &one_spec);
        CHECK(idx_one >= 0);
        CHECK(v5_super_service_json(&s, idx_one, json, sizeof(json)) == 0);
        CHECK(strstr(json, "\"oneshot\":true") != NULL);
    }

    /* 3. The wait is bounded: at the deadline the dependents are released,
     *    the release is visible, and the service stays RUNNING. */
    v5_super_init(&s);
    mk_spec(&spec, "v5state", NULL, NULL);
    idx_state = v5_super_add(&s, &spec);
    mk_spec(&spec, "v5netd", "socket:/run/v5netd.sock", "v5state");
    idx_netd = v5_super_add(&s, &spec);
    mk_spec(&spec, "v5webd", "socket:/run/v5/webd.sock", "v5netd");
    idx_web = v5_super_add(&s, &spec);
    v5_super_on_spawned(&s, idx_state, 4001, 0);
    v5_super_on_spawned(&s, idx_netd, 4002, 0);
    CHECK(v5_super_on_probe(&s, idx_netd, 0, V5_PROBE_TIMEOUT_MS - 1) == 1);
    CHECK(v5_super_on_probe(&s, idx_netd, 0, V5_PROBE_TIMEOUT_MS) == 2);
    CHECK(s.svc[idx_netd].ready == 1 && s.svc[idx_netd].probe_released == 1);
    CHECK(s.svc[idx_netd].state == V5_SVC_RUNNING);
    n = v5_super_plan(&s, V5_PROBE_TIMEOUT_MS, acts, 8);
    CHECK(n == 1 && acts[0].index == idx_web);
    CHECK(v5_super_service_json(&s, idx_netd, json, sizeof(json)) == 0);
    CHECK(strstr(json, "\"probe_released\":1") != NULL);

    /* 4. A respawn starts readiness over. */
    v5_super_on_spawned(&s, idx_netd, 4003, 20000);
    CHECK(s.svc[idx_netd].ready == 0 && s.svc[idx_netd].probe_released == 0);
    CHECK(v5_super_probe_pending(&s, idx_netd, path, sizeof(path)) == 1);
}

/* A restart asks first (2026-11-26). plan() is where a unit that must stop
 * turns STOPPING, arms the deadline and queues its SIGTERM, and the SIGKILL is
 * what the deadline adds. v5_super_request_restart used to set STOPPING
 * itself, so plan() never took that branch: the first action of every restart
 * the plane or a reload asked for was the kill, stop_timeout later, and no
 * unit was ever asked to shut down. On the box that left dnsmasq's forked
 * TCP workers alive with the resolver's sockets, and twenty replacements in
 * a row failed to bind for 146 s (docs/investigations/dnsmasq-workers.md). */
static void test_supervisor_restart_asks_first(void)
{
    struct v5_super s;
    struct lg_service_spec spec;
    struct v5_super_action acts[8];
    int n;

    /* 1. the unit honours the term: asked, exits, comes back at once */
    v5_super_init(&s);
    mk_spec(&spec, "polite", NULL, NULL);
    spec.stop_timeout_ms = 3000;
    CHECK(v5_super_add(&s, &spec) == 0);
    n = v5_super_plan(&s, 1000, acts, 8);
    CHECK(n == 1 && acts[0].kind == V5_ACTION_START);
    v5_super_on_spawned(&s, 0, 4242, 1000);
    CHECK(s.svc[0].state == V5_SVC_RUNNING && s.svc[0].pid == 4242);

    v5_super_request_restart(&s, 0, 2000);
    n = v5_super_plan(&s, 2000, acts, 8);
    CHECK(n == 1 && acts[0].kind == V5_ACTION_SIGTERM);
    CHECK(s.svc[0].state == V5_SVC_STOPPING && s.svc[0].pid == 4242);
    CHECK(s.svc[0].stop_deadline_ms == 5000);
    n = v5_super_plan(&s, 2500, acts, 8); /* the grace is the unit's */
    CHECK(n == 0);
    v5_super_on_exit(&s, 4242, 0, 2600);
    CHECK(s.svc[0].state == V5_SVC_STOPPED && s.svc[0].want_running == 1);
    CHECK(s.svc[0].restarts == 1);
    n = v5_super_plan(&s, 2600, acts, 8);
    CHECK(n == 1 && acts[0].kind == V5_ACTION_START);

    /* 2. the unit does not answer the term: the deadline is what kills it,
     *    once, and only then */
    v5_super_on_spawned(&s, 0, 4343, 2600);
    v5_super_request_restart(&s, 0, 3000);
    n = v5_super_plan(&s, 3000, acts, 8);
    CHECK(n == 1 && acts[0].kind == V5_ACTION_SIGTERM);
    n = v5_super_plan(&s, 5999, acts, 8);
    CHECK(n == 0);
    n = v5_super_plan(&s, 6000, acts, 8);
    CHECK(n == 1 && acts[0].kind == V5_ACTION_SIGKILL);
    n = v5_super_plan(&s, 6001, acts, 8);
    CHECK(n == 0);

    /* 3. a second restart while one is in flight stacks nothing */
    v5_super_request_restart(&s, 0, 6100);
    n = v5_super_plan(&s, 6100, acts, 8);
    CHECK(n == 0);
    v5_super_on_exit(&s, 4343, 9, 6200);
    n = v5_super_plan(&s, 6200, acts, 8);
    CHECK(n == 1 && acts[0].kind == V5_ACTION_START);

    /* 4. a restart of a stopped or backing-off unit is a plain start */
    v5_super_on_spawn_failed(&s, 0, 6200);
    CHECK(s.svc[0].state == V5_SVC_BACKOFF);
    v5_super_request_restart(&s, 0, 6300);
    n = v5_super_plan(&s, 6300, acts, 8);
    CHECK(n == 1 && acts[0].kind == V5_ACTION_START);
}

static void test_supervisor_takeover(void)
{
    char dir[] = "/tmp/v5-p2-takeover-XXXXXX";
    char pidfile[96], sock1[96], sock2[96], note[160];
    pid_t sink;
    FILE *f;
    int status;

    CHECK(mkdtemp(dir) != NULL);
    snprintf(pidfile, sizeof(pidfile), "%s/sink.pid", dir);
    snprintf(sock1, sizeof(sock1), "%s/log.sock", dir);
    snprintf(sock2, sizeof(sock2), "%s/state.sock", dir);

    /* pidfile parsing: absent, garbage, too small, absurd. */
    CHECK(v5_parse_pidfile("/nonexistent/v5/sink.pid") == -1);
    f = fopen(pidfile, "w"); CHECK(f != NULL); fputs("4242\n", f); fclose(f);
    CHECK(v5_parse_pidfile(pidfile) == 4242);
    f = fopen(pidfile, "w"); fputs("garbage\n", f); fclose(f);
    CHECK(v5_parse_pidfile(pidfile) == -1);
    f = fopen(pidfile, "w"); fputs("1\n", f); fclose(f);
    CHECK(v5_parse_pidfile(pidfile) == -1);
    f = fopen(pidfile, "w"); fputs("99999999\n", f); fclose(f);
    CHECK(v5_parse_pidfile(pidfile) == -1);

    /* absent pidfile: success without a signal, and the socket paths are
     * left alone - they may belong to a live v5logd/v5state this supervisor
     * must not disturb (host scenario shape). */
    remove(pidfile);
    f = fopen(sock1, "w"); fclose(f);
    f = fopen(sock2, "w"); fclose(f);
    note[0] = 'x';
    CHECK(v5_takeover_sink(pidfile, sock1, sock2, "p2_unit", note, sizeof(note)) == 0);
    CHECK(note[0] == '\0');
    CHECK(access(sock1, F_OK) == 0 && access(sock2, F_OK) == 0);

    /* stale pidfile (dead pid): the pidfile is consumed; the socket names are
     * NOT. They are not the pidfile's property - the bootstrap sink never
     * bound state.sock, and lg_unix_listen unlinks a stale log.sock itself
     * after a connect proves nobody is home (2026-11-22). */
    f = fopen(pidfile, "w"); CHECK(f != NULL);
    fputs("999999\n", f); fclose(f);
    CHECK(v5_takeover_sink(pidfile, sock1, sock2, "p2_unit", note, sizeof(note)) == 0);
    CHECK(note[0] == '\0');
    CHECK(access(pidfile, F_OK) != 0);
    CHECK(access(sock1, F_OK) == 0 && access(sock2, F_OK) == 0);

    /* live sink (double-forked so init reaps it, like the real bootstrap
     * sink): SIGTERMed, pidfile and sockets consumed. */
    {
        char innerpath[96];
        long inner;
        int n;

        snprintf(innerpath, sizeof(innerpath), "%s/inner.pid", dir);
        sink = fork();
        CHECK(sink >= 0);
        if (sink == 0) {
            pid_t g = fork();
            if (g == 0) {
                /* Bounded, not pause(): if the takeover ever fails to kill
                 * this grandchild (it once matched nothing because the
                 * runner's long argv[0] was capped mid-name), it must not
                 * outlive the test - a pause()ing orphan holds the pipe
                 * python is reading until its whole timeout expires, and
                 * then bleeds into the next run. 60 s is 20x the test. */
                for (int i = 0; i < 600; i++) {
                    (void)usleep(100000);
                }
                _exit(0);
            }
            if (g > 0) {
                FILE *w = fopen(innerpath, "w");
                if (w != NULL) {
                    fprintf(w, "%ld\n", (long)g);
                    fclose(w);
                }
            }
            _exit(g > 0 ? 0 : 1);
        }
        CHECK(waitpid(sink, &status, 0) == sink);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        f = fopen(innerpath, "r"); CHECK(f != NULL);
        n = fscanf(f, "%ld", &inner); fclose(f);
        CHECK(n == 1 && inner >= 2);
        f = fopen(pidfile, "w"); CHECK(f != NULL);
        fprintf(f, "%ld\n", inner); fclose(f);
        f = fopen(sock1, "w"); fclose(f);
        f = fopen(sock2, "w"); fclose(f);
        CHECK(v5_takeover_sink(pidfile, sock1, sock2, "p2_unit", note, sizeof(note)) == 0);
        CHECK(strncmp(note, "stopped bootstrap sink", 22) == 0);
        CHECK(access(pidfile, F_OK) != 0);
        /* The new sink owns the stale log.sock cleanup, not the takeover. */
        CHECK(access(sock1, F_OK) == 0 && access(sock2, F_OK) == 0);
    }
    rmdir(dir);
}

/* PID reuse (audit A9): a pidfile that names a live process which is NOT
 * the sink must be consumed without a signal - the old code killed
 * whatever owned the pid, on the strength of the pidfile alone. */
static void test_takeover_pid_reuse(void)
{
    char dir[] = "/tmp/v5p2reuseXXXXXX";
    char pidfile[96], note[64] = "", line[64];
    pid_t sh;
    int st;
    FILE *f;

    CHECK(mkdtemp(dir) != NULL);
    CHECK(lg_path_join(pidfile, sizeof(pidfile), dir, "sink.pid") == 0);

    /* A real, foreign process: /bin/sh sleeping. */
    sh = fork();
    CHECK(sh >= 0);
    if (sh == 0) {
        execl("/bin/sh", "sh", "-c", "sleep 30", (char *)NULL);
        _exit(127);
    }
    snprintf(line, sizeof(line), "%ld\n", (long)sh);
    f = fopen(pidfile, "w"); CHECK(f != NULL); fputs(line, f); fclose(f);

    CHECK(v5_takeover_sink(pidfile, "/no/such/log.sock", "/no/such/state.sock",
                           "v5logd", note, sizeof(note)) == 0);
    CHECK(strstr(note, "left alone") != NULL);
    CHECK(kill(sh, 0) == 0);            /* untouched */
    CHECK(access(pidfile, F_OK) != 0);  /* pidfile consumed either way */
    CHECK(kill(sh, SIGTERM) == 0);
    CHECK(waitpid(sh, &st, 0) == sh);
    rmdir(dir);
}

/* A one-shot v5state stub: binds `path` after `delay_ms`, answers one SET
 * with `reply`, and exits. It pins both halves of lg_state_push_when_ready -
 * the socket that appears late (the boot case) and the live refusal a caller
 * must not spin on. */
static pid_t state_stub(const char *path, const char *reply, int delay_ms)
{
    pid_t pid = fork();
    char err[64];
    char line[192];
    int fd;
    int c = -1;

    if (pid != 0) {
        return pid;
    }
    if (delay_ms > 0) {
        (void)usleep((useconds_t)delay_ms * 1000);
    }
    fd = lg_unix_listen(path, 4, err, sizeof(err));
    if (fd < 0) {
        _exit(1);
    }
    /* lg_unix_listen hands back a non-blocking listener, so accept needs a
     * readiness wait - the same shape every caller of it uses. */
    for (int i = 0; i < 40; i++) {
        struct pollfd p;
        p.fd = fd;
        p.events = POLLIN;
        p.revents = 0;
        if (poll(&p, 1, 250) > 0 && (p.revents & POLLIN) != 0) {
            c = accept(fd, NULL, NULL);
            if (c >= 0) {
                break;
            }
        }
    }
    if (c >= 0) {
        if (lg_recv_line(c, line, sizeof(line), 2000) == 0) {
            (void)lg_send_line(c, reply);
        }
        (void)close(c);
    }
    (void)close(fd);
    _exit(0);
}

static void test_state_push(void)
{
    char dir[] = "/tmp/v5p2pushXXXXXX";
    char sock[96];
    unsigned long long t0;
    pid_t pid;
    int st;

    CHECK(mkdtemp(dir) != NULL);
    CHECK(lg_path_join(sock, sizeof(sock), dir, "state.sock") == 0);

    /* The socket appears while the caller waits: v5state is started beside the
     * publisher, and a one-shot push that arrives first used to be lost for a
     * whole renewal interval (2026-11-19: uplink.login read unknown for 420 s). */
    pid = state_stub(sock, "OK", 300);
    CHECK(pid > 0);
    t0 = lg_mono_ms();
    CHECK(lg_state_push_when_ready(sock, "uplink.wan.state", "ok", 500, 5000) == 0);
    CHECK(lg_mono_ms() - t0 >= 200);
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* A live socket that refuses the value: waiting does not make it right. */
    pid = state_stub(sock, "ERR bad key", 0);
    CHECK(pid > 0);
    t0 = lg_mono_ms();
    CHECK(lg_state_push_when_ready(sock, "k", "v", 500, 5000) == -1);
    CHECK(lg_mono_ms() - t0 < 1500);
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* Nobody listening at all: the budget is spent once, then the caller keeps
     * its own cadence instead of blocking for ever. */
    CHECK(unlink(sock) == 0);
    t0 = lg_mono_ms();
    CHECK(lg_state_push_when_ready(sock, "k", "v", 200, 600) == -1);
    CHECK(lg_mono_ms() - t0 >= 500);
    rmdir(dir);
}

/* Audit A2 + the line-protocol smuggling shape (2026-11-21). */
static void test_ipc_endpoint_guard(void)
{
    char dir[] = "/tmp/v5p2ipcXXXXXX";
    char sock[96];
    char err[64] = "";
    int fd, fd2, sv[2];

    CHECK(mkdtemp(dir) != NULL);
    CHECK(lg_path_join(sock, sizeof(sock), dir, "guard.sock") == 0);

    /* Fresh path: listening works. */
    fd = lg_unix_listen(sock, 4, err, sizeof(err));
    CHECK(fd >= 0);

    /* A second listener on the same path must FAIL - the old unlink-first
     * let it steal the endpoint from a live instance (the amplifier of the
     * 2026-11-13 double-supervisor storm). */
    fd2 = lg_unix_listen(sock, 4, err, sizeof(err));
    CHECK(fd2 < 0);
    CHECK(strstr(err, "another instance") != NULL);

    /* A dead socket file (listener closed, file left behind) is claimable
     * again: connect answers ECONNREFUSED, unlink is safe. */
    CHECK(close(fd) == 0);
    fd = lg_unix_listen(sock, 4, err, sizeof(err));
    CHECK(fd >= 0);
    CHECK(close(fd) == 0);
    CHECK(unlink(sock) == 0);

    /* A non-socket file in the way is stale junk, not a live listener. */
    {
        FILE *f = fopen(sock, "w");
        CHECK(f != NULL);
        fclose(f);
    }
    fd = lg_unix_listen(sock, 4, err, sizeof(err));
    CHECK(fd >= 0);
    CHECK(close(fd) == 0);
    CHECK(unlink(sock) == 0);

    /* One line means one line: lg_send_line appends the terminator, so an
     * embedded '\n' or '\r' is a smuggled second command, refused at the
     * chokepoint every client funnels through (a v5ctl argv can carry one). */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(lg_send_line(sv[0], "SET k=v") == 0);
    CHECK(lg_send_line(sv[0], "SET k=v\nQUIT") == -1);
    CHECK(lg_send_line(sv[0], "SET k=v\rBOOT") == -1);
    CHECK(close(sv[0]) == 0 && close(sv[1]) == 0);

    rmdir(dir);
}

/* Write a file that holds a NUL, as /proc/<pid>/cmdline does. */
static void write_bytes_raw(const char *path, const char *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

    if (fd >= 0) {
        if (write(fd, data, len) < 0) {
            /* the CHECKs below say what a missing venue file costs */
        }
        close(fd);
    }
}

static size_t count_prefix(const char *dir, const char *prefix)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    size_t n = 0;

    if (d == NULL) {
        return 0;
    }
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, prefix, strlen(prefix)) == 0) {
            n++;
        }
    }
    closedir(d);
    return n;
}

static size_t count_str(const char *text, const char *needle)
{
    size_t n = 0;
    const char *p = text;

    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += strlen(needle);
    }
    return n;
}

/* One task of the venue's /proc: its stat line and what it has beside it. */
static void snap_task(const char *proc, const char *pid, const char *stat, const char *comm,
                      const char *wchan, const char *cmdline, size_t cmd_len, const char *stack)
{
    char dir[420], path[520];

    snprintf(dir, sizeof dir, "%s/%s", proc, pid);
    CHECK(mkdir(dir, 0700) == 0);
    snprintf(path, sizeof path, "%s/stat", dir);
    write_text(path, stat);
    if (comm != NULL) {
        snprintf(path, sizeof path, "%s/comm", dir);
        write_text(path, comm);
    }
    if (wchan != NULL) {
        snprintf(path, sizeof path, "%s/wchan", dir);
        write_text(path, wchan);
    }
    if (cmdline != NULL) {
        snprintf(path, sizeof path, "%s/cmdline", dir);
        write_bytes_raw(path, cmdline, cmd_len);
    }
    if (stack != NULL) {
        snprintf(path, sizeof path, "%s/stack", dir);
        write_text(path, stack);
    }
}

/* The evidence snapshot (2026-11-23): what a serious row leaves behind.
 *
 * The box wedged and the reboot took the only copy of what was wrong. The
 * venue is a /proc of three tasks - two in an uninterruptible wait and one
 * asleep, whose name holds spaces - and a ring file whose first line is a
 * fragment of an older one. What must hold: the D tasks are listed with
 * their stacks in pid order and the asleep one is not, a stack is cut at its
 * bound, the ring keeps its tail and drops the fragment, the file stays
 * inside its size, and only the newest few exist. */
static void test_health_snapshot(void)
{
    static char dir[] = "/tmp/v5-snap-XXXXXX";
    char proc[300], led[300], ring[300], ldir[300], path[420];
    static char stack[2048];
    char text[V5_SNAPSHOT_MAX_BYTES + 16];
    FILE *fp;
    long long bytes;
    size_t n;

    CHECK(mkdtemp(dir) != NULL);
    CHECK(lg_path_join(proc, sizeof proc, dir, "proc") == 0);
    CHECK(mkdir(proc, 0700) == 0);
    CHECK(lg_path_join(ring, sizeof ring, dir, "kmsg") == 0);
    snprintf(path, sizeof path, "%s/data", dir);
    CHECK(mkdir(path, 0700) == 0);
    snprintf(path, sizeof path, "%s/data/v5", dir);
    CHECK(mkdir(path, 0700) == 0);
    CHECK(snprintf(ldir, sizeof ldir, "%s/data/v5", dir) < (int)sizeof ldir);
    CHECK(snprintf(led, sizeof led, "%s/data/v5/incidents.tsv", dir) < (int)sizeof led);

    /* pid 7: a daemon in D, a stack longer than the bound, an argv. */
    stack[0] = '\0';
    for (int i = 1; i <= 30; i++) {
        char line[64];

        snprintf(line, sizeof line, "[<0>] st7-line-%02d+0x10/0x20\n", i);
        strcat(stack, line);
    }
    snap_task(proc, "7", "7 (hostapd) D 1 7 7 0 -1 4194560 1234 0 0 0 1 2 3\n", "hostapd\n",
              "rtnl_lock\n", "hostapd\0/data/v5/run/hostapd-5g.conf\0", 37, stack);
    /* pid 10: a kernel thread in D, no command line at all. */
    snap_task(proc, "10", "10 (kworker/0:1) D 1 0 0 0 -1 2129920 0 0 0 0 0 0\n", "kworker/0:1\n",
              "worker_thread\n", NULL, 0,
              "[<0>] k10-a+0x8/0x30\n[<0>] k10-b+0x4/0x100\n");
    /* pid 42: asleep, and a name with spaces inside the parentheses. */
    snap_task(proc, "42", "42 (a name with spaces) S 1 0 0 0 -1 4194560 99 0 0 0\n", NULL, NULL,
              NULL, 0, NULL);
    snprintf(path, sizeof path, "%s/loadavg", proc);
    write_text(path, "1.10 1.22 1.20 1/184 23997\n");
    {
        static char ring_text[24 * 1024];

        /* Larger than the window the snapshot keeps, so what it keeps begins
         * in the middle of a record. */
        strcpy(ring_text, "fragment-of-an-older-line\n");
        for (int i = 0; i < 300; i++) {
            char line[80];

            snprintf(line, sizeof line, "6,%d,17846.0%03d,-;filler record %d of the ring\n",
                     100 + i, i, i);
            strcat(ring_text, line);
        }
        strcat(ring_text, "6,400,17846.036590,-;ring-middle-line\n"
                          "6,401,17846.036900,-;ring-last-line without a newline");
        write_text(ring, ring_text);
    }

    /* The policy: never for SEV3, SEV1 and SEV2 once per gap. */
    CHECK(v5_snapshot_due(3, 1000, 0, 0) == 0);
    CHECK(v5_snapshot_due(0, 1000, 0, 0) == 0);
    CHECK(v5_snapshot_due(2, 1000, 0, 0) == 1);
    CHECK(v5_snapshot_due(2, 1000 + V5_SNAPSHOT_GAP_MS - 1, 1, 1000) == 0);
    CHECK(v5_snapshot_due(2, 1000 + V5_SNAPSHOT_GAP_MS, 1, 1000) == 1);
    CHECK(v5_snapshot_due(1, 5, 1, 0) == 0);
    CHECK(v5_snapshot_due(1, V5_SNAPSHOT_GAP_MS, 1, 0) == 1);

    /* No ledger to write beside: 0, and no file. */
    CHECK(v5_snapshot_write(NULL, proc, ring, "h\n", 5) == 0);
    CHECK(v5_snapshot_write("", proc, ring, "h\n", 5) == 0);
    CHECK(count_prefix(ldir, "incidents.tsv.snapshot-") == 0);

    bytes = v5_snapshot_write(led, proc, ring, "check=web.serve sev=SEV2 detail=age_ms=17118", 1000);
    CHECK(bytes > 0);
    CHECK(bytes <= V5_SNAPSHOT_MAX_BYTES);
    CHECK(snprintf(path, sizeof path, "%s.snapshot-%013llu", led, 1000ULL) < (int)sizeof path);
    fp = fopen(path, "r");
    CHECK(fp != NULL);
    if (fp != NULL) {
        n = fread(text, 1, sizeof text - 1, fp);
        text[n] = '\0';
        fclose(fp);
        CHECK((long long)n == bytes);
        CHECK(strncmp(text, "=== v5.health.snapshot.v1 ts=", 29) == 0);
        CHECK(strstr(text, "boot_ms=1000\n") != NULL);
        CHECK(strstr(text, "check=web.serve sev=SEV2 detail=age_ms=17118\n") != NULL);
        CHECK(strstr(text, "loadavg: 1.10 1.22 1.20 1/184 23997\n") != NULL);
        CHECK(strstr(text, "== tasks in D state: 2\n") != NULL);
        {
            char *p7 = strstr(text, "== pid 7 wchan=rtnl_lock name=hostapd "
                                    "cmd=hostapd /data/v5/run/hostapd-5g.conf\n");
            char *p10 = strstr(text, "== pid 10 wchan=worker_thread name=kworker/0:1 "
                                     "cmd=[kernel thread]\n");

            CHECK(p7 != NULL);
            CHECK(p10 != NULL);
            CHECK(p7 != NULL && p10 != NULL && p7 < p10);
            CHECK(strstr(text, "pid 42") == NULL);
            CHECK(strstr(text, "spaces") == NULL);
        }
        /* A stack is cut at its line bound; a short one is whole. */
        CHECK(count_str(text, "st7-line-") == V5_SNAPSHOT_STACK_LINES);
        CHECK(strstr(text, "st7-line-24+0x10") != NULL);
        CHECK(strstr(text, "st7-line-25") == NULL);
        CHECK(strstr(text, "k10-a+0x8/0x30\n") != NULL && strstr(text, "k10-b+0x4/0x100\n") != NULL);
        /* The ring keeps its tail and drops the fragment it begins with. */
        CHECK(strstr(text, "ring-middle-line\n") != NULL);
        CHECK(strstr(text, "ring-last-line without a newline\n") != NULL);
        CHECK(strstr(text, "fragment-of-an-older-line") == NULL);
        CHECK(strstr(text, "filler record 0 of the ring") == NULL);
        CHECK(strstr(text, "not its tail") == NULL);
        CHECK(strstr(text, "[truncated") == NULL);
    }

    /* Only the newest exist, named by time, and no temporary is left. */
    for (unsigned long long ms = 2000; ms <= 10000; ms += 1000) {
        CHECK(v5_snapshot_write(led, proc, ring, "again", ms) > 0);
    }
    CHECK(count_prefix(ldir, "incidents.tsv.snapshot-") == V5_SNAPSHOT_KEEP);
    CHECK(count_prefix(ldir, "incidents.tsv.snapshot-0000000001000") == 0);
    CHECK(count_prefix(ldir, "incidents.tsv.snapshot-0000000004000") == 0);
    CHECK(count_prefix(ldir, "incidents.tsv.snapshot-0000000005000") == 1);
    CHECK(count_prefix(ldir, "incidents.tsv.snapshot-0000000010000") == 1);
    CHECK(count_prefix(ldir, "incidents.tsv.snapshot-") == V5_SNAPSHOT_KEEP);
}

/* ADR-0018 amendment 2026-11-23: an age: row reads the wall clock once.
 *
 * The numbers are the boot of 2026-11-23T11:35Z, from the box's ledger and
 * log. The box has no RTC, so the clock starts at the epoch: v5statsd touched
 * its beat at +31.270 s and the plane seeded at +31.680 s, both under that
 * clock (wall minus monotonic = 0). At +42 s v5timed stepped the clock
 * ("time stepped via ntp.aliyun.com offset=1795433702788ms"). The old judge
 * - wall clock now minus mtime - then read the beat 1795433671518 ms old at
 * +44.710 s and wrote a SEV2 that was no incident; it did so at seventeen boots
 * of seventeen on record, and at two of them it caught web.serve inside the
 * dwell. */
static void test_health_age_step(void)
{
    const long long OFF = 1795433702788LL; /* wall minus monotonic after the step */
    const unsigned long long BEAT_BOUND = 180000ULL;
    const unsigned long long SERVE_BOUND = 15000ULL;
    struct v5_health_age a;
    unsigned long long age = 999999;

    /* the beat across the step: the same age the monotonic clock gives */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, 31270, 31680, 0, &age) == 1);
    CHECK(age == 410);
    CHECK(v5_health_age_of(&a, 31270, 42680, OFF, &age) == 1);
    CHECK(age == 11410);
    CHECK(v5_health_age_of(&a, 31270, 44710, OFF, &age) == 1);
    CHECK(age == 13440);
    CHECK(v5_health_judge_lt(age, BEAT_BOUND) == V5_HV_OK);
    /* the next sample, +60 s after the last, stamped by the new clock */
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 91270), 91680, OFF, &age) == 1);
    CHECK(age == 410);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 91270), 120000, OFF, &age) == 1);
    CHECK(age == 28730);

    /* a producer that stopped before the step is still caught: the age is
     * the monotonic one, so the bound is crossed at the same instant */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, 31270, 31680, 0, &age) == 1);
    CHECK(v5_health_age_of(&a, 31270, 211269, OFF, &age) == 1);
    CHECK(age == 179999);
    CHECK(v5_health_judge_lt(age, BEAT_BOUND) == V5_HV_OK);
    CHECK(v5_health_age_of(&a, 31270, 211270, OFF, &age) == 1);
    CHECK(age == 180000);
    CHECK(v5_health_judge_lt(age, BEAT_BOUND) == V5_HV_DOWN);

    /* web.serve: the loop touched at +39.632 s, the step came at +42 s, the
     * next touch is the new clock's. The old judge read 1795433663156 ms. */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, 34632, 34680, 0, &age) == 1);
    CHECK(v5_health_age_of(&a, 39632, 40000, 0, &age) == 1);
    CHECK(age == 368);
    CHECK(v5_health_age_of(&a, 39632, 44600, OFF, &age) == 1);
    CHECK(age == 4968);
    CHECK(v5_health_judge_lt(age, SERVE_BOUND) == V5_HV_OK);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 44632), 45000, OFF, &age) == 1);
    CHECK(age == 368);
    /* and a loop that stopped at +39.632 s is down at 15 s, step or no step */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, 39632, 40000, 0, &age) == 1);
    CHECK(v5_health_age_of(&a, 39632, 54631, OFF, &age) == 1);
    CHECK(v5_health_judge_lt(age, SERVE_BOUND) == V5_HV_OK);
    CHECK(v5_health_age_of(&a, 39632, 54632, OFF, &age) == 1);
    CHECK(v5_health_judge_lt(age, SERVE_BOUND) == V5_HV_DOWN);

    /* A touch in the same observation interval as the step cannot be placed
     * in either clock: it is dated at the observation, so it reads younger
     * than the truth by less than one interval. Before the step (truth 550): */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, 39000, 40000, 0, &age) == 1);
    CHECK(age == 1000);
    CHECK(v5_health_age_of(&a, 40500, 41050, OFF, &age) == 1);
    CHECK(age == 0);
    CHECK(v5_health_age_of(&a, 40500, 42050, OFF, &age) == 1);
    CHECK(age == 1000);
    /* after it (truth 30) */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, 39000, 40000, 0, &age) == 1);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 41020), 41050, OFF, &age) == 1);
    CHECK(age == 0);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 41020), 46050, OFF, &age) == 1);
    CHECK(age == 5000);

    /* A step backwards, the plane awake for it (600 s back at +99.4 s). */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 98000), 99000, OFF, &age) == 1);
    CHECK(age == 1000);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 99200), 100000, OFF - 600000, &age) == 1);
    CHECK(age == 0); /* truth 800 */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 98000), 99000, OFF, &age) == 1);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF - 600000 + 99900), 100000, OFF - 600000,
                           &age) == 1);
    CHECK(age == 0); /* truth 100 */
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF - 600000 + 105000), 105050, OFF - 600000,
                           &age) == 1);
    CHECK(age == 50); /* the offset steady again: placed exactly */

    /* A plane that started after the step: the epoch mtime is not an age.
     * Unknown - never down - until the producer touches again. */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, 31270, 31680, OFF, &age) == 0);
    CHECK(v5_health_age_of(&a, 31270, 60000, OFF, &age) == 0);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 61390), 61680, OFF, &age) == 1);
    CHECK(age == 290);
    /* an mtime ahead of the clock (a backward step the plane slept through) */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 1000001), 1000000, OFF, &age) == 0);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 1000900), 1001000, OFF, &age) == 1);
    CHECK(age == 100);

    /* A marker already stale when the plane starts still lands in down. */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 810000), 1000000, OFF, &age) == 1);
    CHECK(age == 190000);
    CHECK(v5_health_judge_lt(age, BEAT_BOUND) == V5_HV_DOWN);
    /* A changed mtime the steady clock did not write since the last look (a
     * file copied with its old stamp) is not a touch: unknown until one. */
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 5000), 1001000, OFF, &age) == 0);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 5000), 1002000, OFF, &age) == 0);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 1002500), 1003000, OFF, &age) == 1);
    CHECK(age == 500);
    /* A touch dated just before the previous look's own clock sample is one
     * that look did not see - the two samples are microseconds apart and each
     * is cut to milliseconds - so the lower bound carries that much slack.
     * Without it a rewrite of state.json in that window read "a clock this
     * plane never saw" (measured on the box: four in seventy-five seconds). */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 980000), 1000000, OFF, &age) == 1);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 999990), 1000200, OFF, &age) == 1);
    CHECK(age == 210);
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 980000), 1000000, OFF, &age) == 1);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 999970), 1000200, OFF, &age) == 0);

    /* Sampling jitter is not a step; a real one is. */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 98000), 99000, OFF, &age) == 1);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 1 + 99900), 100000, OFF + 1, &age) == 1);
    CHECK(age == 100);
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 98000), 99000, OFF, &age) == 1);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 21 + 99900), 100000, OFF + 21, &age) == 1);
    CHECK(age == 0);

    /* A missing marker forgets what was seen: the next one is a first
     * sighting with its real age. */
    memset(&a, 0, sizeof(a));
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 98000), 99000, OFF, &age) == 1);
    v5_health_age_forget(&a);
    CHECK(a.seen == 0);
    CHECK(v5_health_age_of(&a, (unsigned long long)(OFF + 49000), 50000, OFF, &age) == 1);
    CHECK(age == 1000);

    CHECK(v5_health_age_of(NULL, 1, 1, 0, &age) == 0);
    CHECK(v5_health_age_of(&a, 1, 1, 0, NULL) == 0);
    v5_health_age_forget(NULL);
}

int main(int argc, char **argv)
{
    const char *manifest_dir = argc > 1 ? argv[1] : "rootfs/etc/v5/services";

    test_json();
    test_manifest();
    test_identity();
    test_backoff();
    test_logd();
    test_log_text_level();
    test_exit_names();
    test_logd_kmsg();
    test_logd_retention();
    test_incident_intake();
    test_health_intake_parse();
    test_state();
    test_observer_scan();
    test_health();
    test_state_push();
    test_ipc_endpoint_guard();
    test_health_snapshot();
    test_health_age_step();
    test_cfg();
    test_supervisor_readiness();
    test_supervisor_restart_asks_first();
    test_supervisor_takeover();
    test_takeover_pid_reuse();
    test_real_manifests(manifest_dir);
    printf("p2_unit: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
