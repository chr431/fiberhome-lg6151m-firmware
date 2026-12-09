/* test_pluginhost - the plugin host, bare (ADR-0054, the design's sections 3,
 * 6 and 11).
 *
 * The host is started the way the runner starts it - one start record on
 * descriptor 3 of a SOCK_SEQPACKET pair - but without the sandbox, which has
 * its own suite. This program plays the runner: it answers each call as its
 * case says, and judges what the host said, in what order, and how it ended.
 * The scripts are packages under tests/unit/c/plugin_cases/, a directory to a
 * case.
 *
 * The budget cases pass small limits in the start record and assert the name
 * each one ends with - never a time (test-discipline R3).
 * Usage: test_pluginhost <the host binary> <the cases directory>
 */
#define _GNU_SOURCE
#include "pluginproto.h"
#include "netjson.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define RECV_MS 8000                /* a case that ends, ends long before this */
#define CALLS_BYTES (128 * 1024)

static const char *g_host;
static const char *g_cases;
static int g_checks, g_failures, g_verbose;
/* A case that is still waiting for its expectation: the suite fails on it,
 * so none is left unjudged by mistake. */
static const char g_tbd[1];
#define TBD g_tbd

static void ok(void)
{
    g_checks++;
}

static void bad(const char *fmt, ...)
{
    va_list ap;

    g_checks++;
    g_failures++;
    printf("FAIL ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

static void expect(const char *name, const char *what, const char *got, const char *want)
{
    char label[256];

    snprintf(label, sizeof(label), "%s: %s", name, what);
    if (got == NULL) {
        got = "(none)";
    }
    if (want == NULL) {
        want = "(none)";
    }
    if (strcmp(got, want) == 0) {
        ok();
    } else {
        bad("%s:\n    want %s\n    got  %s", label, want, got);
    }
}

/* ---- the cases ------------------------------------------------------------ */

/* What the runner answers a call. */
struct reply {
    const char *op;             /* the call it is for; "" for any */
    int ok;
    const char *code;           /* a refusal's */
    const char *text;
    int budget;                 /* a refusal that names a limit */
    const char *members;        /* an answer's other members, with the comma */
};

struct testcase {
    const char *name;           /* the package's directory */
    const char *state;          /* the last run's state; NULL: none */
    long instructions;          /* 0: the shipped limit */
    long memory;                /* bytes; 0: the shipped limit */
    const struct reply *replies;/* in the order the calls come; the last repeats */
    const char *result;         /* the record the host must end with; NULL: none */
    int status;                 /* how the host must exit */
    const char *calls;          /* every call in order, a newline between */
};

#define DEFAULT_CONFIG "{\"mode\":\"pppoe\",\"ttl_s\":600,\"ratio\":0.5,\"name\":\"wan\",\"on\":true}"
#define PROBE_204 ",\"status\":204,\"headers\":{},\"body\":\"\",\"truncated\":false," \
    "\"url\":\"http://192.0.2.1/probe\""
#define BUDGET_STEPS "{\"op\":\"fail\",\"text\":\"budget_instructions: the script ran past " \
    "its 200000 instructions\"}"
#define BUDGET_MEMORY "{\"op\":\"fail\",\"text\":\"budget_memory: the script asked for more " \
    "than its 524288 bytes\"}"
static const struct reply r_any = { "", 1, NULL, NULL, 0, NULL };
static const struct reply r_ok[] = {
    {"", 1, NULL, NULL, 0, NULL},
    {NULL, 0, NULL, NULL, 0, NULL}
};
static const struct reply r_probe_204[] = {
    {"http", 1, NULL, NULL, 0, PROBE_204},
    {NULL, 0, NULL, NULL, 0, NULL}
};
static const struct reply r_http[] = {
    {"http", 1, NULL, NULL, 0, ",\"status\":200,\"headers\":{\"content-type\":\"text/html\"},"
                              "\"body\":\"<b>hi</b>\",\"truncated\":false,"
                              "\"url\":\"http://192.0.2.1/probe\""},
    {"http", 1, NULL, NULL, 0, ",\"status\":200,\"headers\":{},\"body\":\"\",\"truncated\":false,"
                              "\"url\":\"http://192.0.2.1/login\""},
    {"http", 1, NULL, NULL, 0, ",\"status\":200,\"headers\":{},\"body\":\"\",\"truncated\":true,"
                              "\"url\":\"http://192.0.2.1/x\""},
    {"http", 1, NULL, NULL, 0, PROBE_204},
    {NULL, 0, NULL, NULL, 0, NULL}
};
static const struct reply r_eap[] = {
    {"eap_send", 1, NULL, NULL, 0, NULL},
    {"eap_recv", 1, NULL, NULL, 0, ",\"data\":\"AQID\""},
    {"eap_recv", 1, NULL, NULL, 0, NULL},
    {NULL, 0, NULL, NULL, 0, NULL}
};
static const struct reply r_refused[] = {
    {"http", 0, "http_refused", "the address is inside the LAN", 0, NULL},
    {NULL, 0, NULL, NULL, 0, NULL}
};
static const struct reply r_budget[] = {
    {"http", 0, "http_refused", "the run has spent its 32 requests", 1, NULL},
    {NULL, 0, NULL, NULL, 0, NULL}
};

static char g_long_result[1024];     /* fail_long's expectation, made in main */

static const struct testcase g_tests[] = {
    {"surface", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"_G _VERSION assert collectgarbage coroutine error "
     "getmetatable ipairs load math next pairs pcall rawequal rawget rawlen rawset select "
     "setmetatable string table tonumber tostring type utf8 v5 warn xpcall\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"load=function warn=function pack=function\"}\n"
     "{\"id\":3,\"op\":\"log\",\"text\":\"dump=nil io=nil os=nil package=nil debug=nil require=nil "
     "dofile=nil loadfile=nil print=nil\"}"},
    {"readonly", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"set=false false why=main.lua:2: v5: this table is read-only|main.lua:3: v5: this table is read-only\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"keys=mode,name,on,ratio,ttl_s mode=pppoe n=0\"}"},
    {"facts", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"event=boot synced=true\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"link=wan,wire,eth1,192.0.2.10,24,192.0.2.53,192.0.2.53;192.0.2.54\"}\n"
     "{\"id\":3,\"op\":\"log\",\"text\":\"config=pppoe,600,wan,true\"}\n"
     "{\"id\":4,\"op\":\"log\",\"text\":\"types=integer,float,boolean,nil\"}\n"
     "{\"id\":5,\"op\":\"log\",\"text\":\"now=integer table\"}"},
    {"plan", NULL, 0, 0, r_probe_204, "{\"op\":\"plan\",\"plan\":{\"ttl_s\":600}}", 0,
     "{\"id\":1,\"op\":\"http\",\"method\":\"GET\",\"url\":\"http://192.0.2.1/probe\"}"},
    {"fail", NULL, 0, 0, r_ok,
     "{\"op\":\"fail\",\"text\":\"the portal refused the login (HTTP 404)\"}", 0, ""},
    {"fail_long", NULL, 0, 0, r_ok, g_long_result, 0, ""},
    {"fail_twice", NULL, 0, 0, r_ok, "{\"op\":\"fail\",\"text\":\"first\"}", 0, ""},
    {"no_result", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"done\"}"},
    {"error", NULL, 0, 0, r_ok, "{\"op\":\"fail\",\"text\":\"main.lua:1: boom\"}", 0, ""},
    {"error_value", NULL, 0, 0, r_ok,
     "{\"op\":\"fail\",\"text\":\"an error that is not a string\"}", 0, ""},
    {"syntax", NULL, 0, 0, r_ok, "{\"op\":\"fail\",\"text\":\"main.lua:1: <name> expected near '='\"}", 0,
     ""},
    {"loop", NULL, 200000, 0, r_ok, BUDGET_STEPS, 0, ""},
    {"loop_coroutine", NULL, 200000, 0, r_ok, BUDGET_STEPS, 0, ""},
    {"loop_caught", NULL, 200000, 0, r_ok, BUDGET_STEPS, 0, ""},
    {"loop_loaded", NULL, 200000, 0, r_ok, BUDGET_STEPS, 0, ""},
    {"memory", NULL, 0, 524288, r_ok, BUDGET_MEMORY, 0, ""},
    {"memory_caught", NULL, 0, 524288, r_ok, BUDGET_MEMORY, 0, ""},
    {"plan_too_large", NULL, 0, 0, r_ok, "{\"op\":\"fail\",\"text\":\"main.lua:1: plan_refused: a plan is at most 4096 bytes\"}", 0,
     ""},
    {"call_too_large", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"ok=false why=forbidden: the call is over the "
     "protocol's 65536 bytes\"}"},
    {"load", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"bytecode=nil | attempt to load a binary chunk (mode is 't')\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"text=2\"}\n"
     "{\"id\":3,\"op\":\"log\",\"text\":\"env=7\"}\n"
     "{\"id\":4,\"op\":\"log\",\"text\":\"reader=6\"}\n"
     "{\"id\":5,\"op\":\"log\",\"text\":\"mode=function nil\"}"},
    {"include_once", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"runs=1 same=true value=a\"}"},
    {"include_cycle", NULL, 0, 0, r_ok, "{\"op\":\"fail\",\"text\":\"b.lua:1: include cycle: a.lua\"}", 0,
     ""},
    {"include_bad_name", NULL, 0, 0, r_ok, "{\"op\":\"fail\",\"text\":\"main.lua:1: include: ../secret.lua is not a file of the package ([A-Za-z0-9_-]{1,32}.lua)\"}", 0,
     ""},
    {"include_dotdot", NULL, 0, 0, r_ok, "{\"op\":\"fail\",\"text\":\"main.lua:1: include: a/../b.lua is not a file of the package ([A-Za-z0-9_-]{1,32}.lua)\"}", 0,
     ""},
    {"include_missing", NULL, 0, 0, r_ok, "{\"op\":\"fail\",\"text\":\"main.lua:1: include: nope.lua: No such file or directory\"}", 0,
     ""},
    {"include_syntax", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"ok=false why=a.lua:1: unexpected symbol near '='\"}"},
    {"include_plan", NULL, 0, 0, r_ok, "{\"op\":\"plan\",\"plan\":{\"ttl_s\":42}}", 0, ""},
    {"hash", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"900150983cd24fb0d6963f7d28e17f72\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"a9993e364706816aba3e25717850c26c9cd0d89d\"}\n"
     "{\"id\":3,\"op\":\"log\",\"text\":\"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\"}\n"
     "{\"id\":4,\"op\":\"log\",\"text\":\"80070713463e7749b90c2dc24911e275\"}\n"
     "{\"id\":5,\"op\":\"log\",\"text\":\"de7c9b85b8b78aa6bc8a7a36f70a90701c9db4d9\"}\n"
     "{\"id\":6,\"op\":\"log\",\"text\":\"f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8\"}\n"
     "{\"id\":7,\"op\":\"log\",\"text\":\"big=false value_error: a hash takes at most 1048576 bytes\"}"},
    {"code", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"aGVsbG8sIHdvcmxk\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"hello, world\"}\n"
     "{\"id\":3,\"op\":\"log\",\"text\":\"hello, world\"}\n"
     "{\"id\":4,\"op\":\"log\",\"text\":\"url\"}\n"
     "{\"id\":5,\"op\":\"log\",\"text\":\"//8=YQ==YWI=\"}\n"
     "{\"id\":6,\"op\":\"log\",\"text\":\"0102ff\"}\n"
     "{\"id\":7,\"op\":\"log\",\"text\":\"0102ff\"}\n"
     "{\"id\":8,\"op\":\"log\",\"text\":\"a%20b%26c%3D%2F~\"}\n"
     "{\"id\":9,\"op\":\"log\",\"text\":\"a b&c=/~|a+b\"}\n"
     "{\"id\":10,\"op\":\"log\",\"text\":\"[1,\\\"a\\\",true]{}\"}\n"
     "{\"id\":11,\"op\":\"log\",\"text\":\"back=1,3,nil,t\"}\n"
     "{\"id\":12,\"op\":\"log\",\"text\":\"float=1.5 int=integer\"}\n"
     "{\"id\":13,\"op\":\"log\",\"text\":\"unbase64=false value_error: the text is not base64\"}\n"
     "{\"id\":14,\"op\":\"log\",\"text\":\"unhex=false value_error: the text is not hex: an odd number of digits\"}\n"
     "{\"id\":15,\"op\":\"log\",\"text\":\"url_decode=false value_error: the text is not percents\"}\n"
     "{\"id\":16,\"op\":\"log\",\"text\":\"unjson=false value_error: not JSON: line 1 col 2: expected string\"}"},
    {"random", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"n=160\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"big=false value_error: v5.random takes 0 to 64 bytes\"}\n"
     "{\"id\":3,\"op\":\"log\",\"text\":\"neg=false value_error: v5.random takes 0 to 64 bytes\"}"},
    {"sleep", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"sleep\",\"ms\":50}\n"
     "{\"id\":2,\"op\":\"sleep\",\"ms\":1}\n"
     "{\"id\":3,\"op\":\"log\",\"text\":\"zero=false value_error: v5.sleep takes 1 to 60000 milliseconds\"}"},
    {"http", NULL, 0, 0, r_http, NULL, 0,
     "{\"id\":1,\"op\":\"http\",\"method\":\"GET\",\"url\":\"http://192.0.2.1/probe\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"get=200,<b>hi</b>,false,http://192.0.2.1/probe,text/html\"}\n"
     "{\"id\":3,\"op\":\"http\",\"method\":\"POST\",\"url\":\"http://192.0.2.1/login\",\"headers\":{\"Content-Type\":\"application/x-www-form-urlencoded\"},\"body\":\"user=a&pass=b\"}\n"
     "{\"id\":4,\"op\":\"log\",\"text\":\"post=200\"}\n"
     "{\"id\":5,\"op\":\"http\",\"method\":\"HEAD\",\"url\":\"http://192.0.2.1/x\",\"headers\":{\"Accept\":\"*/*\"}}\n"
     "{\"id\":6,\"op\":\"log\",\"text\":\"head=200\"}\n"
     "{\"id\":7,\"op\":\"http\",\"method\":\"GET\",\"url\":\"http://192.0.2.1/y\",\"body\":\"\"}\n"
     "{\"id\":8,\"op\":\"log\",\"text\":\"default=204\"}"},
    {"eap", NULL, 0, 0, r_eap, NULL, 0,
     "{\"id\":1,\"op\":\"eap_send\",\"data\":\"AQEABAE=\"}\n"
     "{\"id\":2,\"op\":\"eap_recv\",\"timeout_ms\":1000}\n"
     "{\"id\":3,\"op\":\"log\",\"text\":\"recv=010203\"}\n"
     "{\"id\":4,\"op\":\"eap_recv\",\"timeout_ms\":0}\n"
     "{\"id\":5,\"op\":\"log\",\"text\":\"none=nil\"}"},
    {"state", "{\"token\":\"t1\",\"n\":7}", 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"in=t1,7\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"again=t1\"}\n"
     "{\"id\":3,\"op\":\"state_set\",\"value\":{\"token\":\"t2\"}}\n"
     "{\"id\":4,\"op\":\"log\",\"text\":\"out=t2\"}\n"
     "{\"id\":5,\"op\":\"state_set\",\"value\":{\"deep\":[1,2]}}\n"
     "{\"id\":6,\"op\":\"log\",\"text\":\"kept=1\"}"},
    {"state_empty", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":1,\"op\":\"log\",\"text\":\"empty={}\"}"},
    {"refused", NULL, 0, 0, r_refused, NULL, 0,
     "{\"id\":1,\"op\":\"http\",\"method\":\"GET\",\"url\":\"http://192.0.2.1/probe\"}\n"
     "{\"id\":2,\"op\":\"log\",\"text\":\"ok=false why=http_refused: the address is inside the LAN\"}"},
    {"budget", NULL, 0, 0, r_budget,
     "{\"op\":\"fail\",\"text\":\"http_refused: the run has spent its 32 requests\"}", 0,
     "{\"id\":1,\"op\":\"http\",\"method\":\"GET\",\"url\":\"http://192.0.2.1/probe\"}"},
    {"value_error", NULL, 0, 0, r_ok, NULL, 0,
     "{\"id\":2,\"op\":\"log\",\"text\":\"hole=false value_error: a table JSON cannot write: its keys are neither all strings nor a whole array\"}\n"
     "{\"id\":4,\"op\":\"log\",\"text\":\"fn=false value_error: a value JSON cannot write (function)\"}\n"
     "{\"id\":5,\"op\":\"log\",\"text\":\"str=false bad argument #1 to '?' (table expected, got string)\"}\n"
     "{\"id\":6,\"op\":\"log\",\"text\":\"nul=false value_error: a text with a NUL byte in it\"}"},
};

/* ---- the runner the cases play -------------------------------------------- */

static void append(char *dst, size_t dstsz, const char *text)
{
    size_t n = strlen(dst);

    snprintf(dst + n, dstsz - n, "%s%s", (n > 0) ? "\n" : "", text);
}

static int answer_call(char *out, size_t outsz, long id, const struct reply *r)
{
    struct jbuf b;
    size_t n;
    int rc;

    jb_init(&b);
    jb_obj(&b);
    jb_kv_int(&b, "id", id);
    jb_kv_bool(&b, "ok", r->ok);
    if (!r->ok) {
        jb_kv_str(&b, "code", r->code);
        jb_kv_str(&b, "text", r->text);
        if (r->budget) {
            jb_kv_bool(&b, "budget", 1);
        }
    } else if (r->members != NULL) {
        jb_lit(&b, r->members);
    }
    jb_obj_end(&b);
    n = strlen(jb_cstr(&b));
    rc = (b.err != 0 || n + 1 > outsz) ? -1 : 0;
    if (rc == 0) {
        memcpy(out, jb_cstr(&b), n + 1);
    }
    jb_free(&b);
    return rc;
}

static void run_case(const struct testcase *t)
{
    static char calls[CALLS_BYTES];
    static char answers[CALLS_BYTES];
    char result[PLUGIN_RECORD_MAX + 1];
    char record[PLUGIN_RECORD_MAX + 1];
    char answer[PLUGIN_RECORD_MAX + 1];
    char start[8192];
    char errtext[4096];
    char dir[1024];
    char why[256];
    const char *dns[] = { "192.0.2.53", "192.0.2.54" };
    struct plugin_link link = { "wan", "wire", "eth1", "192.0.2.10", 24, "192.0.2.53", dns, 2 };
    struct plugin_start s = { "probe", "1.0", "main.lua", "boot", &link, DEFAULT_CONFIG, NULL, 1 };
    struct plugin_limits lim = { 15000, 50000000, 8L * 1024 * 1024, 32, 64, 10000, 64, 4096 };
    struct plugin_msg m;
    const struct reply *r;
    size_t nreplies = 0, pos = 0, k;
    int sv[2], errpipe[2], nullfd, status = -1;
    ssize_t n;
    size_t used = 0;
    pid_t pid;

    s.state = t->state;
    if (t->instructions != 0) {
        lim.instructions = t->instructions;
    }
    if (t->memory != 0) {
        lim.memory_bytes = t->memory;
    }
    while (t->replies[nreplies].op != NULL) {
        nreplies++;
    }
    calls[0] = answers[0] = result[0] = errtext[0] = '\0';
    snprintf(dir, sizeof(dir), "%s/%s", g_cases, t->name);

    if (plugin_start_record(start, sizeof(start), &s, &lim) != 0 || plugin_channel(sv) != 0 ||
        pipe(errpipe) != 0) {
        bad("%s: the runner's own setup failed", t->name);
        return;
    }
    nullfd = open("/dev/null", O_RDWR);
    pid = fork();
    if (pid < 0) {
        bad("%s: fork failed", t->name);
        return;
    }
    if (pid == 0) {
        close(sv[0]);
        close(errpipe[0]);
        if (nullfd >= 0) {
            dup2(nullfd, 0);
            dup2(nullfd, 1);
        }
        dup2(errpipe[1], 2);
        if (sv[1] != PLUGIN_CHAN_FD) {
            dup2(sv[1], PLUGIN_CHAN_FD);
            close(sv[1]);
        }
        execl(g_host, g_host, dir, (char *)NULL);
        _exit(127);
    }
    close(sv[1]);
    close(errpipe[1]);
    if (nullfd >= 0) {
        close(nullfd);
    }
    if (plugin_send(sv[0], start, strlen(start)) != 0) {
        bad("%s: the start record did not go", t->name);
    }
    for (;;) {
        n = plugin_recv(sv[0], record, RECV_MS);
        if (n <= 0) {
            break;              /* the host is gone, or has nothing more to say */
        }
        if (plugin_msg_parse(record, (size_t)n, &m, why, sizeof(why)) != 0) {
            bad("%s: a record of a kind the protocol does not know: %.120s", t->name, record);
            break;
        }
        if (m.kind != PLUGIN_MSG_CALL) {
            snprintf(result, sizeof(result), "%s", record);
            continue;
        }
        if (used + (size_t)n + 2 < sizeof(calls)) {
            append(calls, sizeof(calls), record);
            used += (size_t)n + 1;
        }
        /* A call is answered by the next reply listed for its name; a call the
         * case lists no reply for is answered "ok". */
        r = NULL;
        for (k = pos; k < nreplies; k++) {
            if (t->replies[k].op[0] == '\0' || strcmp(t->replies[k].op, m.op) == 0) {
                r = &t->replies[k];
                pos = k + 1;
                break;
            }
        }
        if (r == NULL) {
            r = &r_any;
        }
        if (answer_call(answer, sizeof(answer), m.id, r) != 0 ||
            plugin_send(sv[0], answer, strlen(answer)) != 0) {
            bad("%s: the answer to %s did not go", t->name, m.op);
            break;
        }
        append(answers, sizeof(answers), answer);
    }
    close(sv[0]);
    if (waitpid(pid, &status, WNOHANG) == 0) {
        kill(pid, SIGKILL);     /* it said it was done, or said nothing in time */
        (void)waitpid(pid, &status, 0);
    }
    n = read(errpipe[0], errtext, sizeof(errtext) - 1);
    if (n > 0) {
        errtext[n] = '\0';
    }
    close(errpipe[0]);

    if (g_verbose) {
        printf("--- %s (exit %d)\ncalls:\n%s\nanswers:\n%s\nresult:\n%s\nstderr:\n%s\n",
               t->name, WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status), calls,
               answers, result, errtext);
    }
    if (t->result == TBD) {
        bad("%s: the result is not judged yet", t->name);
    } else {
        expect(t->name, "result", (result[0] != '\0') ? result : NULL, t->result);
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == t->status) {
        ok();
    } else {
        bad("%s: the host ended with %d, the case says %d", t->name,
            WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status), t->status);
    }
    expect(t->name, "stderr", errtext, "");
    if (t->calls == TBD) {
        bad("%s: the calls are not judged yet", t->name);
    } else {
        expect(t->name, "calls", calls, t->calls);
    }
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: test_pluginhost <host> <cases>\n");
        return 2;
    }
    g_host = argv[1];
    g_cases = argv[2];
    g_verbose = getenv("PLUGINHOST_VERBOSE") != NULL;
    /* fail_long's text: the whole 904 bytes, as the runner must get them. */
    {
        static const char head[] = "{\"op\":\"fail\",\"text\":\"";
        size_t h = strlen(head);

        memcpy(g_long_result, head, h);
        memset(g_long_result + h, 'x', 900);
        memcpy(g_long_result + h + 900, "-end\"}", 7);
    }
    for (size_t i = 0; i < sizeof(g_tests) / sizeof(g_tests[0]); i++) {
        run_case(&g_tests[i]);
    }
    printf("test_pluginhost: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
