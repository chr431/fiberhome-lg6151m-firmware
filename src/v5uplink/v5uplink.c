/* v5uplink - the uplink's runner: a link, its document, and one login.
 *
 * An uplink a plugin can authenticate is a link (ADR-0054): one device, one
 * way to get an address, and one login or none. The link document
 * (/data/v5/etc/uplink.json) says what the link is; this program renders the
 * two files the boot chain reads from it (wan.env and uplink.env), runs the
 * login when an event asks for one, and believes the login only as far as a
 * plan uplinkplan.c accepts. What a login produces is a plan file - never a
 * netlink write, never a firewall change, never a credential kept here.
 *
 * The login is a package - Lua, confined, speaking only through the v5 table.
 * The old binary-hook path is gone; an upgrade adopts the address and cadence
 * from the N-1 files but no login.
 *
 * Fail closed: a missing, unreadable, crashing or slow login
 * removes the plan, so v5netd reaps the address it had and the uplink returns
 * to whatever the rest of the boot chain made of it.
 * Original code, MIT.
 */
#define _GNU_SOURCE
#include "pluginbroker.h"
#include "pluginproto.h"
#include "pluginredact.h"
#include "pluginsandbox.h"
#include "uplinkdoc.h"
#include "uplinkplan.h"

#include "netjson.h"
#include "lg_codec.h"
#include "lg_ipc.h"
#include "lg_util.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <netinet/in.h>
#include <pwd.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define UPLINK_VERSION "0.1.0"

#define UPLINK_DOC_FILE "uplink.json"
#define UPLINK_WAN_ENV "wan.env"
#define UPLINK_LOGIN_ENV "uplink.env"
#define UPLINK_OLD_CONF "uplink.conf"     /* the N-1 file, read only to adopt */
#define UPLINK_RUN_MIN_S 15               /* one run on a link in any this many seconds */
#define UPLINK_PLUG_ACCOUNT "v5plug"

/* The links this image has, by the name a document gives them, and the
 * capabilities its runner serves. A manifest that runs on another link, or
 * asks for a capability that is not here, is refused before anything runs. */
static const char *const g_link_names[] = {UPLINK_LINK};
#define UPLINK_NLINKS (sizeof(g_link_names) / sizeof(g_link_names[0]))
#define UPLINK_CAPS_SERVED (PLUGIN_CAP_HTTP | PLUGIN_CAP_EAP)   /* both by the broker */

static char g_doc[256] = "/data/v5/etc/uplink.json";
static char g_etc[256] = "/data/v5/etc";
static char g_wan_env[280] = "/data/v5/etc/wan.env";
static char g_login_env[280] = "/data/v5/etc/uplink.env";
static char g_dir[256] = "/data/v5/plugins";
static char g_secrets[256] = "/data/v5/secrets";   /* a plugin's secret files, and its state */
static char g_rundir[256] = "/run/v5/uplink.d";
static char g_state_sock[256] = "/run/v5/state.sock";
static char g_web_sock[256] = "/run/v5/webd.sock";    /* the engine, which owns a trial's window */
static char g_log[256] = "/data/v5/logs/uplink.log";
static char g_sysfs[256] = "/sys";
static char g_device[16] = "eth1";
static char g_bearer_dev[16] = "wwan0";
static char g_lan[32] = "192.168.9.0/24";
static char g_bearer[64] = "";
static int g_bearer_cli;
static char g_net_model[256] = "/etc/v5/net/net.json";   /* v5netd's model: the broker's rule */
static char g_ca_file[256] = "/etc/ssl/certs/ca-certificates.crt";   /* the image's trust store */
static char g_host[256] = "/usr/sbin/v5plugin";
/* The plugin's account. -1 means the image's own, looked up by name. */
static long g_plug_uid = -1;
static long g_plug_gid = -1;
static const char *g_link = UPLINK_LINK;
static const char *g_event = "manual";
static int g_timeout_ms = 15000;
static int g_quiet;
static int g_secrets_stdin;         /* check: the password fields come on stdin */
static int g_wait_ms = 2000;        /* confirm: how long the engine has to answer */

/* One link's runtime files, all under --run-dir: the plan v5netd merges, the
 * last run's state, the boot path's marker and the link's resolvers. */
struct link_paths {
    char plan[300];
    char state[300];
    char pre[300];
    char resolv[300];
};

static struct link_paths g_paths;
static char g_old_conf[280] = "/data/v5/etc/uplink.conf";   /* the N-1 file */
static unsigned long long g_run_t0;        /* when the run in hand started */

static void link_paths(struct link_paths *p, const char *link)
{
    snprintf(p->plan, sizeof(p->plan), "%s/%s.plan.json", g_rundir, link);
    snprintf(p->state, sizeof(p->state), "%s/%s.state", g_rundir, link);
    snprintf(p->pre, sizeof(p->pre), "%s/%s.pre", g_rundir, link);
    snprintf(p->resolv, sizeof(p->resolv), "%s/%s.resolv", g_rundir, link);
}

static void say(const char *fmt, ...)
{
    va_list ap;

    if (g_quiet) {
        return;
    }
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void one_line(char *text)
{
    for (size_t i = 0; text[i] != '\0'; i++) {
        if (text[i] == '\n' || text[i] == '\r' || text[i] == '\t') {
            text[i] = ' ';
        }
    }
}

static int first_line(const char *text, char *out, size_t outsz)
{
    size_t n = 0;

    out[0] = '\0';
    if (text == NULL) {
        return 0;
    }
    while (text[n] != '\0' && text[n] != '\n' && n + 1 < outsz) {
        out[n] = text[n];
        n++;
    }
    out[n] = '\0';
    one_line(out);
    return n;
}

static void iso_after(unsigned seconds, char *out, size_t outsz)
{
    time_t when = time(NULL) + (time_t)seconds;
    struct tm tm;

    if (gmtime_r(&when, &tm) == NULL || strftime(out, outsz, "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
        snprintf(out, outsz, "-");
    }
}

static void uplink_env(struct uplink_env *env)
{
    env->device = g_device;
    env->bearer_device = g_bearer_dev;
    env->lan_cidr = g_lan;
    env->bearer_cidr = g_bearer;
}

/* ---- one run's verdict ------------------------------------------------- */

/* An address a plan published: the state file records it, and a re-run that
 * computes the same one does not rewrite the plan (a write is what makes
 * v5netd reload). */
struct published {
    int set;
    char addr[64];
    int prefix;
    char gw[64];
    int metric;
};

/* What a run left behind, for the audit row. DROP covers the three ways a
 * plan can go (withdrawn, kept, removed): audit() says which, from the files. */
enum plan_word {
    PLAN_WRITTEN = 0,
    PLAN_UNCHANGED = 1,
    PLAN_SESSION = 2,
    PLAN_DROP = 3,
    PLAN_ADOPTED = 4              /* the renderer wrote the document it adopted */
};

struct run_result {
    const char *state;              /* absent, ok, failed, rejected */
    const char *why;                /* the event that asked for the run */
    char plugin[UPLINK_PLUGIN_ID_MAX];
    char version[24];               /* a package's version, else "-" */
    char reason[UPLINK_ERRLEN];
    char note[160];
    int exit_code;
    int plan;                       /* enum plan_word */
    const char *tls;                /* "-", or verified|unverified: the TLS the run used */
    char cert[65];                  /* the certificate's SHA-256, when a request went unverified */
    int requests;                   /* HTTP requests the run made */
    int ms;                         /* how long the login took */
    int ttl_s;                      /* a session plan's lifetime */
    struct published pub;           /* the address the plan published, if any */
};

/* The file keeps the operator's word ("absent" = there is nothing configured
 * to run), the bus carries the plane's ("unknown" = no claim). They differ on
 * purpose: configs/health/checks.tsv's uplink.login row is eq:ok over this
 * fact, and a box with no operator login is not a fault - the row's own
 * comment promises unknown there, never down. A configuration that exists and
 * cannot run is "failed" and does red. 2026-11-18. */
static const char *fact_word(const char *state)
{
    return strcmp(state, "absent") == 0 ? "unknown" : state;
}

struct state_view {
    int have;
    char state[16];
    char plugin[UPLINK_PLUGIN_ID_MAX];
    int ttl_s;
    struct published pub;
    long age_s;                 /* seconds since the state was written, -1 unknown */
};

/* Seconds since the kernel came up. The state file lives on tmpfs, so it was
 * written in this boot and cannot be older than that - which bounds a wall
 * clock that was stepped by NTP between the boot run and a later look. */
static long uptime_s(void)
{
    static char raw[128];
    size_t len = 0;

    if (lg_read_file("/proc/uptime", raw, sizeof(raw), &len) != 0) {
        return -1;
    }
    return (long)strtod(raw, NULL);
}

static void state_read(struct state_view *v)
{
    static char raw[2048];
    char jerr[80];
    size_t len = 0;
    struct stat st;
    struct jdoc *doc;
    struct jval *root;
    const char *s;

    memset(v, 0, sizeof(*v));
    v->age_s = -1;
    if (stat(g_paths.state, &st) == 0) {
        long up;

        v->age_s = (long)(time(NULL) - st.st_mtime);
        if (v->age_s < 0) {
            v->age_s = 0;
        }
        up = uptime_s();
        if (up >= 0 && v->age_s > up) {
            v->age_s = up;
        }
    }
    if (lg_read_file(g_paths.state, raw, sizeof(raw), &len) != 0) {
        return;
    }
    raw[len] = '\0';
    doc = jparse(raw, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return;
    }
    root = jroot(doc);
    if (jis_obj(root)) {
        snprintf(v->state, sizeof(v->state), "%s", jobj_str(root, "state", ""));
        snprintf(v->plugin, sizeof(v->plugin), "%s", jobj_str(root, "plugin", ""));
        v->ttl_s = (int)jobj_int(root, "ttl_s", 0);
        s = jobj_str(root, "addr", "");
        if (s != NULL && s[0] != '\0') {
            v->pub.set = 1;
            snprintf(v->pub.addr, sizeof(v->pub.addr), "%s", s);
            v->pub.prefix = (int)jobj_int(root, "prefix", 0);
            snprintf(v->pub.gw, sizeof(v->pub.gw), "%s", jobj_str(root, "gw", ""));
            v->pub.metric = (int)jobj_int(root, "metric", 0);
        }
        v->have = 1;
    }
    jdoc_free(doc);
}

static int published_same(const struct published *a, const struct published *b)
{
    return a->set && b->set && a->prefix == b->prefix && a->metric == b->metric &&
           strcmp(a->addr, b->addr) == 0 && strcmp(a->gw, b->gw) == 0;
}

/* One line of the audit log. The file has a bound: a failing login could grow
 * it inside the 64 MiB logs class, and boot-time enforce would then answer by
 * deleting somebody else's whole log. One generation is enough for an audit. */
static void audit_append(const char *line)
{
    struct stat st;
    int fd;

    if (stat(g_log, &st) == 0 && (unsigned long long)st.st_size > 1024ULL * 1024ULL) {
        char old_path[sizeof(g_log) + 8];
        if (snprintf(old_path, sizeof(old_path), "%s.1", g_log) < (int)sizeof(old_path)) {
            (void)rename(g_log, old_path);
        }
    }
    fd = open(g_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd >= 0) {
        /* The row's end is the writer's: the caller flattened its content. */
        (void)lg_write_all(fd, line, strlen(line));
        (void)lg_write_all(fd, "\n", 1);
        close(fd);
    }
}

/* A line of the plugin's own (v5.log): the run hands it over redacted and cut
 * to its length. It is a row of its own kind, so that a page tailing the log
 * can tell it from a run's. */
static void audit_plugin_line(const char *plugin, const char *version, const char *text)
{
    char ts[32];
    char line[512];

    lg_iso8601(ts, sizeof(ts));
    snprintf(line, sizeof(line), "%s link=%s plugin=%s version=%s log=%.400s", ts, g_link, plugin,
             version, text);
    one_line(line);
    audit_append(line);
}

static void audit(const struct run_result *r)
{
    char ts[32];
    char line[1024];
    const char *plan;
    size_t len;

    /* What the files are now, not what the caller assumed: a login that failed
     * leaves a withdrawal or nothing, and the audit trail must not call either
     * one "removed" when the port keeps its address. */
    switch (r->plan) {
    case PLAN_WRITTEN:  plan = "written"; break;
    case PLAN_UNCHANGED: plan = "unchanged"; break;
    case PLAN_SESSION:  plan = "session"; break;
    case PLAN_ADOPTED:  plan = "adopted"; break;
    default:
        if (access(g_paths.plan, R_OK) == 0) {
            plan = "withdrawn";
        } else if (access(g_paths.pre, R_OK) == 0) {
            plan = "kept";
        } else {
            plan = "removed";
        }
        break;
    }
    lg_iso8601(ts, sizeof(ts));
    len = (size_t)snprintf(line, sizeof(line),
             "%s link=%s plugin=%s version=%s exit=%d state=%s why=%s reason=%s note=%s plan=%s "
             "tls=%s http=%d ms=%d",
             ts, g_link, r->plugin[0] != '\0' ? r->plugin : "-", r->version, r->exit_code, r->state,
             r->why != NULL && r->why[0] != '\0' ? r->why : "-",
             r->reason[0] != '\0' ? r->reason : "-", r->note[0] != '\0' ? r->note : "-", plan,
             r->tls != NULL ? r->tls : "-", r->requests, r->ms);
    /* A request that went to a certificate the box could not check leaves
     * the certificate's digest in the row: the operator can look it up. */
    if (r->cert[0] != '\0' && len < sizeof(line)) {
        snprintf(line + len, sizeof(line) - len, " cert=%s", r->cert);
    }
    one_line(line);
    audit_append(line);
}

/* What the plan last published, and what a state row should record about it:
 * a re-run that computes the same plan must not rewrite the file, because a
 * write is what makes v5netd reload. One path sets this (the form-A success
 * path); write_state consumes and clears it, so no other state row can claim
 * an address it did not publish. */
static struct published g_pub;

static void write_state(const struct run_result *r)
{
    struct jbuf b;
    char ts[32];
    char valid[32];
    char text[1024];
    char fact[32];

    lg_iso8601(ts, sizeof(ts));
    jb_init(&b);
    jb_obj(&b);
    jb_kv_str(&b, "schema", "v5.uplink.state.v1");
    jb_kv_str(&b, "ts", ts);
    jb_kv_str(&b, "link", g_link);
    jb_kv_str(&b, "state", r->state);
    jb_kv_str(&b, "plugin", r->plugin);
    jb_kv_str(&b, "version", r->version);
    jb_kv_int(&b, "exit", r->exit_code);
    jb_kv_str(&b, "why", r->why != NULL ? r->why : "");
    jb_kv_str(&b, "reason", r->reason);
    jb_kv_str(&b, "note", r->note);
    jb_kv_str(&b, "tls", r->tls != NULL ? r->tls : "-");
    if (r->cert[0] != '\0') {
        jb_kv_str(&b, "tls_cert", r->cert);
    }
    jb_kv_int(&b, "requests", r->requests);
    jb_kv_int(&b, "ms", r->ms);
    if (r->ttl_s > 0) {
        iso_after((unsigned)r->ttl_s, valid, sizeof(valid));
        jb_kv_int(&b, "ttl_s", r->ttl_s);
        jb_kv_str(&b, "valid_until", valid);
    }
    if (g_pub.set) {
        jb_kv_str(&b, "addr", g_pub.addr);
        jb_kv_int(&b, "prefix", g_pub.prefix);
        jb_kv_str(&b, "gw", g_pub.gw);
        jb_kv_int(&b, "metric", g_pub.metric);
    }
    memset(&g_pub, 0, sizeof(g_pub));
    jb_obj_end(&b);
    if (!b.err && (size_t)snprintf(text, sizeof(text), "%s", jb_cstr(&b)) < sizeof(text)) {
        (void)lg_atomic_write_path(g_paths.state, text, strlen(text));
    }
    jb_free(&b);
    snprintf(fact, sizeof(fact), "uplink.%s.state", g_link);
    (void)lg_state_push(g_state_sock, fact, fact_word(r->state), 500);
}

/* The supervisor's own word about when it runs next, added to the state file
 * it has just written: the file is this program's canonical one-line object,
 * so the key goes before its closing brace. */
static void state_note_next(int wait_s)
{
    static char raw[2048];
    size_t len = 0;
    char *end;

    if (wait_s < 0 || lg_read_file(g_paths.state, raw, sizeof(raw), &len) != 0) {
        return;
    }
    raw[len] = '\0';
    end = strchr(raw, '\n');
    if (end != NULL) {
        *end = '\0';
    }
    end = raw + strlen(raw);
    if (end == raw || end[-1] != '}' || (size_t)(end - raw) + 24 >= sizeof(raw)) {
        return;
    }
    (void)snprintf(end - 1, sizeof(raw) - (size_t)(end - 1 - raw), ",\"next_in_s\":%d}\n", wait_s);
    (void)lg_atomic_write_path(g_paths.state, raw, strlen(raw));
}

/* A login that is configured but silent still owns its interface: the plan it
 * leaves behind declares nothing, so v5netd reaps what the last round put
 * there. A login that is not configured owns nothing at all and the file goes -
 * otherwise V5 would reap the address the boot script installed. */
static void drop_plan(const char *owner)
{
    struct uplink_env env;
    char text[UPLINK_OUTPUT_MAX];
    char err[UPLINK_ERRLEN];
    char ts[32];

    /* The boot path owns this port's addressing (the link's .pre marker): a
     * withdrawal would tell v5netd to reap an address it never installed, so
     * the file goes and the operator's configuration stands. */
    if (owner != NULL && owner[0] != '\0' && access(g_paths.pre, R_OK) != 0) {
        uplink_env(&env);
        lg_iso8601(ts, sizeof(ts));
        if (uplink_plan_render_withdraw(&env, owner, ts, text, sizeof(text), err,
                                        sizeof(err)) == 0 &&
            lg_atomic_write_path(g_paths.plan, text, strlen(text)) == 0) {
            return;
        }
    }
    (void)unlink(g_paths.plan);
}

/* Close a run: the plan, the state file, the audit row and the verdict line
 * all say the same thing. Returns the process's exit status. */
static int finish(struct run_result *r, const char *owner, int code)
{
    r->ms = (int)(lg_mono_ms() - g_run_t0);
    if (r->plan == PLAN_DROP || r->plan == PLAN_SESSION) {
        drop_plan(owner);
    }
    write_state(r);
    audit(r);
    switch (r->plan) {
    case PLAN_WRITTEN:
        say("v5uplink: %s %s planned %s/%d via %s metric %d", g_link, r->plugin, r->pub.addr,
            r->pub.prefix, r->pub.gw, r->pub.metric);
        break;
    case PLAN_UNCHANGED:
        say("v5uplink: %s %s still planned %s/%d via %s metric %d", g_link, r->plugin, r->pub.addr,
            r->pub.prefix, r->pub.gw, r->pub.metric);
        break;
    case PLAN_SESSION:
        say("v5uplink: %s %s authenticated for %d s", g_link, r->plugin, r->ttl_s);
        break;
    default:
        say("v5uplink: %s %s: %s", g_link, r->plugin[0] != '\0' ? r->plugin : "-", r->reason);
        break;
    }
    return code;
}

static void verdict(struct run_result *r, const char *state, const char *reason)
{
    r->state = state;
    snprintf(r->reason, sizeof(r->reason), "%s", reason);
    r->plan = PLAN_DROP;
}

/* ---- the link's own facts ---------------------------------------------- */

struct link_facts {
    char address[16];
    int prefix;
    char gateway[16];               /* the default route's next hop, "" when none */
    int carrier;                    /* 1 up, 0 down, -1 unknown */
    char dns[UPLINK_DNS_MAX][UPLINK_DNS_LEN];
    int ndns;
};

static int sysfs_carrier(void)
{
    char path[512];
    char buf[16];
    int fd;
    ssize_t n;

    snprintf(path, sizeof(path), "%s/class/net/%s/carrier", g_sysfs, g_device);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    buf[n] = '\0';
    return buf[0] == '1' ? 1 : 0;
}

/* The first default route that leaves by the link's device (/proc/net/route
 * writes its columns in hex, little-endian per word). */
static void route_gateway(char *out, size_t outsz)
{
    static char raw[8192];
    size_t len = 0;
    char *line, *next;
    size_t devlen = strlen(g_device);

    out[0] = '\0';
    if (lg_read_file("/proc/net/route", raw, sizeof(raw), &len) != 0) {
        return;
    }
    raw[len] = '\0';
    for (line = raw; line != NULL && *line != '\0'; line = next) {
        char iface[32] = "";
        char dest[32] = "";
        char gw[32] = "";
        unsigned b[4];

        next = strchr(line, '\n');
        if (next != NULL) {
            *next++ = '\0';
        }
        if (sscanf(line, "%31s %31s %31s", iface, dest, gw) != 3) {
            continue;
        }
        if (strncmp(iface, g_device, devlen) != 0 || iface[devlen] != '\0' ||
            strcmp(dest, "00000000") != 0 || strlen(gw) != 8) {
            continue;
        }
        if (sscanf(gw, "%2x%2x%2x%2x", &b[0], &b[1], &b[2], &b[3]) != 4) {
            continue;
        }
        snprintf(out, outsz, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        return;
    }
}

static void link_facts(struct link_facts *f)
{
    struct ifaddrs *list = NULL;
    struct ifaddrs *ifa;
    static char raw[1024];
    size_t len = 0;
    char *line, *next;

    memset(f, 0, sizeof(*f));
    f->carrier = -1;
    if (getifaddrs(&list) == 0) {
        for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
            struct sockaddr_in *sin;
            struct sockaddr_in *mask;
            unsigned bits;
            int prefix = 0;

            if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET ||
                strcmp(ifa->ifa_name, g_device) != 0) {
                continue;
            }
            sin = (struct sockaddr_in *)ifa->ifa_addr;
            if (sin->sin_addr.s_addr == 0) {
                continue;
            }
            if (inet_ntop(AF_INET, &sin->sin_addr, f->address, sizeof(f->address)) == NULL) {
                continue;
            }
            if (ifa->ifa_netmask != NULL) {
                mask = (struct sockaddr_in *)ifa->ifa_netmask;
                bits = ntohl((unsigned)mask->sin_addr.s_addr);
                while (bits != 0 && (bits & 0x80000000u) != 0) {
                    prefix++;
                    bits <<= 1;
                }
            }
            f->prefix = prefix > 0 ? prefix : 32;
            break;
        }
        freeifaddrs(list);
    }
    f->carrier = sysfs_carrier();
    route_gateway(f->gateway, sizeof(f->gateway));
    /* The resolvers the boot path recorded for this link. */
    if (lg_read_file(g_paths.resolv, raw, sizeof(raw), &len) == 0) {
        raw[len] = '\0';
        for (line = raw; line != NULL && *line != '\0' && f->ndns < UPLINK_DNS_MAX;
             line = next) {
            next = strchr(line, '\n');
            if (next != NULL) {
                *next++ = '\0';
            }
            if (strncmp(line, "nameserver ", 11) == 0) {
                snprintf(f->dns[f->ndns], sizeof(f->dns[f->ndns]), "%s", line + 11);
                one_line(f->dns[f->ndns]);
                if (f->dns[f->ndns][0] != '\0') {
                    f->ndns++;
                }
            }
        }
    }
}

static int facts_changed(const struct link_facts *a, const struct link_facts *b)
{
    return a->prefix != b->prefix || strcmp(a->address, b->address) != 0 ||
           strcmp(a->gateway, b->gateway) != 0;
}

/* The bearer's own subnet, for the overlap guard. S36wan passes it at boot
 * (`--bearer`); the supervisor runs for hours after the lease may have
 * changed, so it reads the netdev the modem renamed instead of trusting an
 * address that was true at boot. An absent bearer is not an error: the guard
 * simply has nothing to stay off. */
static void derive_bearer(char *out, size_t outsz)
{
    struct ifaddrs *list = NULL;
    struct ifaddrs *ifa;

    out[0] = '\0';
    if (getifaddrs(&list) != 0) {
        return;
    }
    for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
        char text[INET_ADDRSTRLEN];
        struct sockaddr_in *sin;
        int prefix = 0;

        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET ||
            strcmp(ifa->ifa_name, g_bearer_dev) != 0) {
            continue;
        }
        sin = (struct sockaddr_in *)ifa->ifa_addr;
        if (inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text)) == NULL) {
            continue;
        }
        if (ifa->ifa_netmask != NULL) {
            struct sockaddr_in *mask = (struct sockaddr_in *)ifa->ifa_netmask;
            unsigned bits = ntohl((unsigned)mask->sin_addr.s_addr);

            while (bits != 0 && (bits & 0x80000000u) != 0) {
                prefix++;
                bits <<= 1;
            }
        }
        snprintf(out, outsz, "%s/%d", text, prefix > 0 ? prefix : 32);
        break;
    }
    freeifaddrs(list);
}

/* ---- the document ------------------------------------------------------ */

enum doc_kind { DOC_REFUSED = -1, DOC_NONE = 0, DOC_FILE = 1, DOC_ADOPTED = 2 };

struct doc_src {
    int kind;                       /* enum doc_kind */
    struct uplink_doc doc;
    char err[UPLINK_ERRLEN];
};

static unsigned long long mix64(unsigned long long h, unsigned long long v)
{
    return (h ^ v) * 1099511628211ULL;
}

/* A stamp of the three files the document can come from, so the supervisor
 * re-reads them only when one of them changed. */
static unsigned long long doc_stamp(void)
{
    const char *paths[3] = {g_doc, g_wan_env, g_old_conf};
    unsigned long long h = 1469598103934665603ULL;
    struct stat st;

    for (int i = 0; i < 3; i++) {
        if (stat(paths[i], &st) == 0) {
            h = mix64(h, (unsigned long long)st.st_dev * 31ULL + (unsigned long long)i + 1);
            h = mix64(h, (unsigned long long)st.st_ino);
            h = mix64(h, (unsigned long long)st.st_size);
            h = mix64(h, (unsigned long long)st.st_mtim.tv_sec);
            h = mix64(h, (unsigned long long)st.st_mtim.tv_nsec);
        } else {
            h = mix64(h, 0x9e3779b97f4a7c15ULL * ((unsigned long long)i + 2));
        }
    }
    return h;
}

/* Where the document is. With no document on disk, the N-1 files beside it are
 * adopted in memory for this run (`adopt`): a box that upgraded keeps its
 * login until something writes the document. */
static int doc_load(struct doc_src *ds, int adopt)
{
    static char text[UPLINK_DOC_MAX + 1];
    static char wan[UPLINK_ENV_MAX + 1];
    static char conf[UPLINK_ENV_MAX + 1];
    struct uplink_env env;
    size_t len = 0;
    int have_wan = 0, have_conf = 0;

    ds->err[0] = '\0';
    memset(&ds->doc, 0, sizeof(ds->doc));
    uplink_env(&env);
    if (lg_read_file(g_doc, text, sizeof(text), &len) == 0) {
        if (uplink_doc_parse(&ds->doc, text, len, &env, ds->err, sizeof(ds->err)) != 0) {
            ds->kind = DOC_REFUSED;
        } else {
            ds->kind = DOC_FILE;
        }
        return ds->kind;
    }
    if (errno != ENOENT && errno != ENOTDIR) {
        snprintf(ds->err, sizeof(ds->err), "%.180s: %s", g_doc, strerror(errno));
        return ds->kind = DOC_REFUSED;
    }
    if (!adopt) {
        return ds->kind = DOC_NONE;
    }
    have_wan = lg_read_file(g_wan_env, wan, sizeof(wan), &len) == 0;
    if (!have_wan && errno != ENOENT && errno != ENOTDIR) {
        snprintf(ds->err, sizeof(ds->err), "%.180s: %s", g_wan_env, strerror(errno));
        return ds->kind = DOC_REFUSED;
    }
    have_conf = lg_read_file(g_old_conf, conf, sizeof(conf), &len) == 0;
    if (!have_conf && errno != ENOENT && errno != ENOTDIR) {
        snprintf(ds->err, sizeof(ds->err), "%.180s: %s", g_old_conf, strerror(errno));
        return ds->kind = DOC_REFUSED;
    }
    if (!have_wan && !have_conf) {
        return ds->kind = DOC_NONE;
    }
    if (uplink_doc_adopt(have_wan ? wan : NULL, have_conf ? conf : NULL, &env, &ds->doc,
                         ds->err, sizeof(ds->err)) != 0) {
        return ds->kind = DOC_REFUSED;
    }
    return ds->kind = DOC_ADOPTED;
}

/* ---- one run ----------------------------------------------------------- */

/* Judge what a login produced and publish it. `out` is the package's plan
 * object, in the form the plan rules read. Returns the exit status. */
static int judge_output(struct run_result *r, const char *owner, const char *out, size_t out_len,
                        const struct state_view *prev, const struct uplink_env *env,
                        const struct redact_set *red)
{
    struct uplink_plan plan;
    struct published now;
    char err[UPLINK_ERRLEN];
    char reason[UPLINK_ERRLEN];
    char rendered[UPLINK_OUTPUT_MAX];
    char ts[32];

    if (uplink_plan_parse(&plan, out, out_len, env, err, sizeof(err)) != 0) {
        if (red != NULL) {
            size_t rlen = redact_text(red, err, strlen(err));
            err[rlen] = '\0';
        }
        verdict(r, "rejected", err);
        return finish(r, owner, 1);
    }
    snprintf(r->note, sizeof(r->note), "%s", plan.note);
    if (plan.gateway[0] == '\0') {
        /* Session plan: the login is the whole result, so there is nothing
         * for v5netd and a plan left over from an earlier round must go. */
        r->state = "ok";
        r->plan = PLAN_SESSION;
        r->ttl_s = plan.ttl_s;
        return finish(r, "", 0);
    }
    lg_iso8601(ts, sizeof(ts));
    if (uplink_plan_render(&plan, env, owner, ts, rendered, sizeof(rendered), err,
                           sizeof(err)) != 0) {
        if (red != NULL) {
            size_t rlen = redact_text(red, err, strlen(err));
            err[rlen] = '\0';
        }
        verdict(r, "rejected", err);
        return finish(r, owner, 1);
    }
    memset(&now, 0, sizeof(now));
    now.set = 1;
    snprintf(now.addr, sizeof(now.addr), "%s", plan.address);
    now.prefix = plan.prefix;
    snprintf(now.gw, sizeof(now.gw), "%s", plan.gateway);
    now.metric = plan.metric;
    if (published_same(&prev->pub, &now) && access(g_paths.plan, R_OK) == 0) {
        /* The file already says this. Rewriting it would make v5netd reload
         * the model, so a login that is still valid would cost a reload per
         * round for saying the same thing twice. */
        g_pub = now;
        r->pub = now;
        r->state = "ok";
        r->plan = PLAN_UNCHANGED;
        return finish(r, owner, 0);
    }
    if (lg_atomic_write_path(g_paths.plan, rendered, strlen(rendered)) != 0) {
        snprintf(reason, sizeof(reason), "%.180s: %s", g_paths.plan, strerror(errno));
        verdict(r, "failed", reason);
        return finish(r, owner, 1);
    }
    g_pub = now;
    r->pub = now;
    r->state = "ok";
    r->plan = PLAN_WRITTEN;
    return finish(r, owner, 0);
}

/* ---- a package's run --------------------------------------------------- */

#define UPLINK_BUDGET_INSTRUCTIONS 50000000L
#define UPLINK_BUDGET_MEMORY (8L * 1024 * 1024)
#define UPLINK_HTTP_REQUESTS 32
#define UPLINK_EAP_FRAMES 64
#define UPLINK_EAP_WAIT_MS 15000    /* one v5.eap.recv's most, as the host's own limit is */
#ifndef UPLINK_SLEEP_MS           /* a suite lowers it: the loop does not wait */
#define UPLINK_SLEEP_MS 10000
#endif
#define UPLINK_LOG_LINES 64
#define UPLINK_LOG_BYTES 200
#define UPLINK_STATE_BYTES 4096
#define UPLINK_CALLS_MAX 4096     /* calls a run may make before nobody listens */
#define UPLINK_STATE_NAME ".state" /* beside the secrets, which no field key can be */

static int clock_synced(void)
{
    char reply[64];

    return lg_request(g_state_sock, "GET time.synced", reply, sizeof(reply), 500) == 0 &&
           strcmp(reply, "OK 1") == 0;
}

/* The plugin's account: named on the command line for a test venue, else the
 * image's own. */
static int plug_identity(uid_t *uid, gid_t *gid, char *err, size_t errsz)
{
    struct passwd *pw;

    if (g_plug_uid >= 0 && g_plug_gid >= 0) {
        *uid = (uid_t)g_plug_uid;
        *gid = (gid_t)g_plug_gid;
        return 0;
    }
    pw = getpwnam(UPLINK_PLUG_ACCOUNT);
    if (pw == NULL) {
        snprintf(err, errsz, "there is no %s account in this image", UPLINK_PLUG_ACCOUNT);
        return -1;
    }
    *uid = pw->pw_uid;
    *gid = pw->pw_gid;
    return 0;
}

/* Cut `text` to `max` bytes on a character's boundary. */
static void cut_utf8(char *text, size_t max)
{
    size_t n = strlen(text);

    if (n <= max) {
        return;
    }
    n = max;
    while (n > 0 && ((unsigned char)text[n] & 0xc0) == 0x80) {
        n--;
    }
    text[n] = '\0';
}

/* What the plugin is told, and what it leaves. The settings come by the
 * manifest's fields - the document's values, the defaults, and the secret
 * files - and the state is kept beside the secrets, as one of them. The
 * secrets are the redaction's patterns: every word the plugin says passes
 * them before the runner writes it. */
struct plugin_input {
    char config[16384];                    /* one JSON object */
    char state[UPLINK_STATE_BYTES + 1];    /* the last run's state, as JSON */
    int have_state;
    char state_path[512];
    struct redact_set red;
    struct broker_net net;                /* what the broker may say no to */
    struct broker_eap eap;                /* the link's wire: the runner's own, opened at the first eap call */
    char model_err[200];                  /* why no request leaves, when the rule is unreadable */
    int clock_synced;                     /* asked of the bus once, before the host starts */
};

/* What the run spent, of what the runner counts. */
struct call_spent {
    int http;
    int eap_sent;
    int eap_recv;
    int sleep_ms;
    int lines;
    int have_state;
    char state[UPLINK_STATE_BYTES + 1];    /* the last state the plugin set */
    int tls_used;                         /* a request of the run spoke https */
    int tls_unverified;                   /* ... to a certificate the box could not check */
    char tls_sha256[65];                  /* its digest, then */
};

/* One secret file: its bytes, without the newline an editor leaves. 0, with
 * `have` saying whether there is one; -1 and the reason when it is not
 * readable. */
static int read_secret(char *out, size_t outsz, const char *plugin, const char *key, int *have,
                       char *err, size_t errsz)
{
    static char raw[1024];
    char path[600];
    size_t len = 0;

    *have = 0;
    snprintf(path, sizeof(path), "%s/uplink/%s/%s/%s", g_secrets, g_link, plugin, key);
    if (lg_read_file(path, raw, sizeof(raw), &len) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return 0;
        }
        snprintf(err, errsz, "the secret %s could not be read: %s", key, strerror(errno));
        return -1;
    }
    while (len > 0 && (raw[len - 1] == '\n' || raw[len - 1] == '\r')) {
        len--;
    }
    if (len >= outsz) {
        snprintf(err, errsz, "the secret %s is over %d bytes", key, PLUGIN_TEXT_MAX);
        return -1;
    }
    memcpy(out, raw, len);
    out[len] = '\0';
    *have = 1;
    return 0;
}

/* The plugin's config and state, as this run will tell them. 0, or -1 and the
 * reason - which is a run that failed before there was anything to start. */
static int compose_input(struct plugin_input *in, const struct uplink_login *login,
                         const struct plugin_manifest *m, const char *plugin, char *err,
                         size_t errsz)
{
    static char secret[PLUGIN_FIELDS_MAX][PLUGIN_TEXT_MAX + 1];
    const char *secrets[PLUGIN_FIELDS_MAX];
    int lens[PLUGIN_FIELDS_MAX];
    struct jdoc *doc = NULL;
    struct jval *root = NULL;
    struct jbuf b;
    char jerr[96];
    size_t len = 0;
    int nsecrets = 0;
    int rc = -1;

    memset(in, 0, sizeof(*in));
    jb_init(&b);
    if (login->settings[0] != '\0') {
        doc = jparse(login->settings, strlen(login->settings), jerr, sizeof(jerr));
    }
    if (doc == NULL) {
        snprintf(err, errsz, "the link's settings are not JSON: %.160s", jerr);
        goto out;
    }
    root = jroot(doc);
    if (plugin_settings_check(m, root, jerr, sizeof(jerr)) != 0) {
        snprintf(err, errsz, "the link's settings do not suit the manifest: %.160s", jerr);
        goto out;
    }
    jb_obj(&b);
    for (size_t i = 0; i < m->nfields; i++) {
        const struct plugin_field *f = &m->fields[i];
        struct jval *v = jobj_get(root, f->key);
        char *s = secret[nsecrets];
        int have = 0;

        if (f->type == PFT_PASSWORD) {
            /* Never in the document: read from its file, and made a pattern. */
            if (read_secret(s, sizeof(secret[0]), plugin, f->key, &have, err, errsz) != 0) {
                goto out;
            }
            if (!have) {
                if (f->required) {
                    snprintf(err, errsz, "the password %s is not set", f->key);
                    goto out;
                }
                continue;
            }
            if (plugin_value_check(f, s, jerr, sizeof(jerr)) != 0) {
                snprintf(err, errsz, "the password %s is not valid: %.120s", f->key, jerr);
                goto out;
            }
            jb_key(&b, f->key);
            jb_str(&b, s);
            secrets[nsecrets] = s;
            lens[nsecrets] = (int)strlen(s);
            nsecrets++;
        } else if (v != NULL) {
            jb_key(&b, f->key);
            jb_val(&b, v);
        } else if (f->has_default) {
            jb_key(&b, f->key);
            if (f->type == PFT_INTEGER) {
                jb_int(&b, f->def_int);
            } else if (f->type == PFT_BOOLEAN) {
                jb_bool(&b, f->def_bool);
            } else {
                jb_str(&b, f->def);
            }
        }
    }
    jb_obj_end(&b);
    if (b.err != 0 || strlen(jb_cstr(&b)) >= sizeof(in->config)) {
        snprintf(err, errsz, "the link's settings do not fit what a plugin may be told");
        goto out;
    }
    snprintf(in->config, sizeof(in->config), "%s", jb_cstr(&b));
    if (redact_make(&in->red, secrets, lens, nsecrets) != 0) {
        snprintf(err, errsz, "a password is too short to redact, and no word of the plugin "
                             "could be written");
        goto out;
    }

    /* The state: the last run's, if it left one that is an object. */
    snprintf(in->state_path, sizeof(in->state_path), "%s/uplink/%s/%s/" UPLINK_STATE_NAME,
             g_secrets, g_link, plugin);
    if (lg_read_file(in->state_path, in->state, sizeof(in->state), &len) == 0) {
        in->state[len] = '\0';
        jdoc_free(doc);
        doc = jparse(in->state, len, jerr, sizeof(jerr));
        if (doc != NULL && jis_obj(jroot(doc))) {
            in->have_state = 1;
        }
    }
    rc = 0;
out:
    jb_free(&b);
    jdoc_free(doc);
    return rc;
}

/* The state the plugin set, kept for the next run: like a secret, beside
 * them. A run that leaves no state leaves the last one alone. */
static void plugin_state_write(const struct plugin_input *in, const struct call_spent *spent,
                               const char *plugin)
{
    char dir[512];

    snprintf(dir, sizeof(dir), "%s/uplink/%s/%s", g_secrets, g_link, plugin);
    if (lg_mkdir_p(dir, 0700) != 0) {
        say("v5uplink: %s: the plugin's state could not be kept: %s", g_link, strerror(errno));
        return;
    }
    if (lg_atomic_write_path_mode(in->state_path, spent->state, strlen(spent->state), 0600) != 0) {
        say("v5uplink: %s: the plugin's state could not be written: %s", g_link, strerror(errno));
    }
}

static void sleep_ms(long long ms)
{
    struct timespec ts;

    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* What the broker may say no to, gathered before the host starts and changed
 * by nobody after: the link's own facts and resolvers, every IPv4 address of
 * the box, the bearer's subnet, the LAN's, and the model's (v5netd's
 * net.json - the rule is read from the model, never copied into the runner).
 * A rule that cannot be read refuses every request: nothing is guessed. */
static void broker_env(struct plugin_input *in, const struct link_facts *facts)
{
    static char model[65536];
    struct ifaddrs *list = NULL, *ifa;
    char err[BROKER_WHY_MAX], ip[INET_ADDRSTRLEN];
    size_t len = 0;
    int missed = 0;

    broker_net_init(&in->net, g_device);
    broker_net_link(&in->net, facts->address, facts->prefix, facts->gateway);
    for (int i = 0; i < facts->ndns && i < BROKER_DNS_MAX; i++) {
        (void)broker_net_add_resolver(&in->net, facts->dns[i]);
    }
    if (getifaddrs(&list) == 0) {
        for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET) {
                continue;
            }
            if (inet_ntop(AF_INET, &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr, ip,
                          sizeof(ip)) != NULL &&
                broker_net_add_own(&in->net, ip, ifa->ifa_name) != 0) {
                missed++;
            }
        }
        freeifaddrs(list);
    }
    in->model_err[0] = '\0';
    if (missed > 0) {
        snprintf(in->model_err, sizeof(in->model_err),
                 "the box has more addresses than the broker lists (%d)", BROKER_OWN_MAX);
    } else if (g_bearer[0] != '\0' &&
               broker_net_add_subnet(&in->net, g_bearer, "the bearer's", err, sizeof(err)) != 0) {
        snprintf(in->model_err, sizeof(in->model_err), "the bearer's subnet is not one: %.100s",
                 g_bearer);
    } else if (broker_net_add_subnet(&in->net, g_lan, "the LAN's", err, sizeof(err)) != 0) {
        snprintf(in->model_err, sizeof(in->model_err), "the LAN's subnet is not one: %.100s", g_lan);
    } else if (lg_read_file(g_net_model, model, sizeof(model) - 1, &len) != 0) {
        snprintf(in->model_err, sizeof(in->model_err), "%.150s cannot be read", g_net_model);
    } else {
        model[len] = '\0';
        if (broker_net_add_model(&in->net, model, len, err, sizeof(err)) != 0) {
            snprintf(in->model_err, sizeof(in->model_err), "%.190s", err);
        }
    }
}

/* The answer to a call that is refused. `budget` names a limit: it ends the
 * run, and the script cannot catch it. */
static void refuse_call(char *reply, size_t replysz, long id, const char *code, int budget,
                        const char *fmt, ...)
{
    char text[240];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    (void)plugin_answer(reply, replysz, id, 0, code, text, budget ? ",\"budget\":true" : NULL);
}

/* One request of the plugin's (ADR-0054, section 9.1): the broker judges the
 * call the host wrote - its URL, its destination, its headers and its body -
 * sends it over the link, and hands back the far end's answer in one record.
 * A refusal is the plugin's to catch; a limit was judged before, at the
 * gate, and ends the run there. Nothing in an answer is believed: what the
 * plugin makes of it is its own, and every word it says afterwards passes
 * the redaction. */
static void serve_http(struct plugin_input *in, const struct plugin_manifest *m,
                       const struct jval *root, const char *record, long long left_ms,
                       struct call_spent *spent, char *reply, size_t replysz, long id)
{
    static struct broker_header headers[BROKER_HEADERS_MAX];
    static struct broker_header answer_headers[BROKER_ANSWER_HEADERS_MAX];
    static unsigned char answer_body[BROKER_BODY_BYTES];
    static char members[PLUGIN_RECORD_MAX + 1];
    struct broker_request req;
    struct broker_rules rules;
    struct broker_answer ans;
    char why[BROKER_WHY_MAX], code[32];

    if (broker_record_has_nul(record) != 0) {
        refuse_call(reply, replysz, id, "http_refused", 0,
                    "a call with a NUL byte in it is not one the broker reads");
        return;
    }
    if (broker_request_from_json(root, &req, headers, BROKER_HEADERS_MAX, why, sizeof(why)) != 0) {
        refuse_call(reply, replysz, id, "http_refused", 0, "%.200s", why);
        return;
    }
    if (in->model_err[0] != '\0') {
        refuse_call(reply, replysz, id, "http_refused", 0,
                    "no request leaves while the destination rule cannot be read: %.150s",
                    in->model_err);
        return;
    }
    memset(&ans, 0, sizeof(ans));
    ans.headers = answer_headers;
    ans.body = answer_body;
    ans.body_cap = sizeof(answer_body);
    memset(&rules, 0, sizeof(rules));
    rules.clock_synced = in->clock_synced;
    rules.tls_unsynced = m->tls_unsynced;
    rules.ca_file = g_ca_file;
    rules.timeout_ms = left_ms < BROKER_HTTP_MS ? left_ms : BROKER_HTTP_MS;
    if (broker_http(&in->net, &req, &rules, &ans, code, sizeof(code), why, sizeof(why)) != 0) {
        refuse_call(reply, replysz, id, code, 0, "%.200s", why);
        return;
    }
    if (ans.tls_used) {
        spent->tls_used = 1;
        if (!ans.tls_verified) {
            spent->tls_unverified = 1;
            memcpy(spent->tls_sha256, ans.tls_sha256, sizeof(spent->tls_sha256));
        }
    }
    if (broker_answer_json(&ans, members, sizeof(members) - 32, why, sizeof(why)) != 0) {
        refuse_call(reply, replysz, id, "http_refused", 0, "%.200s", why);
        return;
    }
    (void)plugin_answer(reply, replysz, id, 1, NULL, NULL, members);
}

/* One frame of the plugin's, each way (ADR-0054, section 9.3). The runner
 * holds the packet socket on the link's device and builds the Ethernet header
 * itself, so a plugin cannot name an address: it writes the EAPOL body, and
 * it reads one. The capability and the frames were judged at the gate; what
 * is refused here is the plugin's to catch. `passed` counts a body that came
 * back - a wait that ends with nothing spent none of the run's frames. */
static void serve_eap(struct plugin_input *in, const struct jval *root, const char *op,
                      long long left_ms, int *passed, char *reply, size_t replysz, long id)
{
    static unsigned char body[BROKER_EAP_BODY_MAX];
    static char members[PLUGIN_RECORD_MAX + 1];
    struct jval *v;
    const char *s;
    long long ms;
    char why[BROKER_WHY_MAX];
    size_t len;
    int n;

    if (broker_eap_open(&in->eap, &in->net, why, sizeof(why)) != 0) {
        refuse_call(reply, replysz, id, "eap_refused", 0, "%.200s", why);
        return;
    }
    if (strcmp(op, "eap_send") == 0) {
        v = jobj_get(root, "data");
        if (v == NULL || !jis_str(v) || jstr(v, &s) != 0) {
            refuse_call(reply, replysz, id, "eap_refused", 0, "the call's data is not a string");
            return;
        }
        len = strlen(s);
        if (len > (size_t)4 * ((BROKER_EAP_BODY_MAX + 2) / 3)) {
            refuse_call(reply, replysz, id, "eap_refused", 0, "an EAPOL body is at most %d bytes",
                        BROKER_EAP_BODY_MAX);
            return;
        }
        n = lg_b64_decode(s, len, (char *)body, sizeof(body));
        if (n < 0) {
            refuse_call(reply, replysz, id, "eap_refused", 0, "the call's data is not base64");
            return;
        }
        if (broker_eap_send(&in->eap, body, (size_t)n, why, sizeof(why)) != 0) {
            refuse_call(reply, replysz, id, "eap_refused", 0, "%.200s", why);
            return;
        }
        (void)plugin_answer(reply, replysz, id, 1, NULL, NULL, NULL);
        return;
    }
    v = jobj_get(root, "timeout_ms");
    if (v == NULL || !jis_int(v) || jint(v, &ms) != 0 || ms < 0 || ms > UPLINK_EAP_WAIT_MS) {
        refuse_call(reply, replysz, id, "value_error", 0, "v5.eap.recv waits 0 to %d milliseconds",
                    UPLINK_EAP_WAIT_MS);
        return;
    }
    /* A wait is never longer than the run has left. */
    if (ms > left_ms) {
        ms = left_ms;
    }
    n = broker_eap_recv(&in->eap, body, sizeof(body), (long)ms, why, sizeof(why));
    if (n < 0) {
        refuse_call(reply, replysz, id, "eap_refused", 0, "%.200s", why);
        return;
    }
    if (n == 0) {
        (void)plugin_answer(reply, replysz, id, 1, NULL, NULL, NULL);
        return;
    }
    memcpy(members, ",\"data\":\"", 9);
    if (lg_b64_encode(members + 9, sizeof(members) - 9, body, (size_t)n, LG_B64_PADDED) < 0) {
        refuse_call(reply, replysz, id, "eap_refused", 0, "the body that came would not encode");
        return;
    }
    (void)strcat(members, "\"");
    *passed += 1;
    (void)plugin_answer(reply, replysz, id, 1, NULL, NULL, members);
}

/* Answer one call of the plugin: `reply` always holds the answer. The pure
 * calls never come here; each call that does has its limit judged by the
 * runner, which trusts nothing the host says about itself. */
static void serve_call(struct plugin_input *in, const struct plugin_manifest *m,
                      const struct plugin_limits *lim, const char *plugin, const char *version,
                      const struct plugin_msg *msg, struct call_spent *spent, long long left_ms,
                      char *reply, size_t replysz)
{
    static char text[PLUGIN_RECORD_MAX + 1];   /* a redaction's scratch */
    struct jdoc *doc;
    struct jval *root, *v;
    struct jbuf b;
    char jerr[96];
    const char *s;
    const char *op = msg->op;
    long long ms;
    long long id = msg->id;
    size_t len;

    doc = jparse(msg->text, strlen(msg->text), jerr, sizeof(jerr));
    if (doc == NULL || !jis_obj(jroot(doc))) {
        refuse_call(reply, replysz, id, "forbidden", 0, "the call is not a JSON object");
        return;
    }
    root = jroot(doc);

    if (strcmp(op, "http") == 0) {
        if ((m->caps & PLUGIN_CAP_HTTP) == 0) {
            refuse_call(reply, replysz, id, "http_refused", 0,
                        "the manifest does not declare the http capability");
        } else if (spent->http >= lim->http_requests) {
            refuse_call(reply, replysz, id, "http_refused", 1, "the run has spent its %d requests",
                        lim->http_requests);
        } else {
            spent->http++;
            serve_http(in, m, root, msg->text, left_ms, spent, reply, replysz, id);
        }
    } else if (strcmp(op, "eap_send") == 0 || strcmp(op, "eap_recv") == 0) {
        if ((m->caps & PLUGIN_CAP_EAP) == 0) {
            refuse_call(reply, replysz, id, "eap_refused", 0,
                        "the manifest does not declare the eap capability");
        } else if (op[4] == 's') {
            /* A body sent is a body spent, as a request is: judged at the gate. */
            if (spent->eap_sent >= lim->eap_frames) {
                refuse_call(reply, replysz, id, "eap_refused", 1, "the run has spent its %d frames",
                            lim->eap_frames);
            } else {
                spent->eap_sent++;
                serve_eap(in, root, op, left_ms, NULL, reply, replysz, id);
            }
        } else if (spent->eap_recv >= lim->eap_frames) {
            refuse_call(reply, replysz, id, "eap_refused", 1, "the run has been given its %d frames",
                        lim->eap_frames);
        } else {
            /* A body that comes back is counted when it comes. */
            serve_eap(in, root, op, left_ms, &spent->eap_recv, reply, replysz, id);
        }
    } else if (strcmp(op, "sleep") == 0) {
        v = jobj_get(root, "ms");
        if (v == NULL || !jis_int(v) || jint(v, &ms) != 0 || ms < 1 || ms > 60000) {
            refuse_call(reply, replysz, id, "value_error", 0, "v5.sleep takes 1 to 60000 milliseconds");
        } else if (spent->sleep_ms + ms > lim->sleep_ms) {
            refuse_call(reply, replysz, id, "sleep_refused", 1, "the run may sleep %d ms in all",
                        lim->sleep_ms);
        } else if (ms > left_ms) {
            refuse_call(reply, replysz, id, "sleep_refused", 1,
                        "the run has %lld ms left, and none to sleep", left_ms);
        } else {
            sleep_ms(ms);
            spent->sleep_ms += (int)ms;
            (void)plugin_answer(reply, replysz, id, 1, NULL, NULL, NULL);
        }
    } else if (strcmp(op, "log") == 0) {
        v = jobj_get(root, "text");
        if (v == NULL || !jis_str(v) || jstr(v, &s) != 0) {
            refuse_call(reply, replysz, id, "value_error", 0, "v5.log takes a string");
        } else if (spent->lines >= lim->log_lines) {
            refuse_call(reply, replysz, id, "log_refused", 1, "the run may write %d lines",
                        lim->log_lines);
        } else {
            /* The whole text is redacted first and cut to its line afterwards. */
            snprintf(text, sizeof(text), "%s", s);
            len = redact_text(&in->red, text, strlen(text));
            text[len] = '\0';
            cut_utf8(text, UPLINK_LOG_BYTES);
            one_line(text);
            audit_plugin_line(plugin, version, text);
            spent->lines++;
            (void)plugin_answer(reply, replysz, id, 1, NULL, NULL, NULL);
        }
    } else if (strcmp(op, "state_set") == 0) {
        v = jobj_get(root, "value");
        jb_init(&b);
        if (v == NULL || !jis_obj(v) || jb_val(&b, v) != 0 || b.err != 0) {
            refuse_call(reply, replysz, id, "value_error", 0, "the state is a table of names");
        } else if (strlen(jb_cstr(&b)) > (size_t)lim->state_bytes) {
            refuse_call(reply, replysz, id, "state_refused", 1, "the state is at most %d bytes",
                        lim->state_bytes);
        } else {
            snprintf(spent->state, sizeof(spent->state), "%s", jb_cstr(&b));
            spent->have_state = 1;
            (void)plugin_answer(reply, replysz, id, 1, NULL, NULL, NULL);
        }
        jb_free(&b);
    } else {
        refuse_call(reply, replysz, id, "forbidden", 0, "there is no call named %.32s", op);
    }
    jdoc_free(doc);
}

/* The plan's schema is the runner's to write: a plugin's table carries none
 * (the design's script says v5.plan{ ttl_s = 600 }), and the record the table
 * came in is the runner's own. The new length, or (size_t)-1 when it does not
 * fit. */
static size_t stamp_schema(char *text, size_t len, size_t outsz)
{
    static const char schema[] = "\"schema\":\"v5.uplink.plan.v1\"";
    static char buf[PLUGIN_RECORD_MAX + 1];
    size_t n = sizeof(schema) - 1;

    if (len < 2 || text[0] != '{' || len + n + 3 > sizeof(buf)) {
        return len;               /* no object: the plan's own rules say so */
    }
    buf[0] = '{';
    memcpy(buf + 1, schema, n);
    if (len == 2) {
        buf[1 + n] = '}';
        n += 2;
    } else {
        buf[1 + n] = ',';
        memcpy(buf + 2 + n, text + 1, len - 1);
        n += 1 + len;
    }
    if (n + 1 > outsz) {
        return (size_t)-1;
    }
    memcpy(text, buf, n);
    text[n] = '\0';
    return n;
}

/* One login on one link, for one event, when the login is a package
 * (ADR-0054): the package is validated, started confined, and listened to
 * until it says its plan or its failure - or loses the right to be listened
 * to. Returns the exit status. */
static int run_package(struct run_result *r, const struct uplink_link *l, const char *event,
                       const struct state_view *prev, const struct uplink_env *env)
{
    static char record[PLUGIN_RECORD_MAX + 1];
    static struct plugin_msg msg;
    static struct plugin_input in;
    static struct call_spent spent;
    static char reply[PLUGIN_RECORD_MAX + 1];   /* an answer's room: an http answer is a record */
    struct plugin_sandbox_req req;
    struct plugin_sandbox sb;
    struct plugin_exit how;
    struct plugin_limits lim;
    struct plugin_start start;
    struct plugin_link link;
    struct plugin_manifest manifest;
    struct link_facts facts;
    const char *dns[UPLINK_DNS_MAX];
    char err[UPLINK_ERRLEN];
    char reason[UPLINK_ERRLEN];
    char dir[PATH_MAX];
    char rootdir[300];
    const char *name = l->login.plugin;
    unsigned long long deadline = lg_mono_ms() + (unsigned long long)g_timeout_ms;
    size_t plan_len;
    size_t len;
    long long remaining;
    unsigned long long now_ms;
    int outcome = 0;            /* 1 a plan, 2 a failure, 3 the deadline, 4 a record over the bound */
    int calls = 0;
    ssize_t n;

    snprintf(dir, sizeof(dir), "%s/%s", g_dir, name);
    snprintf(r->plugin, sizeof(r->plugin), "%s", name);
    if (plugin_package_check(dir, name, g_link_names, UPLINK_NLINKS, UPLINK_CAPS_SERVED,
                             &manifest, err, sizeof(err)) != 0) {
        /* A package that stops validating is absent, with the reason in the
         * audit row: there is nothing here that ran, or could. */
        verdict(r, "absent", err);
        return finish(r, "", 0);
    }
    snprintf(r->version, sizeof(r->version), "%s", manifest.version);
    memset(&spent, 0, sizeof(spent));

    /* What the plugin will be told, and nothing else: its settings with their
     * secrets, the link's facts, the event, the state and the clock. */
    if (compose_input(&in, &l->login, &manifest, name, err, sizeof(err)) != 0) {
        /* Nothing was started, so nothing of the plugin reached a word. */
        verdict(r, "failed", err);
        return finish(r, "", 1);
    }
    link_facts(&facts);
    broker_env(&in, &facts);
    /* The link's wire is the runner's: opened at the plugin's first eap call,
     * and gone when the run ends. */
    broker_eap_init(&in.eap);
    in.clock_synced = clock_synced();
    link.id = g_link;
    link.kind = "wire";
    link.device = g_device;
    link.address = facts.address;
    link.prefix = facts.prefix;
    link.gateway = facts.gateway;
    for (int i = 0; i < facts.ndns && i < UPLINK_DNS_MAX; i++) {
        dns[i] = facts.dns[i];
    }
    link.dns = dns;
    link.ndns = facts.ndns;
    memset(&start, 0, sizeof(start));
    start.plugin = name;
    start.version = r->version;
    start.entry = manifest.entry;
    start.event = event;
    start.link = &link;
    start.config = in.config;
    start.state = in.have_state ? in.state : NULL;
    start.clock_synced = in.clock_synced;
    memset(&lim, 0, sizeof(lim));
    lim.wall_ms = g_timeout_ms;
    lim.instructions = UPLINK_BUDGET_INSTRUCTIONS;
    lim.memory_bytes = UPLINK_BUDGET_MEMORY;
    lim.http_requests = UPLINK_HTTP_REQUESTS;
    lim.eap_frames = UPLINK_EAP_FRAMES;
    lim.sleep_ms = UPLINK_SLEEP_MS;
    lim.log_lines = UPLINK_LOG_LINES;
    lim.state_bytes = UPLINK_STATE_BYTES;
    if (plugin_start_record(record, sizeof(record), &start, &lim) != 0) {
        verdict(r, "failed", "the start record does not fit the protocol's bound");
        return finish(r, "", 1);
    }

    memset(&req, 0, sizeof(req));
    req.host = g_host;
    req.package = dir;
    snprintf(rootdir, sizeof(rootdir), "%s/.plugroot", g_rundir);
    (void)rmdir(rootdir);
    req.root = rootdir;
    if (plug_identity(&req.uid, &req.gid, err, sizeof(err)) != 0) {
        verdict(r, "failed", err);
        return finish(r, "", 1);
    }
    if (lg_mkdir_p(rootdir, 0700) != 0) {
        snprintf(reason, sizeof(reason), "%.180s: %s", rootdir, strerror(errno));
        verdict(r, "failed", reason);
        return finish(r, "", 1);
    }
    if (plugin_sandbox_start(&req, &sb, err, sizeof(err)) != 0) {
        (void)rmdir(rootdir);
        snprintf(reason, sizeof(reason), "could not start the plugin host: %.200s", err);
        verdict(r, "failed", reason);
        return finish(r, "", 1);
    }

    /* The runner listens, and answers each call under its limit. */
    if (plugin_send(sb.chan, record, strlen(record)) == 0) {
        while (outcome == 0) {
            now_ms = lg_mono_ms();
            if (now_ms >= deadline) {
                outcome = 3;
                break;
            }
            remaining = (long long)(deadline - now_ms);
            n = plugin_recv(sb.chan, record, (int)remaining);
            if (n == 0) {
                break;          /* the host is gone */
            }
            if (n < 0) {
                if (errno == ETIMEDOUT) {
                    outcome = 3;
                } else if (errno == EMSGSIZE) {
                    outcome = 4;
                }
                break;
            }
            if (plugin_msg_parse(record, (size_t)n, &msg, err, sizeof(err)) != 0) {
                snprintf(reason, sizeof(reason), "a record the protocol does not know: %.180s", err);
                outcome = 2;
                snprintf(msg.text, sizeof(msg.text), "%s", reason);
                break;
            }
            if (msg.kind == PLUGIN_MSG_PLAN) {
                outcome = 1;
                break;
            }
            if (msg.kind == PLUGIN_MSG_FAIL) {
                outcome = 2;
                break;
            }
            calls++;
            if (calls > UPLINK_CALLS_MAX) {
                /* Past this nobody listens: one answer ends the run. */
                (void)plugin_answer(reply, sizeof(reply), msg.id, 0, "forbidden",
                                    "the run made more calls than anybody answers",
                                    ",\"budget\":true");
            } else {
                serve_call(&in, &manifest, &lim, name, r->version, &msg, &spent, remaining,
                           reply, sizeof(reply));
            }
            (void)plugin_send(sb.chan, reply, strlen(reply));
        }
    }
    (void)plugin_sandbox_finish(&sb, &how);
    broker_eap_close(&in.eap);
    (void)rmdir(rootdir);
    r->requests = spent.http;
    if (spent.tls_used) {
        r->tls = spent.tls_unverified ? "unverified" : "verified";
        if (spent.tls_unverified) {
            memcpy(r->cert, spent.tls_sha256, sizeof(r->cert));
        }
    }
    if (spent.have_state) {
        plugin_state_write(&in, &spent, name);
    }

    if (how.setup_errno != 0) {
        r->exit_code = -1;
        snprintf(reason, sizeof(reason), "the sandbox could not be built (%.24s): %s",
                 how.step, strerror(how.setup_errno));
        verdict(r, "failed", reason);
        return finish(r, "", 1);
    }
    if (outcome == 1) {
        /* The plan as the plugin said it, with its secrets asterisks - before
         * the plan's own rules read it, so that a note is cut only after. */
        plan_len = redact_json(&in.red, msg.text, strlen(msg.text));
        if (plan_len != (size_t)-1) {
            plan_len = stamp_schema(msg.text, plan_len, sizeof(msg.text));
        }
        if (plan_len == (size_t)-1) {
            verdict(r, "rejected", "the plan's text is not one the runner can read for secrets");
            return finish(r, name, 1);
        }
        return judge_output(r, name, msg.text, plan_len, prev, env, &in.red);
    }
    if (!how.exited) {
        r->exit_code = how.signal > 0 ? 128 + how.signal : -1;
    } else {
        r->exit_code = how.code;
    }
    if (outcome == 2) {
        /* The reason is the plugin's own word: redacted whole, then its first
         * line, cut on a character's boundary to the row's length. */
        len = redact_text(&in.red, msg.text, strlen(msg.text));
        msg.text[len] = '\0';
        first_line(msg.text, reason, sizeof(reason));
        verdict(r, "failed", reason[0] != '\0' ? reason : "the plugin failed without a reason");
        return finish(r, name, 1);
    }
    if (outcome == 3) {
        verdict(r, "failed", "deadline: the plugin did not finish in time");
        return finish(r, name, 1);
    }
    if (outcome == 4) {
        verdict(r, "failed", "record_too_large: the host sent more than a record may hold");
        return finish(r, name, 1);
    }
    if (how.signal == SIGSYS) {
        verdict(r, "failed", "forbidden: the plugin host made a system call outside its allow-list");
    } else if (how.signal == SIGXFSZ) {
        verdict(r, "failed", "forbidden: the plugin host tried to write a file");
    } else if (how.signal == SIGXCPU) {
        verdict(r, "failed", "budget_cpu: the plugin host ran out of processor time");
    } else if (how.signal != 0) {
        snprintf(reason, sizeof(reason), "the plugin host died on signal %d", how.signal);
        verdict(r, "failed", reason);
    } else if (how.known && how.code == 0) {
        verdict(r, "failed", "no_result: the plugin host ended without a plan or a failure");
    } else if (how.known) {
        snprintf(reason, sizeof(reason), "the plugin host exited %d", how.code);
        verdict(r, "failed", reason);
    } else {
        verdict(r, "failed", "the sandbox's owner is gone without a report");
    }
    return finish(r, name, 1);
}

/* One login on one link, for one event. Returns the exit status: 0 for ok and
 * absent, 1 for failed and rejected. */
static int run_link(const char *event, struct run_result *r)
{
    struct uplink_env env;
    struct doc_src ds;
    struct state_view prev;
    char reason[UPLINK_ERRLEN];
    int kind;
    const char *name;
    const struct uplink_link *l;

    memset(r, 0, sizeof(*r));
    r->state = "failed";
    r->why = event;
    r->exit_code = -1;
    r->tls = "-";
    snprintf(r->version, sizeof(r->version), "-");
    if (!g_bearer_cli && g_bearer_dev[0] != '\0') {
        derive_bearer(g_bearer, sizeof(g_bearer));
    }
    uplink_env(&env);
    g_run_t0 = lg_mono_ms();
    state_read(&prev);

    kind = doc_load(&ds, 1);
    if (kind == DOC_REFUSED) {
        snprintf(reason, sizeof(reason), "the link document was refused: %.220s", ds.err);
        verdict(r, "failed", reason);
        return finish(r, "", 1);
    }
    if (kind == DOC_NONE) {
        verdict(r, "absent", "no link document, and no older file to adopt one from");
        return finish(r, "", 0);
    }
    l = uplink_doc_get(&ds.doc, g_link);
    if (l == NULL) {
        verdict(r, "failed", "the link document has no such link");
        return finish(r, "", 1);
    }
    if (!l->enable) {
        verdict(r, "absent", "the link is disabled");
        return finish(r, "", 0);
    }
    if (l->login.mode == UPLINK_LOGIN_NONE) {
        verdict(r, "absent", "the link has no login");
        return finish(r, "", 0);
    }
    name = l->login.plugin;
    snprintf(r->plugin, sizeof(r->plugin), "%s", name);
    return run_package(r, l, event, &prev, &env);
}

/* ---- status ----------------------------------------------------------- */

static const char *doc_kind_name(int kind)
{
    switch (kind) {
    case DOC_FILE: return "document";
    case DOC_ADOPTED: return "adopted";
    default: return "none";
    }
}

static int cmd_status(void)
{
    static char state_raw[2048];
    struct doc_src ds;
    struct jdoc *state = NULL;
    struct jval *last = NULL;
    struct jbuf b;
    char jerr[80];
    char ts[32];
    size_t len = 0;
    int kind = doc_load(&ds, 1);
    const struct uplink_link *l =
        kind == DOC_FILE || kind == DOC_ADOPTED ? uplink_doc_get(&ds.doc, g_link) : NULL;

    if (lg_read_file(g_paths.state, state_raw, sizeof(state_raw), &len) == 0) {
        state_raw[len] = '\0';
        state = jparse(state_raw, len, jerr, sizeof(jerr));
        last = state != NULL ? jroot(state) : NULL;
    }
    lg_iso8601(ts, sizeof(ts));
    jb_init(&b);
    jb_obj(&b);
    jb_kv_str(&b, "schema", "v5.uplink.status.v2");
    jb_kv_str(&b, "version", UPLINK_VERSION);
    jb_kv_str(&b, "ts", ts);
    jb_kv_str(&b, "link", g_link);
    jb_kv_str(&b, "device", g_device);
    jb_kv_str(&b, "doc", g_doc);
    jb_kv_str(&b, "doc_source", kind == DOC_REFUSED ? "refused" : doc_kind_name(kind));
    if (kind == DOC_REFUSED) {
        jb_kv_str(&b, "doc_error", ds.err);
    }
    jb_key(&b, "address");
    if (l != NULL) {
        jb_obj(&b);
        jb_kv_str(&b, "mode", uplink_addr_mode_name(l->address.mode));
        jb_obj_end(&b);
    } else {
        jb_null(&b);
    }
    jb_key(&b, "login");
    if (l != NULL) {
        jb_obj(&b);
        jb_kv_str(&b, "mode", uplink_login_mode_name(l->login.mode));
        jb_kv_str(&b, "plugin", l->login.plugin);
        jb_kv_int(&b, "interval_s", l->login.interval_s);
        jb_obj_end(&b);
    } else {
        jb_null(&b);
    }
    jb_kv_str(&b, "plugins_dir", g_dir);
    jb_kv_str(&b, "plan", g_paths.plan);
    jb_kv_bool(&b, "plan_present", access(g_paths.plan, R_OK) == 0);
    jb_key(&b, "last");
    if (last != NULL && jis_obj(last)) {
        jb_obj(&b);
        jb_kv_str(&b, "state", jobj_str(last, "state", ""));
        jb_kv_str(&b, "ts", jobj_str(last, "ts", ""));
        jb_kv_int(&b, "exit", jobj_int(last, "exit", -1));
        jb_kv_str(&b, "reason", jobj_str(last, "reason", ""));
        jb_kv_str(&b, "valid_until", jobj_str(last, "valid_until", ""));
        jb_obj_end(&b);
    } else {
        jb_null(&b);
    }
    jb_obj_end(&b);
    if (b.err) {
        jb_free(&b);
        if (state != NULL) {
            jdoc_free(state);
        }
        fprintf(stderr, "v5uplink: could not render status\n");
        return 1;
    }
    printf("%s\n", jb_cstr(&b));
    jb_free(&b);
    if (state != NULL) {
        jdoc_free(state);
    }
    return 0;
}

/* ---- check and render -------------------------------------------------- */

/* What the control plane sends on stdin with --secrets-stdin: the password
 * fields of the settings, a JSON object of strings, which never enter the
 * document. They are judged here and written to their files by the engine. */
#define UPLINK_SECRETS_MAX 16384

static int read_stdin(char *out, size_t outsz, size_t *len)
{
    size_t got = 0;

    for (;;) {
        ssize_t n = read(STDIN_FILENO, out + got, outsz - 1 - got);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            break;
        }
        got += (size_t)n;
        if (got >= outsz - 1) {
            return -1;                 /* more than a plugin may be told */
        }
    }
    out[got] = '\0';
    *len = got;
    return 0;
}

/* Whether a password field of this plugin has its file: <secrets>/uplink/
 * <link>/<plugin>/<key>. `ctx` is the plugin's id; the key is one the manifest
 * declared, so it is a file's name and not a path. */
static int secret_file_here(void *ctx, const char *key)
{
    char path[600];

    snprintf(path, sizeof(path), "%s/uplink/%s/%s/%s", g_secrets, g_link, (const char *)ctx, key);
    return access(path, R_OK) == 0;
}

/* The control plane's checker: 0 when the document at --doc is one the box
 * will take, 1 and the rule on stderr when it is not. The document's rules
 * come first; then, for a link with a plugin, the plugin's own word on its
 * settings - the package as it stands, every setting against the fields its
 * manifest declares, and the passwords sent on stdin and lying in their files.
 * The page never judges a setting, and neither does the engine: this is the
 * one checker. */
static int cmd_check(void)
{
    struct doc_src ds;
    static char given[UPLINK_SECRETS_MAX];
    struct jdoc *secrets = NULL;
    char err[UPLINK_ERRLEN], jerr[80];
    size_t len = 0;

    if (doc_load(&ds, 0) != DOC_FILE) {
        fprintf(stderr, "v5uplink: %s\n",
                ds.kind == DOC_REFUSED ? ds.err : "no link document at the path given");
        return 1;
    }
    if (g_secrets_stdin && read_stdin(given, sizeof(given), &len) != 0) {
        fprintf(stderr, "v5uplink: the secrets on stdin are over %d bytes\n", UPLINK_SECRETS_MAX);
        return 1;
    }
    if (len > 0) {
        secrets = jparse(given, len, jerr, sizeof(jerr));
    }
    if (len > 0 && (secrets == NULL || !jis_obj(jroot(secrets)))) {
        fprintf(stderr, "v5uplink: the secrets on stdin are not a JSON object\n");
        return 1;
    }
    for (int i = 0; i < ds.doc.nlinks; i++) {
        const struct uplink_link *l = &ds.doc.links[i];
        struct plugin_manifest m;
        struct jdoc *settings = NULL;
        char dir[PATH_MAX];
        int rc;

        if (l->login.mode != UPLINK_LOGIN_PLUGIN) {
            continue;
        }
        snprintf(dir, sizeof(dir), "%s/%s", g_dir, l->login.plugin);
        if (plugin_package_check(dir, l->login.plugin, g_link_names, UPLINK_NLINKS,
                                 UPLINK_CAPS_SERVED, &m, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5uplink: %s\n", err);
            return 1;
        }
        if (l->login.settings[0] != '\0') {
            settings = jparse(l->login.settings, strlen(l->login.settings), jerr, sizeof(jerr));
        }
        rc = plugin_settings_check(&m, settings != NULL ? jroot(settings) : NULL, err,
                                   sizeof(err));
        if (settings != NULL) {
            jdoc_free(settings);
        }
        if (rc == 0) {
            rc = plugin_secrets_check(&m, secrets != NULL ? jroot(secrets) : NULL,
                                      secret_file_here, (void *)l->login.plugin, err, sizeof(err));
        }
        if (rc != 0) {
            fprintf(stderr, "v5uplink: %s: %s\n", l->login.plugin, err);
            return 1;
        }
    }
    if (secrets != NULL) {
        jdoc_free(secrets);
    }
    return 0;
}

/* Write a file under /data only when its content changes. These files are
 * rendered at every boot, and a rewrite that says the same thing would cost
 * the flash a wear cycle and the next reader a new inode for nothing. */
static int write_if_changed(const char *path, const char *data, size_t len, mode_t mode)
{
    static char have[UPLINK_DOC_MAX + 1];
    size_t have_len = 0;

    if (lg_read_file(path, have, sizeof(have), &have_len) == 0 && have_len == len &&
        memcmp(have, data, len) == 0) {
        return 0;
    }
    return lg_atomic_write_path_mode(path, data, len, mode);
}

static int cmd_render(void)
{
    static char old[UPLINK_ENV_MAX + 1];
    struct doc_src ds;
    struct run_result r;
    char wan[UPLINK_ENV_MAX];
    char login[UPLINK_ENV_MAX];
    char json[UPLINK_DOC_MAX];
    char err[UPLINK_ERRLEN];
    size_t len = 0;
    const char *old_wan = NULL;
    int kind;

    /* The truth is written first: a document adopted here is the document from
     * now on, and the two files are rendered from it, never the other way. */
    kind = doc_load(&ds, 1);
    if (kind == DOC_REFUSED) {
        say("v5uplink: %s", ds.err);
        return 1;
    }
    if (kind == DOC_NONE) {
        say("v5uplink: no document at %s, and no older file to adopt one from", g_doc);
        return 0;
    }
    if (lg_read_file(g_wan_env, old, sizeof(old), &len) == 0) {
        old_wan = old;
    } else if (errno != ENOENT && errno != ENOTDIR) {
        say("v5uplink: %.180s: %s", g_wan_env, strerror(errno));
        return 1;
    }
    if (uplink_doc_render(&ds.doc, old_wan, wan, sizeof(wan), login, sizeof(login),
                          err, sizeof(err)) != 0) {
        say("v5uplink: %s", err);
        return 1;
    }
    if (kind == DOC_ADOPTED) {
        if (uplink_doc_json(&ds.doc, json, sizeof(json)) != 0 ||
            write_if_changed(g_doc, json, strlen(json), 0600) != 0) {
            say("v5uplink: could not write %s: %s", g_doc, strerror(errno));
            return 1;
        }
        memset(&r, 0, sizeof(r));
        r.state = "ok";
        r.why = "adopted";
        r.tls = "-";
        snprintf(r.version, sizeof(r.version), "-");
        r.plan = PLAN_ADOPTED;
        audit(&r);
        say("v5uplink: adopted %s and %s into %s", g_wan_env, g_old_conf, g_doc);
    }
    if (write_if_changed(g_wan_env, wan, strlen(wan), 0600) != 0 ||
        write_if_changed(g_login_env, login, strlen(login), 0600) != 0) {
        say("v5uplink: could not render beside %s: %s", g_doc, strerror(errno));
        return 1;
    }
    say("v5uplink: rendered %s and %s from %s", g_wan_env, g_login_env, g_doc);
    return 0;
}

/* ---- supervise -------------------------------------------------------- */

static volatile sig_atomic_t g_stop;

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

struct loop_state {
    int had_login;                  /* the last look found a login to keep alive */
    int started;                    /* the boot run's cadence was continued */
    int force;                      /* a run is owed: the document changed since the last */
    long long last_run_ms;
    long long next_run_ms;
    int last_wait_s;                /* the wait that led to the last run */
    struct link_facts last;         /* the link at the last look */
    struct doc_src ds;              /* the document, re-read when a file changed */
    unsigned long long stamp;
    int have_ds;
};

/* Whether the document was written after the last run said its word. The
 * timestamps are the files' own: the control plane writes the document first
 * and the runner writes the state after every run, so after a boot run the
 * state is the newer one and nothing is owed.
 *
 * The two stamps must be one clock's. The box has no clock of its own: at a
 * boot before the time is set the clock stands seconds after the epoch, the
 * boot run stamps the state there, and the document on /data keeps the date
 * it was written on - decades "later", which read as a change and logged in a
 * second time at every boot (alpha.43.dev.8, 2026-12-05). A document stamped
 * later than the clock has ever been was written under another clock, before
 * this one began: not since the last run. */
static int doc_newer_than_state(void)
{
    struct stat dd, sd;
    time_t now = time(NULL);

    if (stat(g_doc, &dd) != 0) {
        return 0;
    }
    if (stat(g_paths.state, &sd) != 0) {
        return 1;
    }
    if (dd.st_mtim.tv_sec > now) {
        return 0;
    }
    if (dd.st_mtim.tv_sec != sd.st_mtim.tv_sec) {
        return dd.st_mtim.tv_sec > sd.st_mtim.tv_sec;
    }
    return dd.st_mtim.tv_nsec > sd.st_mtim.tv_nsec;
}

/* One look a second. Four rules keep the link quiet and honest:
 *  - the cadence continues the boot run instead of repeating it, so a service
 *    start one second after S36wan does not log in twice;
 *  - a session plan (ttl_s) replaces the cadence with half its lifetime, so
 *    renewal happens before the session dies, not after;
 *  - a link that came back, or changed its address, is logged in at once, but
 *    never twice inside 15 s;
 *  - after a failed run the next try waits twice the last wait, never more
 *    than the cadence.
 * A link with no login gets one run when its login goes - the withdrawal -
 * and then silence: a round that only reported the absence of a configuration
 * every interval would fill the audit log with nothing. */
static void supervise_tick(struct loop_state *ls)
{
    struct link_facts now;
    struct state_view sv;
    struct run_result res;
    unsigned long long stamp = doc_stamp();
    const struct uplink_link *l = NULL;
    const char *event = NULL;
    long long now_ms, since_run;
    int login_on, interval = UPLINK_INTERVAL_DEF, wait_s;

    if (!ls->have_ds || stamp != ls->stamp) {
        (void)doc_load(&ls->ds, 1);
        ls->stamp = stamp;
        ls->have_ds = 1;
    }
    if (ls->ds.kind == DOC_FILE || ls->ds.kind == DOC_ADOPTED) {
        l = uplink_doc_get(&ls->ds.doc, g_link);
    }
    if (l != NULL) {
        interval = l->login.interval_s;
    }
    /* A refused document is a login that cannot run: it stays on the cadence,
     * so its failure is recorded and its plan withdrawn, not ignored. */
    login_on = ls->ds.kind == DOC_REFUSED ||
               (l != NULL && l->enable && l->login.mode != UPLINK_LOGIN_NONE);
    if (!ls->started) {
        /* What the last run left, read once: a state that is not "absent" is
         * a login that ran, so a document that has none now is withdrawn by
         * the first look - at a start as much as on a tick. */
        state_read(&sv);
        ls->had_login = sv.have && sv.state[0] != '\0' && strcmp(sv.state, "absent") != 0;
    }
    if (!login_on) {
        if (ls->had_login) {
            (void)run_link("timer", &res);
            ls->had_login = 0;
            say("v5uplink: the link has no login any more; its plan is withdrawn");
        }
        return;
    }
    ls->had_login = 1;
    if (!ls->started) {
        /* The cadence continues the boot run instead of repeating it, so a
         * service start one second after S36wan does not log in twice. The
         * first look only takes its baseline: there is nothing to compare. */
        ls->started = 1;
        link_facts(&ls->last);
        ls->last_wait_s = UPLINK_RUN_MIN_S;
        now_ms = (long long)lg_mono_ms();
        ls->last_run_ms = sv.age_s >= 0 ? now_ms - (long long)sv.age_s * 1000
                                        : now_ms - (long long)UPLINK_RUN_MIN_S * 1000;
        ls->next_run_ms = sv.age_s >= 0 && sv.age_s < (long)interval
                              ? now_ms + ((long long)interval - (long long)sv.age_s) * 1000
                              : now_ms;
        /* The control plane writes the document and restarts this service: the
         * run that proves the change is the first one after it, whatever the
         * cadence and the minimum spacing say - the last run was another
         * document's. */
        if (doc_newer_than_state()) {
            ls->force = 1;
            ls->next_run_ms = now_ms;
        }
    } else {
        link_facts(&now);
        if (ls->last.carrier == 0 && now.carrier == 1) {
            event = "link-up";
        } else if (facts_changed(&ls->last, &now)) {
            event = "address-change";
        }
        ls->last = now;
    }
    now_ms = (long long)lg_mono_ms();
    if (event == NULL && now_ms >= ls->next_run_ms) {
        event = "timer";
    }
    if (event == NULL) {
        return;
    }
    since_run = now_ms - ls->last_run_ms;
    if (since_run < (long long)UPLINK_RUN_MIN_S * 1000 && !ls->force) {
        return;                     /* one run on a link in any 15 s */
    }
    ls->force = 0;
    (void)run_link(event, &res);
    ls->last_run_ms = now_ms;
    if (strcmp(res.state, "ok") == 0) {
        wait_s = uplink_next_wake(interval, res.ttl_s);
    } else {
        wait_s = ls->last_wait_s * 2;
        if (wait_s > interval) {
            wait_s = interval;
        }
        if (wait_s < UPLINK_RUN_MIN_S) {
            wait_s = UPLINK_RUN_MIN_S;
        }
    }
    ls->last_wait_s = wait_s;
    ls->next_run_ms = now_ms + (long long)wait_s * 1000;
    state_note_next(wait_s);
}

static int cmd_supervise(void)
{
    struct loop_state ls;
    struct state_view boot;
    char fact[32];

    memset(&ls, 0, sizeof(ls));
    (void)signal(SIGTERM, on_term);
    (void)signal(SIGINT, on_term);
    /* Publish what the boot run recorded before waiting for the first round.
     * The boot script's login happens in rcS, before v5state exists, so its
     * verdict lands on disk but never on the bus - and the health plane reads
     * uplink.login as unknown until the first renewal. Measured on
     * alpha.27.dev.10: overall unknown for the 300 s before that round.
     * Measured 2026-11-19: when this second push also missed the not-yet-bound
     * socket, the row read unknown for 420 s (one renewal plus its cadence and
     * dwell). Wait for the socket - the verdict is the one thing this process
     * may not lose, and 15 s covers v5super starting v5state beside us. */
    state_read(&boot);
    if (boot.have && boot.state[0] != '\0') {
        snprintf(fact, sizeof(fact), "uplink.%s.state", g_link);
        if (lg_state_push_when_ready(g_state_sock, fact, fact_word(boot.state), 500, 15000) != 0) {
            say("v5uplink: the boot verdict never reached %s; the next round carries it",
                g_state_sock);
        }
    }
    say("v5uplink: supervising link %s (one look a second; a session plan renews at half its ttl)",
        g_link);
    while (!g_stop) {
        supervise_tick(&ls);
        if (g_stop) {
            break;
        }
        (void)poll(NULL, 0, 1000);
    }
    return 0;
}

/* ---- the control plane's verbs (ADR-0055; the link design, sections 7-8) --
 *
 * The engine runs the document's owner for what only the owner knows: what
 * packages are installed and what each declares (`plugins`), and how an open
 * trial is kept or put back (`confirm`, `undo-pending`). The undo is one piece
 * of file work, here, used twice - by the boot path, before S36wan reads its
 * two files, and by the engine's undo job - so a trial ends the same way
 * whether its window closed, the operator undid it, or the power went out.
 */

/* What the page may learn of one package: its verdict, and for a valid one
 * the fields its manifest declares - ids, names, versions and a list of typed,
 * labelled fields, and nothing else. The listing holds sixteen packages and
 * says `more` when the directory has further ones: nothing is dropped in
 * silence. */
#define UPLINK_LISTING_MAX 16

struct plugin_listing {
    char id[256];
    char text[PLUGIN_MANIFEST_BYTES + 1024];   /* a manifest's fields, and its head */
};

static struct plugin_listing g_listing[UPLINK_LISTING_MAX];

static int listing_one(const char *dir, const char *id, struct plugin_listing *item)
{
    static char text[PLUGIN_MANIFEST_BYTES + 1];
    struct plugin_manifest m;
    struct jdoc *doc = NULL;
    struct jval *fields = NULL;
    struct jbuf b;
    char path[PATH_MAX], err[UPLINK_ERRLEN], jerr[80];
    size_t len = 0;
    int n, rc = -1;

    snprintf(item->id, sizeof(item->id), "%s", id);
    jb_init(&b);
    jb_obj(&b);
    jb_kv_str(&b, "id", id);
    if (plugin_package_check(dir, id, g_link_names, UPLINK_NLINKS, UPLINK_CAPS_SERVED, &m,
                             err, sizeof(err)) != 0) {
        /* The verdict is the runner's own check on the package as it stands:
         * nothing here is a second validator. A refused package shows its
         * reason, and never a field. */
        jb_kv_str(&b, "name", id);
        jb_kv_str(&b, "version", "-");
        jb_kv_bool(&b, "ok", 0);
        jb_kv_str(&b, "reason", err);
    } else {
        /* The fields as the manifest wrote them - a label in every language it
         * carries, bounds, a default: the page renders them and derives none. */
        n = snprintf(path, sizeof(path), "%.*s/plugin.json", (int)sizeof(path) - 16, dir);
        if (n > 0 && (size_t)n < sizeof(path) &&
            lg_read_file(path, text, sizeof(text) - 1, &len) == 0) {
            text[len] = '\0';
            doc = jparse(text, len, jerr, sizeof(jerr));
            fields = doc != NULL ? jobj_get(jroot(doc), "fields") : NULL;
        }
        jb_kv_str(&b, "name", m.name);
        jb_kv_str(&b, "version", m.version);
        jb_kv_bool(&b, "ok", 1);
        jb_key(&b, "fields");
        if (fields != NULL && jis_arr(fields)) {
            (void)jb_val(&b, fields);
        } else {
            (void)jb_arr(&b);
            (void)jb_arr_end(&b);
        }
    }
    (void)jb_obj_end(&b);
    if (!b.err && strlen(jb_cstr(&b)) < sizeof(item->text)) {
        snprintf(item->text, sizeof(item->text), "%s", jb_cstr(&b));
        rc = 0;
    }
    jb_free(&b);
    if (doc != NULL) {
        jdoc_free(doc);
    }
    return rc;
}

/* v5uplink plugins: every directory under --plugins-dir, by id. A file there
 * is not a package - the old path's program is one, until that path goes - and
 * a directory that is not there yet has none: an empty listing, which is what
 * the page shows, not a fault on every refresh of a box with no package. */
static int cmd_plugins(void)
{
    struct dirent *ent;
    DIR *d = opendir(g_dir);
    size_t n = 0, i, j;
    int more = 0;

    if (d == NULL) {
        if (errno == ENOENT || errno == ENOTDIR) {
            printf("{\"schema\":\"v5.uplink.plugins.v1\",\"plugins\":[],\"more\":false}\n");
            return 0;
        }
        fprintf(stderr, "v5uplink: %s: %s\n", g_dir, strerror(errno));
        return 1;
    }
    while ((ent = readdir(d)) != NULL) {
        char dir[PATH_MAX];
        struct stat st;

        if (ent->d_name[0] == '.') {
            continue;
        }
        if (snprintf(dir, sizeof(dir), "%s/%s", g_dir, ent->d_name) >= (int)sizeof(dir) ||
            lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }
        if (n >= UPLINK_LISTING_MAX) {
            more = 1;
        } else if (listing_one(dir, ent->d_name, &g_listing[n]) == 0) {
            n++;
        }
    }
    closedir(d);
    for (i = 1; i < n; i++) {           /* by id, so a page's list does not jump */
        for (j = i; j > 0 && strcmp(g_listing[j - 1].id, g_listing[j].id) > 0; j--) {
            struct plugin_listing t = g_listing[j - 1];

            g_listing[j - 1] = g_listing[j];
            g_listing[j] = t;
        }
    }
    printf("{\"schema\":\"v5.uplink.plugins.v1\",\"plugins\":[");
    for (i = 0; i < n; i++) {
        printf("%s%s", i > 0 ? "," : "", g_listing[i].text);
    }
    printf("],\"more\":%s}\n", more ? "true" : "false");
    return 0;
}

/* v5uplink canon: the document at --doc as its owner writes it - every default
 * said, one order - or the rule it breaks. The control plane stores what this
 * prints, so two documents that say the same network are the same bytes, and
 * "unchanged" is a comparison, never a guess. */
static int cmd_canon(void)
{
    struct doc_src ds;
    char json[UPLINK_DOC_MAX];

    if (doc_load(&ds, 0) != DOC_FILE) {
        fprintf(stderr, "v5uplink: %s\n",
                ds.kind == DOC_REFUSED ? ds.err : "no link document at the path given");
        return 1;
    }
    if (uplink_doc_json(&ds.doc, json, sizeof(json)) != 0) {
        say("v5uplink: the document does not fit what a document may hold");
        return 1;
    }
    printf("%s\n", json);
    return 0;
}

/* v5uplink default: the image's own document, as its owner writes it - what
 * DELETE installs, and the defaults the page shows. Nothing is written. */
static int cmd_default(void)
{
    struct uplink_doc doc;
    char json[UPLINK_DOC_MAX];

    uplink_doc_default(&doc);
    if (uplink_doc_json(&doc, json, sizeof(json)) != 0) {
        say("v5uplink: the image default does not fit what a document may hold");
        return 1;
    }
    printf("%s\n", json);
    return 0;
}

/* The link's own secrets: <secrets>/uplink/<link>/<plugin>/<key>. */
static void link_secrets(char *out, size_t outsz)
{
    snprintf(out, outsz, "%s/uplink/%s", g_secrets, g_link);
}

/* Every <key>.prev under the link's secrets - the copies a trial kept of what
 * it overwrote. Put back over their files, or let go: nothing else here is
 * touched. */
static void secrets_prev(const char *restore)
{
    char link_dir[PATH_MAX];
    struct dirent *plug, *key;
    DIR *plugins, *keys;

    link_secrets(link_dir, sizeof(link_dir));
    plugins = opendir(link_dir);
    if (plugins == NULL) {
        return;
    }
    while ((plug = readdir(plugins)) != NULL) {
        char pdir[PATH_MAX];

        if (plug->d_name[0] == '.' ||
            snprintf(pdir, sizeof(pdir), "%s/%s", link_dir, plug->d_name) >= (int)sizeof(pdir)) {
            continue;
        }
        keys = opendir(pdir);
        if (keys == NULL) {
            continue;
        }
        while ((key = readdir(keys)) != NULL) {
            size_t n = strlen(key->d_name);
            char prev[PATH_MAX], file[PATH_MAX], why[96];

            if (n < 6 || strcmp(key->d_name + n - 5, ".prev") != 0 ||
                snprintf(prev, sizeof(prev), "%s/%s", pdir, key->d_name) >= (int)sizeof(prev)) {
                continue;
            }
            snprintf(file, sizeof(file), "%.*s", (int)(strlen(prev) - 5), prev);
            why[0] = '\0';
            if (restore != NULL) {
                if (rename(prev, file) != 0) {
                    snprintf(why, sizeof(why), ": %s", strerror(errno));
                }
                say("v5uplink: %s is back%s", file, why);
            } else {
                (void)unlink(prev);
            }
        }
        closedir(keys);
    }
    closedir(plugins);
}

/* v5uplink confirm: keep the trial that is open. The engine owns the window,
 * so it is asked first, on its socket; when nothing answers - no engine, or
 * one that takes the line and stays silent past --wait-ms - the verb does the
 * same file work itself. The record is renamed .pending.confirmed - the
 * engine's poll records it and removes the file - and every .prev goes. */
static int trial_keep(void)
{
    char pending[300], confirmed[300], prev[300];

    snprintf(pending, sizeof(pending), "%s.pending", g_doc);
    snprintf(confirmed, sizeof(confirmed), "%s.pending.confirmed", g_doc);
    snprintf(prev, sizeof(prev), "%s.prev", g_doc);
    if (rename(pending, confirmed) != 0) {
        say("v5uplink: the trial cannot be kept: %s", strerror(errno));
        return 1;
    }
    (void)unlink(prev);
    secrets_prev(NULL);
    say("v5uplink: the trial is kept; the previous document and the secrets' .prev are gone");
    return 0;
}

static int cmd_confirm(void)
{
    char pending[300], reply[64];
    struct stat st;

    snprintf(pending, sizeof(pending), "%s.pending", g_doc);
    if (lstat(pending, &st) != 0) {
        say("v5uplink: no trial is open at %s", g_doc);
        return 1;
    }
    if (lg_request(g_web_sock, "CONFIRM uplink", reply, sizeof(reply), g_wait_ms) == 0) {
        say("v5uplink: the engine keeps the trial: %.32s", reply);
        return strncmp(reply, "OK", 2) == 0 ? 0 : 1;
    }
    return trial_keep();
}

/* A path a pending record may name: a secret of this link's tree -
 * uplink/<link>/<plugin>/<key>, and no way out of it. The record is the
 * engine's own, root's and 0600; it is read all the same, never obeyed. */
static int secret_path_ok(const char *rel)
{
    static const char prefix[] = "uplink/" UPLINK_LINK "/";
    size_t n = strlen(rel), i, slashes = 0;

    if (n < sizeof(prefix) + 1 || n > 160 || strncmp(rel, prefix, sizeof(prefix) - 1) != 0 ||
        rel[n - 1] == '/') {
        return 0;
    }
    for (i = sizeof(prefix) - 1; i < n; i++) {
        char c = rel[i];

        if (c == '/') {
            if (rel[i - 1] == '/') {
                return 0;
            }
            slashes++;
        } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                     c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    if (strstr(rel, "/../") != NULL || strcmp(rel + n - 3, "/..") == 0) {
        return 0;
    }
    return slashes == 1;             /* <plugin>/<key>, and nothing deeper */
}

/* The record with one more key before its closing brace, written the way the
 * state file is: a new file renamed over the old. 0, or -1 and the record is
 * left as it is - a record that cannot carry the key is still the engine's to
 * read, and never this program's to rewrite from nothing. */
static int record_add_flag(const char *path, const char *key)
{
    static char raw[4096];
    char tmp[320];
    size_t len = 0;
    char *end;

    if (lg_read_file(path, raw, sizeof(raw) - 48, &len) != 0) {
        return -1;
    }
    raw[len] = '\0';
    end = strchr(raw, '\n');
    if (end != NULL) {
        *end = '\0';
    }
    end = raw + strlen(raw);
    if (end == raw || end[-1] != '}') {
        return -1;
    }
    (void)snprintf(end - 1, sizeof(raw) - (size_t)(end - 1 - raw), ",\"%s\":true}\n", key);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (lg_atomic_write_path(tmp, raw, strlen(raw)) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}

/* v5uplink undo-pending: put an open trial back, on the disk, before anything
 * reads what it rendered. The previous document returns from .prev, each
 * secret the trial overwrote returns from its .prev, each secret the trial
 * first made is unlinked, and the two files the boot chain reads are rendered
 * again. With no .prev beside the record nothing is deleted and what is in
 * place is rendered: the previous document is lost, or something else already
 * put it back - and the record says so, for the row the engine writes. The
 * record becomes .pending.undone, for the engine to record.
 * File work only: no network, no plan, and nothing here waits. */
static int cmd_undo_pending(void)
{
    char pending[300], undone[300], prev[300], jerr[80];
    static char record[4096];
    struct jdoc *doc = NULL;
    struct jval *added;
    struct stat st;
    size_t len = 0;
    int no_previous = 0;

    snprintf(pending, sizeof(pending), "%s.pending", g_doc);
    snprintf(undone, sizeof(undone), "%s.pending.undone", g_doc);
    snprintf(prev, sizeof(prev), "%s.prev", g_doc);
    if (lstat(pending, &st) != 0) {
        return 0;                      /* no trial is open: nothing to do, no word */
    }
    if (rename(prev, g_doc) != 0) {
        if (errno != ENOENT) {
            say("v5uplink: the trial cannot be undone: %s: %s", prev, strerror(errno));
            return 1;
        }
        no_previous = 1;
        if (record_add_flag(pending, "no_previous") != 0) {
            say("v5uplink: the record could not say that no previous document was beside it");
        }
    }
    if (!no_previous) {
        secrets_prev("back");
        if (lg_read_file(pending, record, sizeof(record) - 1, &len) == 0) {
            record[len] = '\0';
            doc = jparse(record, len, jerr, sizeof(jerr));
        }
        added = doc != NULL ? jobj_arr(jroot(doc), "secrets_added") : NULL;
        for (size_t i = 0; added != NULL && i < jarr_len(added); i++) {
            const char *s = NULL;
            char path[PATH_MAX];

            if (jstr(jarr_at(added, i), &s) == 0 && secret_path_ok(s) &&
                snprintf(path, sizeof(path), "%s/%s", g_secrets, s) < (int)sizeof(path)) {
                (void)unlink(path);
            }
        }
        if (doc != NULL) {
            jdoc_free(doc);
        }
    }
    if (cmd_render() != 0) {
        say("v5uplink: the trial is undone on the disk, but the two files were not rendered");
        return 1;
    }
    (void)rename(pending, undone);
    say("v5uplink: the trial is undone%s",
        no_previous ? ": no previous document was beside the record, so nothing was deleted"
                    : ", and the two files are rendered from the previous document");
    return 0;
}

/* ---- CLI -------------------------------------------------------------- */

static void usage(const char *argv0)
{
    printf("usage: %s <command> [options]\n"
           "  run          run the link's login once and publish what it said\n"
           "  supervise    keep the login alive: look once a second, run on the\n"
           "               document's cadence (a session plan at half its ttl)\n"
           "  status       print the link, its document and the last run\n"
           "  check        exit 0 when the document at --doc is one the box takes\n"
           "               (a plugin's settings against its manifest, and the\n"
           "               passwords sent on stdin and lying in their files)\n"
           "  render       render wan.env and uplink.env from the document; with no\n"
           "               document, adopt the older files and write it first\n"
           "  plugins      print the installed packages: each with its verdict, and a\n"
           "               valid one with the fields its manifest declares\n"
           "  default      print the image's own link document; nothing is written\n"
           "  canon        print the document at --doc as its owner writes it\n"
           "  confirm      keep the trial that is open: ask the engine, and do its\n"
           "               file work by hand when no engine answers\n"
           "  undo-pending put an open trial back on the disk: the boot path's step\n"
           "  version      print the version and exit\n"
           "options:\n"
           "  --doc PATH            the link document (default /data/v5/etc/uplink.json);\n"
           "                        wan.env, uplink.env and uplink.conf live beside it\n"
           "  --etc-dir DIR         where those files live (default: the document's)\n"
           "  --plugins-dir DIR     where the packages live (default /data/v5/plugins)\n"
           "  --secrets-dir DIR     a plugin's secret files and state (default\n"
           "                        /data/v5/secrets: uplink/<link>/<plugin>/)\n"
           "  --run-dir DIR         the link's runtime files (default /run/v5/uplink.d)\n"
           "  --state-socket PATH   v5state socket (default /run/v5/state.sock)\n"
           "  --web-socket PATH     the engine's socket, for confirm (default\n"
           "                        /run/v5/webd.sock)\n"
           "  --log PATH            audit log (default /data/v5/logs/uplink.log)\n"
           "  --link NAME           the link (default wan, the one this image ships)\n"
           "  --event NAME          boot|timer|link-up|address-change|manual (default manual)\n"
           "  --device NAME         the link's interface (default eth1)\n"
           "  --bearer-device NAME  the bearer's netdev, for the overlap guard (default wwan0)\n"
           "  --bearer CIDR         the bearer's subnet to stay off ('' = none)\n"
           "  --lan CIDR            the LAN to stay off (default 192.168.9.0/24)\n"
           "  --net-model PATH      v5netd's network model, the broker's destination rule\n"
           "                        (default /etc/v5/net/net.json)\n"
           "  --ca-file PATH        the trust store a plugin's https is verified against\n"
           "                        (default /etc/ssl/certs/ca-certificates.crt)\n"
           "  --sysfs ROOT          where /sys is, for the link's carrier (default /sys)\n"
           "  --host PATH           the plugin host (default /usr/sbin/v5plugin)\n"
           "  --plug-uid N          the plugin's account, with --plug-gid (default: v5plug)\n"
           "  --timeout-ms N        a login's deadline (default 15000)\n"
           "  --quiet               no progress lines on stderr\n"
           "  --secrets-stdin       check: the password fields of the settings are a\n"
           "                        JSON object on stdin, which never enters the document\n"
           "  --wait-ms N           confirm: how long the engine has to answer (default\n"
           "                        2000; past it the verb does the file work itself)\n"
           "A login is a package under --plugins-dir, named by login.plugin in the\n"
           "document and run confined in --host. Anything else is refused and the plan goes.\n",
           argv0);
}

static void etc_from_doc(void)
{
    const char *slash = strrchr(g_doc, '/');

    if (slash != NULL && slash != g_doc) {
        snprintf(g_etc, sizeof(g_etc), "%.*s", (int)(slash - g_doc), g_doc);
    } else {
        snprintf(g_etc, sizeof(g_etc), ".");
    }
}

int main(int argc, char **argv)
{
    const char *command = NULL;
    int etc_given = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' && command == NULL) {
            command = a;
        } else if (strcmp(a, "--doc") == 0 && i + 1 < argc) {
            snprintf(g_doc, sizeof(g_doc), "%s", argv[++i]);
        } else if (strcmp(a, "--etc-dir") == 0 && i + 1 < argc) {
            snprintf(g_etc, sizeof(g_etc), "%s", argv[++i]);
            etc_given = 1;
        } else if (strcmp(a, "--plugins-dir") == 0 && i + 1 < argc) {
            snprintf(g_dir, sizeof(g_dir), "%s", argv[++i]);
        } else if (strcmp(a, "--secrets-dir") == 0 && i + 1 < argc) {
            snprintf(g_secrets, sizeof(g_secrets), "%s", argv[++i]);
        } else if (strcmp(a, "--run-dir") == 0 && i + 1 < argc) {
            snprintf(g_rundir, sizeof(g_rundir), "%s", argv[++i]);
        } else if (strcmp(a, "--state-socket") == 0 && i + 1 < argc) {
            snprintf(g_state_sock, sizeof(g_state_sock), "%s", argv[++i]);
        } else if (strcmp(a, "--web-socket") == 0 && i + 1 < argc) {
            snprintf(g_web_sock, sizeof(g_web_sock), "%s", argv[++i]);
        } else if (strcmp(a, "--log") == 0 && i + 1 < argc) {
            snprintf(g_log, sizeof(g_log), "%s", argv[++i]);
        } else if (strcmp(a, "--link") == 0 && i + 1 < argc) {
            g_link = argv[++i];
        } else if (strcmp(a, "--event") == 0 && i + 1 < argc) {
            g_event = argv[++i];
        } else if (strcmp(a, "--device") == 0 && i + 1 < argc) {
            snprintf(g_device, sizeof(g_device), "%s", argv[++i]);
        } else if (strcmp(a, "--bearer-device") == 0 && i + 1 < argc) {
            snprintf(g_bearer_dev, sizeof(g_bearer_dev), "%s", argv[++i]);
        } else if (strcmp(a, "--bearer") == 0 && i + 1 < argc) {
            snprintf(g_bearer, sizeof(g_bearer), "%s", argv[++i]);
            g_bearer_cli = 1;
        } else if (strcmp(a, "--lan") == 0 && i + 1 < argc) {
            snprintf(g_lan, sizeof(g_lan), "%s", argv[++i]);
        } else if (strcmp(a, "--net-model") == 0 && i + 1 < argc) {
            snprintf(g_net_model, sizeof(g_net_model), "%s", argv[++i]);
        } else if (strcmp(a, "--ca-file") == 0 && i + 1 < argc) {
            snprintf(g_ca_file, sizeof(g_ca_file), "%s", argv[++i]);
        } else if (strcmp(a, "--sysfs") == 0 && i + 1 < argc) {
            snprintf(g_sysfs, sizeof(g_sysfs), "%s", argv[++i]);
        } else if (strcmp(a, "--host") == 0 && i + 1 < argc) {
            snprintf(g_host, sizeof(g_host), "%s", argv[++i]);
        } else if (strcmp(a, "--plug-uid") == 0 && i + 1 < argc) {
            g_plug_uid = strtol(argv[++i], NULL, 10);
        } else if (strcmp(a, "--plug-gid") == 0 && i + 1 < argc) {
            g_plug_gid = strtol(argv[++i], NULL, 10);
        } else if (strcmp(a, "--timeout-ms") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            g_timeout_ms = (v >= 100 && v <= 60000) ? (int)v : 15000;
        } else if (strcmp(a, "--quiet") == 0) {
            g_quiet = 1;
        } else if (strcmp(a, "--secrets-stdin") == 0) {
            g_secrets_stdin = 1;
        } else if (strcmp(a, "--wait-ms") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);

            g_wait_ms = (v >= 50 && v <= 30000) ? (int)v : 2000;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(a, "--version") == 0) {
            printf("v5uplink %s\n", UPLINK_VERSION);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (!etc_given) {
        etc_from_doc();
    }
    snprintf(g_wan_env, sizeof(g_wan_env), "%s/%s", g_etc, UPLINK_WAN_ENV);
    snprintf(g_login_env, sizeof(g_login_env), "%s/%s", g_etc, UPLINK_LOGIN_ENV);
    snprintf(g_old_conf, sizeof(g_old_conf), "%s/%s", g_etc, UPLINK_OLD_CONF);
    link_paths(&g_paths, UPLINK_LINK);
    if (command == NULL) {
        usage(argv[0]);
        return 2;
    }
    if (strcmp(g_link, UPLINK_LINK) != 0) {
        fprintf(stderr, "v5uplink: no link named \"%s\"; this image ships %s\n", g_link,
                UPLINK_LINK);
        return 2;
    }
    if (strcmp(g_event, "boot") != 0 && strcmp(g_event, "timer") != 0 &&
        strcmp(g_event, "link-up") != 0 && strcmp(g_event, "address-change") != 0 &&
        strcmp(g_event, "manual") != 0) {
        fprintf(stderr, "v5uplink: unknown event \"%s\"\n", g_event);
        return 2;
    }
    if (g_bearer[0] == '\0' && g_bearer_dev[0] != '\0') {
        derive_bearer(g_bearer, sizeof(g_bearer));
    }
    if (strcmp(command, "run") == 0) {
        (void)lg_mkdir_p(g_rundir, 0755);
        return run_link(g_event, &(struct run_result){0});
    }
    if (strcmp(command, "supervise") == 0) {
        (void)lg_mkdir_p(g_rundir, 0755);
        return cmd_supervise();
    }
    if (strcmp(command, "status") == 0) {
        return cmd_status();
    }
    if (strcmp(command, "check") == 0) {
        return cmd_check();
    }
    if (strcmp(command, "render") == 0) {
        return cmd_render();
    }
    if (strcmp(command, "plugins") == 0) {
        return cmd_plugins();
    }
    if (strcmp(command, "default") == 0) {
        return cmd_default();
    }
    if (strcmp(command, "canon") == 0) {
        return cmd_canon();
    }
    if (strcmp(command, "confirm") == 0) {
        return cmd_confirm();
    }
    if (strcmp(command, "undo-pending") == 0) {
        return cmd_undo_pending();
    }
    if (strcmp(command, "version") == 0) {
        printf("v5uplink %s\n", UPLINK_VERSION);
        return 0;
    }
    usage(argv[0]);
    return 2;
}
