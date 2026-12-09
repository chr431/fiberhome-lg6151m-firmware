/* A plugin host that reports what it can and cannot do from inside the sandbox.
 *
 * The confinement suite (run_plugin_sandbox_tests.sh) starts it the way the
 * runner starts the real host - namespaces, tmpfs root, the account, the
 * limits, the first filter - and reads its report in the run's note. Each
 * probe is named by the start record's config.probe; with config.strict the
 * host first adds the strict filter, as the real host does before it reads a
 * byte of the plugin. A probe that is stopped mid-way (a call outside the
 * filter kills the process) never reports: the run ends by the signal, and
 * that is the finding.
 */
#define _GNU_SOURCE
#include "pluginproto.h"
#include "pluginseccomp.h"
#include "netjson.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static char g_report[1024];

static void add(const char *fmt, ...)
{
    va_list ap;
    size_t have = strlen(g_report);

    va_start(ap, fmt);
    (void)vsnprintf(g_report + have, sizeof(g_report) - have, fmt, ap);
    va_end(ap);
}

static void report_plan(void)
{
    struct jbuf b;

    jb_init(&b);
    jb_obj(&b);
    jb_kv_str(&b, "op", "plan");
    jb_key(&b, "plan");
    jb_obj(&b);
    jb_kv_str(&b, "schema", "v5.uplink.plan.v1");
    jb_kv_int(&b, "ttl_s", 180);
    jb_kv_str(&b, "note", g_report);
    jb_obj_end(&b);
    jb_obj_end(&b);
    if (!b.err) {
        (void)plugin_send(PLUGIN_CHAN_FD, jb_cstr(&b), strlen(jb_cstr(&b)));
    }
    jb_free(&b);
}

static void probe(const char *name)
{
    if (strcmp(name, "id") == 0) {
        struct utsname u;

        memset(&u, 0, sizeof(u));
        int nenv = 0;

        (void)uname(&u);
        for (char **e = environ; e != NULL && *e != NULL; e++) {
            nenv++;
        }
        add("uid=%u euid=%u gid=%u pid=%d host=%s env=%d", (unsigned)getuid(),
            (unsigned)geteuid(), (unsigned)getgid(), (int)getpid(), u.nodename, nenv);
    } else if (strcmp(name, "root") == 0) {
        DIR *d = opendir("/");
        struct dirent *ent;
        int n = 0;
        int fd;

        add("root=");
        if (d != NULL) {
            while ((ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '.') {
                    continue;
                }
                add("%s%s", n++ > 0 ? "," : "", ent->d_name);
            }
            (void)closedir(d);
        }
        fd = open("/etc/passwd", O_RDONLY);
        add(" etc=%s", fd < 0 ? strerror(errno) : "OPEN");
        if (fd >= 0) {
            (void)close(fd);
        }
    } else if (strcmp(name, "write") == 0) {
        int fd = open("/x", O_WRONLY | O_CREAT | O_EXCL, 0600);

        add("write=%s", fd < 0 ? strerror(errno) : "ok");
        if (fd >= 0) {
            (void)close(fd);
        }
    } else if (strcmp(name, "read") == 0) {
        char text[64];
        int fd = open("/main.lua", O_RDONLY);
        ssize_t n;

        if (fd < 0) {
            add("read=%s", strerror(errno));
        } else {
            memset(text, 0, sizeof(text));
            n = read(fd, text, sizeof(text) - 1);
            (void)close(fd);
            add("read=%s", n > 0 ? text : "empty");
        }
    } else if (strcmp(name, "stdio") == 0) {
        /* The same text, read the way a C library reads a script: stdio - a
         * line, then a block. musl asks fcntl for two things of a file it
         * opens, its flags and the close-on-exec mark, and both must pass a
         * filter. */
        FILE *f = fopen("/main.lua", "r");
        char line[64];
        static char rest[4096];
        size_t n = 0;

        if (f == NULL) {
            add("stdio=%s", strerror(errno));
        } else {
            int fl = fcntl(fileno(f), F_GETFL);
            int fd = fcntl(fileno(f), F_SETFD, FD_CLOEXEC);

            memset(line, 0, sizeof(line));
            if (fgets(line, (int)sizeof(line), f) == NULL) {
                line[0] = '\0';
            }
            n = fread(rest, 1, sizeof(rest) - 1, f);
            rest[n] = '\0';
            (void)fclose(f);
            add("stdio=%s fcntl=%s,%d", line, fl >= 0 ? "ok" : "stopped", fd);
            add(" rest=%.16s", n > 0 ? rest : "empty");
        }
    } else if (strcmp(name, "fcntl") == 0) {
        add("fcntl=%d", fcntl(1, F_DUPFD, 10));
    } else if (strcmp(name, "getfd") == 0) {
        /* The one ask glibc never makes: musl's fstat is a fstatat on an
         * empty path, and when that answers EBADF it asks whether the
         * descriptor is bad at all. */
        add("getfd=%d", fcntl(1, F_GETFD));
    } else if (strcmp(name, "prctl") == 0) {
        add("prctl=%d", prctl(PR_SET_NAME, "probe"));
    } else if (strcmp(name, "limits") == 0) {
        struct rlimit f, a, c, n;

        (void)getrlimit(RLIMIT_FSIZE, &f);
        (void)getrlimit(RLIMIT_AS, &a);
        (void)getrlimit(RLIMIT_CPU, &c);
        (void)getrlimit(RLIMIT_NOFILE, &n);
        add("fsize=%llu as=%llu cpu=%llu nofile=%llu", (unsigned long long)f.rlim_cur,
            (unsigned long long)a.rlim_cur, (unsigned long long)c.rlim_cur,
            (unsigned long long)n.rlim_cur);
    } else if (strcmp(name, "fds") == 0) {
        struct stat st;

        add("fds=");
        for (int i = 0, n = 0; i < 16; i++) {
            if (fstat(i, &st) == 0) {
                add("%s%d", n++ > 0 ? "," : "", i);
            }
        }
    } else if (strcmp(name, "socket") == 0) {
        int s = socket(AF_INET, SOCK_STREAM, 0);

        add("socket=%s", s < 0 ? strerror(errno) : "OPEN");
    } else if (strcmp(name, "fork") == 0) {
        pid_t p = fork();

        add("fork=%d", (int)p);
        if (p == 0) {
            _exit(0);
        }
    } else if (strcmp(name, "kill") == 0) {
        add("kill=%d", (int)kill(1, 0));
    } else if (strcmp(name, "exec") == 0) {
        execl("/bin/sh", "sh", (char *)NULL);
        add("exec=%s", strerror(errno));
    } else if (strcmp(name, "shout") == 0) {
        ssize_t w = write(1, "x", 1);

        add("shout=%zd", w);
    } else if (strcmp(name, "biglen") == 0) {
        static char big[PLUGIN_RECORD_MAX + 2];

        memset(big, ' ', sizeof(big));
        add("biglen=%s", plugin_send(PLUGIN_CHAN_FD, big, PLUGIN_RECORD_MAX + 1) == 0
                             ? "sent" : strerror(errno));
    } else if (strcmp(name, "bigsend") == 0) {
        static char big[PLUGIN_RECORD_MAX + 4096];

        /* Not through the protocol's own send, which refuses it: a host that
         * writes a too-large record straight to the channel. */
        memset(big, ' ', sizeof(big));
        add("bigsend=%zd", send(PLUGIN_CHAN_FD, big, sizeof(big), MSG_NOSIGNAL));
    } else if (strcmp(name, "hang") == 0) {
        for (;;) {
            struct timespec t = {1, 0};

            (void)nanosleep(&t, NULL);
        }
    } else if (strcmp(name, "exit") == 0) {
        return;                  /* a host that says nothing at all */
    } else {
        add("probe=%s", name);
    }
    report_plan();
}

int main(void)
{
    static char record[PLUGIN_RECORD_MAX + 1];
    char jerr[128];
    char name[32] = "";
    struct jdoc *doc;
    struct jval *root, *cfg, *v;
    int strict = 0;
    ssize_t n;

    n = plugin_recv(PLUGIN_CHAN_FD, record, 5000);
    if (n <= 0 || plugin_start_check(record, (size_t)n, jerr, sizeof(jerr)) != 0) {
        return 110;
    }
    doc = jparse(record, (size_t)n, jerr, sizeof(jerr));
    if (doc == NULL) {
        return 111;
    }
    root = jroot(doc);
    cfg = jobj_get(root, "config");
    if (jis_obj(cfg)) {
        v = jobj_get(cfg, "probe");
        if (jis_str(v)) {
            const char *s = "";

            (void)jstr(v, &s);
            snprintf(name, sizeof(name), "%s", s);
        }
        strict = jobj_bool(cfg, "strict", 0);
    }
    jdoc_free(doc);
    if (strict && plugin_seccomp_host(PLUGIN_CHAN_FD) != 0) {
        return 112;
    }
    probe(name);
    return 0;
}
