/* lg_ipc - line-oriented Unix socket helpers shared by platform services. */
#define _GNU_SOURCE
#include "lg_ipc.h"
#include "lg_json.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* One line is bounded at the producer so the sink never has to guess: the
 * lg6151m.log.v1 payload cap is 1536 bytes of message, and the envelope around it
 * stays under the sink's 4096-byte line buffer. */
#define LG_LOG_PAYLOAD_CAP 1536U
/* The spool is RAM (/run) and bounded per process: enough for a boot window
 * or a sink restart, never enough to become a second unbounded log. */
#define LG_LOG_SPOOL_MAX (256U * 1024U)

static void set_err(char *err, size_t errsz, const char *what, const char *detail)
{
    if (err == NULL || errsz == 0) {
        return;
    }
    snprintf(err, errsz, "%s: %s", what, detail == NULL ? "" : detail);
}

/* A second instance of a daemon must fail loudly, not silently steal the
 * endpoint (audit A2: that unlink was the amplifier half of the 2026-11-13
 * double-supervisor storm). Liveness is provable the only way a unix socket
 * allows: connect. 0, or EAGAIN with a full backlog, means somebody is home;
 * ECONNREFUSED/ENOENT means a dead file a previous owner left behind, which
 * unlinking is safe (a non-socket file answers ECONNREFUSED too). */
static int path_has_live_listener(const char *path)
{
    struct sockaddr_un addr;
    int fd;
    int live = 0;

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return 0;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        live = 1;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK
               || errno == EINPROGRESS) {
        live = 1;
    }
    (void)close(fd);
    return live;
}

int lg_unix_listen(const char *path, int backlog, char *err, size_t errsz)
{
    struct sockaddr_un addr;
    int fd;

    if (path == NULL || strlen(path) >= sizeof(addr.sun_path)) {
        set_err(err, errsz, "socket path", "too long");
        return -1;
    }
    if (path_has_live_listener(path)) {
        set_err(err, errsz, "listen", "another instance owns the socket");
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        set_err(err, errsz, "socket", strerror(errno));
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    (void)unlink(path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        set_err(err, errsz, "bind", strerror(errno));
        (void)close(fd);
        return -1;
    }
    if (chmod(path, 0660) != 0) {
        set_err(err, errsz, "chmod", strerror(errno));
        (void)close(fd);
        (void)unlink(path);
        return -1;
    }
    if (listen(fd, backlog) != 0) {
        set_err(err, errsz, "listen", strerror(errno));
        (void)close(fd);
        (void)unlink(path);
        return -1;
    }
    return fd;
}

int lg_unix_connect(const char *path, int timeout_ms, char *err, size_t errsz)
{
    struct sockaddr_un addr;
    unsigned long long deadline;
    int fd;

    if (path == NULL || strlen(path) >= sizeof(addr.sun_path)) {
        set_err(err, errsz, "socket path", "too long");
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        set_err(err, errsz, "socket", strerror(errno));
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    deadline = lg_mono_ms() + (unsigned long long)(timeout_ms < 0 ? 0 : timeout_ms);
    for (;;) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        if (errno != EINTR) {
            set_err(err, errsz, "connect", strerror(errno));
            (void)close(fd);
            return -1;
        }
        if (lg_mono_ms() >= deadline) {
            set_err(err, errsz, "connect", "timeout");
            (void)close(fd);
            return -1;
        }
    }
}

int lg_send_line(int fd, const char *line)
{
    struct lg_buf b;
    int rc;

    if (line == NULL) {
        return -1;
    }
    /* This helper appends the terminator, so an embedded '\n' (or '\r') is
     * not data, it is a second line smuggled into a one-line protocol -
     * a NAME from a supervisor tool's argv becomes two commands that way.
     * Senders with genuine newlines escape them (lg_log_line already
     * does); a raw one here is a caller bug, and refusing it turns silent
     * protocol corruption into a failed send. */
    if (strchr(line, '\n') != NULL || strchr(line, '\r') != NULL) {
        return -1;
    }
    lg_buf_init(&b);
    if (lg_buf_puts(&b, line) != 0 || lg_buf_putc(&b, '\n') != 0) {
        lg_buf_free(&b);
        return -1;
    }
    rc = lg_write_all(fd, b.data, b.len);
    lg_buf_free(&b);
    return rc;
}

int lg_recv_line(int fd, char *out, size_t outsz, int timeout_ms)
{
    unsigned long long deadline = lg_mono_ms() + (unsigned long long)(timeout_ms < 0 ? 0 : timeout_ms);
    size_t used = 0;

    if (out == NULL || outsz == 0) {
        errno = EINVAL;
        return -1;
    }
    out[0] = '\0';
    for (;;) {
        struct pollfd pfd;
        unsigned long long now;
        int wait;
        ssize_t n;
        char *nl;

        now = lg_mono_ms();
        if (now >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }
        wait = (int)(deadline - now);
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, wait) <= 0) {
            if (errno == EINTR) {
                continue;
            }
            errno = ETIMEDOUT;
            return -1;
        }
        if (used + 1 >= outsz) {
            errno = EMSGSIZE;
            return -1;
        }
        n = recv(fd, out + used, outsz - used - 1, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        used += (size_t)n;
        out[used] = '\0';
        nl = strchr(out, '\n');
        if (nl != NULL) {
            *nl = '\0';
            if (nl > out && nl[-1] == '\r') {
                nl[-1] = '\0';
            }
            return 0;
        }
    }
}

int lg_request(const char *path, const char *line, char *out, size_t outsz, int timeout_ms)
{
    char err[128];
    int fd;
    int rc;

    fd = lg_unix_connect(path, timeout_ms, err, sizeof(err));
    if (fd < 0) {
        if (out != NULL && outsz > 0) {
            snprintf(out, outsz, "ERR connect %s", err);
        }
        return -1;
    }
    rc = lg_send_line(fd, line);
    if (rc == 0) {
        rc = lg_recv_line(fd, out, outsz, timeout_ms);
    }
    (void)close(fd);
    return rc;
}

int lg_ping(const char *path, int timeout_ms)
{
    char reply[128];
    if (lg_request(path, "PING", reply, sizeof(reply), timeout_ms) != 0) {
        return -1;
    }
    return strcmp(reply, "OK") == 0 ? 0 : -1;
}

/* One SET attempt. 0 == accepted; 1 == no socket (or the peer died under us);
 * 2 == a live socket refused the value, which waiting cannot repair. */
static int state_try(const char *sock, const char *key, const char *value, int timeout_ms)
{
    char line[512];
    char reply[128];
    char err[128];
    int fd;
    int n;

    n = snprintf(line, sizeof(line), "SET %s=%s", key, value == NULL ? "" : value);
    if (n < 0 || (size_t)n >= sizeof(line)) {
        return 2;
    }
    fd = lg_unix_connect(sock, timeout_ms, err, sizeof(err));
    if (fd < 0) {
        return 1;
    }
    if (lg_send_line(fd, line) != 0 || lg_recv_line(fd, reply, sizeof(reply), timeout_ms) != 0) {
        (void)close(fd);
        return 1;
    }
    (void)close(fd);
    return strncmp(reply, "OK", 2) == 0 ? 0 : 2;
}

int lg_state_push(const char *sock, const char *key, const char *value, int timeout_ms)
{
    return state_try(sock, key, value, timeout_ms) == 0 ? 0 : -1;
}

int lg_state_push_when_ready(const char *sock, const char *key, const char *value,
                             int timeout_ms, int budget_ms)
{
    unsigned long long deadline =
        lg_mono_ms() + (budget_ms < 0 ? 0ULL : (unsigned long long)budget_ms);

    for (;;) {
        int rc = state_try(sock, key, value, timeout_ms);

        if (rc == 0) {
            return 0;
        }
        if (rc == 2 || lg_mono_ms() >= deadline) {
            return -1;
        }
        (void)poll(NULL, 0, 250);
    }
}

int lg_state_push_many(const char *sock, const char *const *keys,
                       const char *const *values, size_t count, int timeout_ms)
{
    char err[128];
    char reply[160];
    int fd;
    int rc = 0;

    if (count == 0) {
        return 0;
    }
    fd = lg_unix_connect(sock, timeout_ms, err, sizeof(err));
    if (fd < 0) {
        return -1;
    }
    for (size_t i = 0; i < count && rc == 0; i++) {
        struct lg_buf b;
        lg_buf_init(&b);
        if (lg_buf_putf(&b, "SET %s=", keys[i]) != 0 ||
            lg_buf_puts(&b, values[i] == NULL ? "" : values[i]) != 0 ||
            lg_send_line(fd, lg_buf_cstr(&b)) != 0) {
            rc = -1;
        }
        lg_buf_free(&b);
        if (rc == 0 && lg_recv_line(fd, reply, sizeof(reply), timeout_ms) != 0) {
            rc = -1;
        }
        if (rc == 0 && strncmp(reply, "OK", 2) != 0) {
            rc = -1;
        }
    }
    (void)lg_send_line(fd, "QUIT");
    (void)close(fd);
    return rc;
}

/* The level vocabulary is closed at the producer: a typo ("warning", "ERR")
 * would otherwise make the important sink silently miss a line, because its
 * routing compares canonical names. */
static const char *log_level_value(const char *level)
{
    if (level == NULL || level[0] == '\0') {
        return "info";
    }
    if (strcasecmp(level, "debug") == 0) {
        return "debug";
    }
    if (strcasecmp(level, "info") == 0) {
        return "info";
    }
    if (strcasecmp(level, "warn") == 0 || strcasecmp(level, "warning") == 0) {
        return "warn";
    }
    if (strcasecmp(level, "error") == 0 || strcasecmp(level, "err") == 0) {
        return "error";
    }
    if (strcasecmp(level, "alert") == 0) {
        return "alert";
    }
    if (strcasecmp(level, "crit") == 0 || strcasecmp(level, "critical") == 0) {
        return "crit";
    }
    if (strcasecmp(level, "fatal") == 0) {
        return "fatal";
    }
    return "info";
}

/* Build one lg6151m.log.v1 line. The message is cut on a UTF-8 boundary at the
 * declared cap; "truncated":true says so instead of dropping the whole line. */
static int log_build(struct lg_buf *b, const char *src, const char *level, const char *msg)
{
    char stamp[32];
    char cut[LG_LOG_PAYLOAD_CAP + 1];
    const char *text = msg == NULL ? "" : msg;
    size_t keep;
    size_t len = strlen(text);
    int rc;

    keep = lg_utf8_prefix(text, LG_LOG_PAYLOAD_CAP);
    memcpy(cut, text, keep);
    cut[keep] = '\0';
    lg_iso8601(stamp, sizeof(stamp));
    rc = lg_buf_puts(b, "{\"schema\":\"lg6151m.log.v1\",\"ts\":") != 0 ||
         lg_buf_put_json_string(b, stamp) != 0 ||
         lg_buf_puts(b, ",\"ts_ms\":") != 0 ||
         lg_buf_putf(b, "%llu", lg_now_ms()) != 0 ||
         lg_buf_puts(b, ",\"level\":") != 0 ||
         lg_buf_put_json_string(b, log_level_value(level)) != 0 ||
         lg_buf_puts(b, ",\"src\":") != 0 ||
         lg_buf_put_json_string(b, src == NULL || src[0] == '\0' ? "unknown" : src) != 0 ||
         lg_buf_puts(b, ",\"pid\":") != 0 ||
         lg_buf_putf(b, "%ld", (long)getpid()) != 0 ||
         lg_buf_puts(b, ",\"msg\":") != 0 ||
         lg_buf_put_json_string(b, cut) != 0 ||
         (keep < len && lg_buf_puts(b, ",\"truncated\":true") != 0) ||
         lg_buf_putc(b, '}') != 0;
    return rc ? -1 : 0;
}

/* <socket dir>/logspool/<pid>-<src>.jsonl. The sink derives the same path
 * from its own socket argument, so a test venue and the box agree. */
static int log_spool_path(const char *sock, const char *src, char *out, size_t outsz)
{
    char dir[128];
    char name[64];
    const char *slash;
    size_t dlen;
    size_t j = 0;

    if (sock == NULL || sock[0] == '\0') {
        return -1;
    }
    slash = strrchr(sock, '/');
    if (slash == NULL) {
        snprintf(dir, sizeof(dir), ".");
        dlen = 1;
    } else {
        dlen = (size_t)(slash - sock);
        if (dlen == 0) {
            dlen = 1; /* socket at /log.sock -> "/" */
        }
        if (dlen >= sizeof(dir)) {
            return -1;
        }
        memcpy(dir, sock, dlen);
        dir[dlen] = '\0';
    }
    for (const char *p = src == NULL ? "unknown" : src; *p != '\0' && j + 1 < sizeof(name); p++) {
        char c = *p;
        name[j++] = (c == '_' || c == '-' || (c >= '0' && c <= '9') ||
                     (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) ? c : '_';
    }
    name[j] = '\0';
    if (j == 0) {
        snprintf(name, sizeof(name), "unknown");
    }
    if (snprintf(out, outsz, "%s/logspool/%ld-%s.jsonl", dir, (long)getpid(), name) >= (int)outsz) {
        return -1;
    }
    return 0;
}

/* Best effort, and deliberately silent: a failure to spool must not recurse
 * into another log call. A full spool drops the new line, not the old ones. */
static void log_spool(const char *sock, const char *src, const char *line)
{
    char path[256];
    char dir[256];
    char *slash;
    struct stat st;
    int fd;

    if (line == NULL || log_spool_path(sock, src, path, sizeof(path)) != 0) {
        return;
    }
    snprintf(dir, sizeof(dir), "%s", path);
    slash = strrchr(dir, '/');
    if (slash != NULL) {
        *slash = '\0';
        (void)lg_mkdir_p(dir, 0750);
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        return;
    }
    if (flock(fd, LOCK_EX) != 0) {
        (void)close(fd);
        return;
    }
    if (fstat(fd, &st) == 0 && (unsigned long long)st.st_size + strlen(line) + 2 <= LG_LOG_SPOOL_MAX) {
        (void)lg_write_all(fd, line, strlen(line));
        (void)lg_write_all(fd, "\n", 1);
    }
    (void)flock(fd, LOCK_UN);
    (void)close(fd);
}

int lg_log_line(const char *sock, const char *src, const char *level, const char *msg,
                int timeout_ms)
{
    struct lg_buf b;
    char reply[128];
    int rc;

    if (sock == NULL || sock[0] == '\0') {
        return -1;
    }
    lg_buf_init(&b);
    if (log_build(&b, src, level, msg) != 0) {
        lg_buf_free(&b);
        return -1;
    }
    rc = lg_request(sock, lg_buf_cstr(&b), reply, sizeof(reply), timeout_ms);
    if (rc == 0 && strncmp(reply, "OK", 2) == 0) {
        lg_buf_free(&b);
        return 0;
    }
    log_spool(sock, src, lg_buf_cstr(&b));
    lg_buf_free(&b);
    return -1;
}

int lg_log_stream_open(const char *sock, int timeout_ms)
{
    char err[128];
    char reply[64];
    int fd;

    fd = lg_unix_connect(sock, timeout_ms, err, sizeof(err));
    if (fd < 0) {
        return -1;
    }
    if (lg_send_line(fd, "LG STREAM") != 0 ||
        lg_recv_line(fd, reply, sizeof(reply), timeout_ms) != 0 ||
        strncmp(reply, "OK stream", 9) != 0) {
        (void)close(fd);
        return -1;
    }
    return fd;
}

int lg_log_stream_write(int fd, const char *sock, const char *src, const char *level,
                        const char *msg)
{
    struct lg_buf b;

    if (fd < 0) {
        return -1;
    }
    lg_buf_init(&b);
    if (log_build(&b, src, level, msg) != 0) {
        lg_buf_free(&b);
        return -1;
    }
    /* One write for the whole frame: a line that reached the socket without
     * its newline would be glued to the next one by the sink's own buffer. */
    {
        size_t frame = b.len;
        if (lg_buf_putc(&b, '\n') != 0 ||
            lg_write_all(fd, lg_buf_cstr(&b), b.len) != 0) {
            b.data[frame] = '\0';
            b.len = frame;
            log_spool(sock, src, lg_buf_cstr(&b));
            lg_buf_free(&b);
            return -1;
        }
    }
    lg_buf_free(&b);
    return 0;
}
