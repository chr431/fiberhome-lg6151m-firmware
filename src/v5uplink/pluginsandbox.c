#define _GNU_SOURCE
#include "pluginsandbox.h"
#include "pluginproto.h"
#include "pluginseccomp.h"
#include "netjson.h"
#include "lg_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PLUGIN_AS_BYTES (32L * 1024 * 1024)
#define PLUGIN_CPU_SECONDS 10
#define PLUGIN_NOFILE 64
#define PLUGIN_TMPFS "size=1024k,mode=755"
#define PLUGIN_HOSTNAME "v5plug"
#define SANDBOX_EXIT_SETUP 111

static int refuse(char *err, size_t errsz, const char *fmt, ...)
{
    va_list ap;

    if (errsz > 0) {
        va_start(ap, fmt);
        (void)vsnprintf(err, errsz, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* A refusal from inside a directory's walk. The words are written before the
 * stream is closed: an entry's name is memory the stream owns, and closedir
 * frees it - on musl for good, the page going back to the kernel. The box's
 * runner died on signal 11 over a file that was not part of a package
 * (2026-12-05), where glibc had kept the page and every host suite passed. */
static int close_refuse(DIR *d, char *err, size_t errsz, const char *fmt, ...)
{
    va_list ap;

    if (errsz > 0) {
        va_start(ap, fmt);
        (void)vsnprintf(err, errsz, fmt, ap);
        va_end(ap);
    }
    (void)closedir(d);
    return -1;
}

/* A file root would let a host read: root's own, when the runner is root. */
static int owned_ok(const struct stat *st)
{
    return geteuid() != 0 || st->st_uid == 0;
}

int plugin_host_check(const char *path, char *err, size_t errsz)
{
    struct stat st;

    if (lstat(path, &st) != 0) {
        return refuse(err, errsz, "%.180s: %s", path, strerror(errno));
    }
    if (S_ISLNK(st.st_mode)) {
        return refuse(err, errsz, "%.180s is a symlink; the host is a file in place", path);
    }
    if (!S_ISREG(st.st_mode)) {
        return refuse(err, errsz, "%.180s is not a regular file", path);
    }
    if ((st.st_mode & 0111) == 0) {
        return refuse(err, errsz, "%.180s is not executable", path);
    }
    if (!owned_ok(&st)) {
        return refuse(err, errsz, "%.180s is owned by uid %u; the host must be root's", path,
                      (unsigned)st.st_uid);
    }
    return 0;
}

int plugin_package_check(const char *dir, const char *id, const char *const *links,
                         size_t nlinks, unsigned caps, struct plugin_manifest *m,
                         char *err, size_t errsz)
{
    static char text[PLUGIN_MANIFEST_BYTES + 1];
    size_t len = 0;
    struct stat st;
    DIR *d;
    struct dirent *ent;
    char path[PATH_MAX];
    int nlua = 0;
    int have_manifest = 0;
    size_t total = 0;

    if (lstat(dir, &st) != 0) {
        return refuse(err, errsz, "%.180s: %s", dir, strerror(errno));
    }
    if (S_ISLNK(st.st_mode)) {
        return refuse(err, errsz, "%.180s is a symlink; a package is a directory in place", dir);
    }
    if (!S_ISDIR(st.st_mode)) {
        return refuse(err, errsz, "%.180s is not a directory", dir);
    }
    if (!owned_ok(&st)) {
        return refuse(err, errsz, "%.180s is owned by uid %u; a package is root's", dir,
                      (unsigned)st.st_uid);
    }
    d = opendir(dir);
    if (d == NULL) {
        return refuse(err, errsz, "%.180s: %s", dir, strerror(errno));
    }
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        int manifest;
        int lua;

        /* "." and ".." are the directory's; anything else that hides behind a
         * dot is not part of a package. */
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        manifest = strcmp(ent->d_name, "plugin.json") == 0;
        lua = len > 4 && strcmp(ent->d_name + len - 4, ".lua") == 0;
        if (!manifest && !lua) {
            return close_refuse(d, err, errsz, "%.80s is not part of a package", ent->d_name);
        }
        if (snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int)sizeof(path) ||
            lstat(path, &st) != 0) {
            return close_refuse(d, err, errsz, "%.180s: %s", path, strerror(errno));
        }
        if (S_ISLNK(st.st_mode)) {
            return close_refuse(d, err, errsz, "%.180s is a symlink; a package is files in place", path);
        }
        if (!S_ISREG(st.st_mode)) {
            return close_refuse(d, err, errsz, "%.180s is not a regular file", path);
        }
        if (!owned_ok(&st)) {
            return close_refuse(d, err, errsz, "%.180s is owned by uid %u; a package is root's", path,
                          (unsigned)st.st_uid);
        }
        if (manifest && st.st_size > PLUGIN_MANIFEST_BYTES) {
            return close_refuse(d, err, errsz, "plugin.json is over %d bytes", PLUGIN_MANIFEST_BYTES);
        }
        if (lua && st.st_size > PLUGIN_PKG_LUA_BYTES) {
            return close_refuse(d, err, errsz, "%.80s is over %d bytes", ent->d_name, PLUGIN_PKG_LUA_BYTES);
        }
        total += (size_t)st.st_size;
        if (total > PLUGIN_PKG_TOTAL_BYTES) {
            return close_refuse(d, err, errsz, "the package is over %d bytes", PLUGIN_PKG_TOTAL_BYTES);
        }
        if (lua && ++nlua > PLUGIN_PKG_LUA_MAX) {
            return close_refuse(d, err, errsz, "the package has more than %d Lua files", PLUGIN_PKG_LUA_MAX);
        }
        have_manifest = have_manifest || manifest;
    }
    (void)closedir(d);
    if (!have_manifest) {
        return refuse(err, errsz, "plugin.json is missing");
    }
    if (nlua == 0) {
        return refuse(err, errsz, "the package has no Lua file");
    }
    if (snprintf(path, sizeof(path), "%s/plugin.json", dir) >= (int)sizeof(path)) {
        return refuse(err, errsz, "the package's path is too long");
    }
    /* The manifest, by its own rules - the same code the control plane
     * judges a document with. */
    if (lg_read_file(path, text, sizeof(text), &len) != 0) {
        return refuse(err, errsz, "plugin.json: %s", strerror(errno));
    }
    if (plugin_manifest_parse(text, len, id, links, nlinks, caps, m, err, errsz) != 0) {
        return -1;
    }
    /* And its entry is one of the files. */
    if (snprintf(path, sizeof(path), "%s/%s", dir, m->entry) >= (int)sizeof(path) ||
        lstat(path, &st) != 0) {
        return refuse(err, errsz, "the entry %s is not in the package", m->entry);
    }
    return 0;
}

/* ---- the owner and the host ------------------------------------------- */

/* What the owner writes up the pipe: the host's wait status, or the errno
 * that stopped the sandbox being built. */
struct status_msg {
    int32_t kind;
    int32_t value;
    char step[24];              /* where it stopped, when it did */
};

/* The step a failure is reported against: a drill reads it on the box. */
static const char *g_step = "";

static int stop(const char *step)
{
    g_step = step;
    return errno;
}
enum { STATUS_WAIT = 1, STATUS_SETUP = 2 };

static volatile sig_atomic_t g_host_pid;

/* The runner's deadline arrives as TERM: PID 1 of the namespace goes first,
 * and with it the namespace. */
static void on_term(int sig)
{
    (void)sig;
    if (g_host_pid > 0) {
        (void)kill((pid_t)g_host_pid, SIGKILL);
    }
}

/* Put the package's text into the sandbox's root: root's files, read-only. */
static int copy_package(const char *from, const char *to)
{
    static char text[PLUGIN_PKG_LUA_BYTES + 1];
    DIR *d = opendir(from);
    struct dirent *ent;
    char src[PATH_MAX];
    char dst[PATH_MAX];
    int rc = 0;

    if (d == NULL) {
        return errno;
    }
    while ((ent = readdir(d)) != NULL) {
        size_t len = 0;
        int fd;

        if (ent->d_name[0] == '.') {
            continue;
        }
        if (snprintf(src, sizeof(src), "%s/%s", from, ent->d_name) >= (int)sizeof(src) ||
            snprintf(dst, sizeof(dst), "%s/%s", to, ent->d_name) >= (int)sizeof(dst)) {
            rc = ENAMETOOLONG;
            break;
        }
        if (lg_read_file(src, text, sizeof(text), &len) != 0) {
            rc = errno != 0 ? errno : EIO;
            break;
        }
        fd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
        if (fd < 0) {
            rc = errno != 0 ? errno : EIO;
            break;
        }
        if (lg_write_all(fd, text, len) != 0) {
            rc = errno != 0 ? errno : EIO;
            (void)close(fd);
            break;
        }
        (void)close(fd);
    }
    (void)closedir(d);
    return rc;
}

/* The descriptors the exec needs are lifted above the first four before any
 * of those is reused: the channel takes 3, and a host binary's descriptor
 * that happened to be 3 must not be what it replaces (it was, for a run whose
 * runner had one file more open - the exec then met the socket). */
static int lift_fd(int fd)
{
    int nfd;

    if (fd >= 4) {
        return fd;
    }
    nfd = fcntl(fd, F_DUPFD_CLOEXEC, 4);
    if (nfd >= 0) {
        (void)close(fd);
    }
    return nfd;
}

/* The host: everything the account and the filters take away is taken here,
 * before the one exec. Returns the errno that stopped it, after naming the
 * step; never returns 0. */
static int become_host(const struct plugin_sandbox_req *req, int hostfd, int chan, int status_fd)
{
    struct rlimit rl;
    char *const argv[] = {(char *)"v5plugin", NULL};
    char *const envp[] = {NULL};
    struct stat st;
    long as = req->address_space_bytes > 0 ? req->address_space_bytes : PLUGIN_AS_BYTES;
    long cpu = req->cpu_seconds > 0 ? req->cpu_seconds : PLUGIN_CPU_SECONDS;
    int nullfd;

    hostfd = lift_fd(hostfd);
    status_fd = lift_fd(status_fd);
    if (hostfd < 0 || status_fd < 0) {
        return stop("descriptors");
    }
    /* Nothing of the runner's comes along: three descriptors to nothing, the
     * channel in its place, the host binary's descriptor for the exec. */
    nullfd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (nullfd < 0) {
        return stop("open /dev/null");
    }
    for (int i = 0; i < 3; i++) {
        if (dup2(nullfd, i) < 0) {
            return stop("descriptor");
        }
    }
    if (nullfd > 2) {
        (void)close(nullfd);
    }
    if (chan != PLUGIN_CHAN_FD) {
        if (dup2(chan, PLUGIN_CHAN_FD) < 0) {
            return stop("channel");
        }
        (void)close(chan);
    }
    (void)fcntl(PLUGIN_CHAN_FD, F_SETFD, 0);
    if (fstat(PLUGIN_CHAN_FD, &st) != 0) {
        return stop("channel");
    }
    for (int i = 4; i < 1024; i++) {
        if (i != hostfd && i != status_fd) {
            (void)close(i);
        }
    }
    errno = 0;

    /* The root is the tmpfs, and nothing else is reachable from it. */
    if (chdir(req->root) != 0) {
        return stop("chdir");
    }
    if (mount(".", "/", NULL, MS_MOVE, NULL) != 0) {
        return stop("move root");
    }
    if (chroot(".") != 0 || chdir("/") != 0) {
        return stop("chroot");
    }
    if (mount(NULL, "/", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) != 0 ||
        mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL) != 0) {
        return stop("read-only root");
    }

    /* The limits: no file to grow, room enough for a host and no more, the
     * kernel's own clock behind the runner's. */
    rl.rlim_cur = 0;
    rl.rlim_max = 0;
    if (setrlimit(RLIMIT_FSIZE, &rl) != 0 || setrlimit(RLIMIT_CORE, &rl) != 0) {
        return stop("rlimit fsize");
    }
    rl.rlim_cur = (rlim_t)PLUGIN_NOFILE;
    rl.rlim_max = (rlim_t)PLUGIN_NOFILE;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return stop("rlimit nofile");
    }
    rl.rlim_cur = (rlim_t)as;
    rl.rlim_max = (rlim_t)as;
    if (setrlimit(RLIMIT_AS, &rl) != 0) {
        return stop("rlimit as");
    }
    rl.rlim_cur = (rlim_t)cpu;
    rl.rlim_max = (rlim_t)cpu + 1;
    if (setrlimit(RLIMIT_CPU, &rl) != 0) {
        return stop("rlimit cpu");
    }

    /* The account, and nothing above it: no group, no supplementary group,
     * and no privilege to gain back on the exec. */
    if (setgroups(0, NULL) != 0) {
        return stop("setgroups");
    }
    if (setresgid(req->gid, req->gid, req->gid) != 0) {
        return stop("setresgid");
    }
    if (setresuid(req->uid, req->uid, req->uid) != 0) {
        return stop("setresuid");
    }
    if (plugin_seccomp_start() != 0) {
        return stop("seccomp");
    }
    errno = 0;
    (void)syscall(SYS_execveat, hostfd, "", argv, envp, AT_EMPTY_PATH);
    return stop("exec");
}

/* The owner: builds the namespaces and waits. Never returns on success. */
static int own_namespace(const struct plugin_sandbox_req *req, int hostfd, int chan, int status_fd)
{
    struct sigaction sa;
    struct status_msg msg;
    pid_t host;
    int status = 0;
    int rc;

    /* A process group of its own: the runner kills the group at the deadline,
     * and the host, which cannot call setpgid, stays in it. */
    if (setpgid(0, 0) != 0) {
        return stop("setpgid");
    }
    if (unshare(CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS) != 0) {
        return stop("unshare");
    }
    /* What is mounted here is this namespace's alone. */
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
        return stop("private mounts");
    }
    if (mount("tmpfs", req->root, "tmpfs", MS_NOSUID | MS_NODEV, PLUGIN_TMPFS) != 0) {
        return stop("tmpfs");
    }
    errno = 0;
    rc = copy_package(req->package, req->root);
    if (rc == 0 && chmod(req->root, 0555) != 0) {
        rc = errno;
    }
    if (rc != 0) {
        errno = rc;
        return stop("package");
    }
    /* A UTS namespace of its own: the host cannot see the box's name. */
    rc = sethostname(PLUGIN_HOSTNAME, strlen(PLUGIN_HOSTNAME));
    (void)rc;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    (void)sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);

    errno = 0;
    host = fork();
    if (host < 0) {
        return stop("fork");
    }
    if (host == 0) {
        rc = become_host(req, hostfd, chan, status_fd);
        memset(&msg, 0, sizeof(msg));
        msg.kind = STATUS_SETUP;
        msg.value = rc;
        snprintf(msg.step, sizeof(msg.step), "%s", g_step);
        (void)!write(status_fd, &msg, sizeof(msg));
        _exit(SANDBOX_EXIT_SETUP);
    }
    g_host_pid = host;
    (void)close(chan);
    (void)close(hostfd);
    while (waitpid(host, &status, 0) < 0) {
        if (errno != EINTR) {
            status = -1;
            break;
        }
    }
    memset(&msg, 0, sizeof(msg));
    msg.kind = STATUS_WAIT;
    msg.value = status;
    (void)!write(status_fd, &msg, sizeof(msg));
    _exit(0);
}

int plugin_sandbox_start(const struct plugin_sandbox_req *req, struct plugin_sandbox *sb,
                         char *err, size_t errsz)
{
    struct stat st;
    int hostfd = -1;
    int sv[2] = {-1, -1};
    int st_fd[2] = {-1, -1};
    pid_t pid;
    int rc;

    memset(sb, 0, sizeof(*sb));
    sb->chan = -1;
    sb->status_fd = -1;
    if (plugin_host_check(req->host, err, errsz) != 0) {
        return -1;
    }
    hostfd = open(req->host, O_RDONLY | O_CLOEXEC);
    if (hostfd < 0) {
        return refuse(err, errsz, "%.180s: %s", req->host, strerror(errno));
    }
    if (fstat(hostfd, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 0111) == 0) {
        (void)close(hostfd);
        return refuse(err, errsz, "%.180s is not an executable file", req->host);
    }
    if (plugin_channel(sv) != 0 || pipe2(st_fd, O_CLOEXEC) != 0) {
        (void)close(hostfd);
        return refuse(err, errsz, "could not make the host's channel: %s", strerror(errno));
    }
    pid = fork();
    if (pid < 0) {
        rc = errno;
        (void)close(sv[0]);
        (void)close(sv[1]);
        (void)close(st_fd[0]);
        (void)close(st_fd[1]);
        (void)close(hostfd);
        return refuse(err, errsz, "could not fork the sandbox's owner: %s", strerror(rc));
    }
    if (pid == 0) {
        struct status_msg msg;

        (void)close(sv[0]);
        (void)close(st_fd[0]);
        rc = own_namespace(req, hostfd, sv[1], st_fd[1]);
        memset(&msg, 0, sizeof(msg));
        msg.kind = STATUS_SETUP;
        msg.value = rc;
        snprintf(msg.step, sizeof(msg.step), "%s", g_step);
        (void)!write(st_fd[1], &msg, sizeof(msg));
        _exit(SANDBOX_EXIT_SETUP);
    }
    (void)close(sv[1]);
    (void)close(st_fd[1]);
    (void)close(hostfd);
    sb->owner = pid;
    sb->chan = sv[0];
    sb->status_fd = st_fd[0];
    return 0;
}

int plugin_sandbox_finish(struct plugin_sandbox *sb, struct plugin_exit *how)
{
    struct status_msg msg;
    ssize_t n;
    int owner_status = 0;
    int host_status;
    int gone = 0;

    memset(how, 0, sizeof(*how));
    if (sb->owner > 0) {
        /* TERM, then a moment, then the group. */
        (void)kill(sb->owner, SIGTERM);
        for (int i = 0; i < 100 && !gone; i++) {
            if (waitpid(sb->owner, &owner_status, WNOHANG) == sb->owner) {
                gone = 1;
            } else {
                (void)poll(NULL, 0, 20);
            }
        }
        if (!gone) {
            (void)kill(-sb->owner, SIGKILL);
            (void)kill(sb->owner, SIGKILL);
            while (waitpid(sb->owner, &owner_status, 0) < 0 && errno == EINTR) {
            }
        }
        sb->owner = -1;
    }
    if (sb->status_fd >= 0) {
        do {
            n = read(sb->status_fd, &msg, sizeof(msg));
        } while (n < 0 && errno == EINTR);
        (void)close(sb->status_fd);
        sb->status_fd = -1;
        if (n == (ssize_t)sizeof(msg) && msg.kind == STATUS_SETUP) {
            how->setup_errno = msg.value;
            snprintf(how->step, sizeof(how->step), "%s", msg.step);
        } else if (n == (ssize_t)sizeof(msg) && msg.kind == STATUS_WAIT) {
            host_status = msg.value;
            how->known = 1;
            if (WIFEXITED(host_status)) {
                how->exited = 1;
                how->code = WEXITSTATUS(host_status);
            } else if (WIFSIGNALED(host_status)) {
                how->signal = WTERMSIG(host_status);
            }
        }
    }
    if (sb->chan >= 0) {
        (void)close(sb->chan);
        sb->chan = -1;
    }
    return 0;
}
