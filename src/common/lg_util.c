/* V5 small POSIX helpers. Original code, MIT. */
#define _GNU_SOURCE
#include "lg_util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int lg_write_all(int fd, const void *buf, size_t len)
{
    const unsigned char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

int lg_mkdir_p(const char *path, mode_t mode)
{
    char tmp[512];
    size_t len;

    if (path == NULL || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    len = strlen(path);
    if (len >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(tmp, path, len + 1);
    if (tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
            return -1;
        }
        *p = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

int lg_atomic_write(const char *dir, const char *name, const char *data, size_t len)
{
    char tmp[512];
    char dst[512];
    int fd = -1;
    int rc = -1;

    if (snprintf(tmp, sizeof(tmp), "%s/.%s.tmp.%ld", dir, name, (long)getpid()) >= (int)sizeof(tmp) ||
        snprintf(dst, sizeof(dst), "%s/%s", dir, name) >= (int)sizeof(dst)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        return -1;
    }
    if (lg_write_all(fd, data, len) != 0 || fsync(fd) != 0) {
        goto out;
    }
    if (close(fd) != 0) {
        fd = -1;
        goto out;
    }
    fd = -1;
    if (rename(tmp, dst) != 0) {
        goto out;
    }
    {
        int dfd = open(dir, O_RDONLY | O_DIRECTORY);
        if (dfd >= 0) {
            (void)fsync(dfd);
            (void)close(dfd);
        }
    }
    rc = 0;
out:
    if (fd >= 0) {
        int saved = errno;
        (void)close(fd);
        errno = saved;
    }
    if (rc != 0) {
        int saved = errno;
        (void)unlink(tmp);
        errno = saved;
    }
    return rc;
}

int lg_json_escape(const char *in, char *out, size_t outsz)
{
    size_t used = 0;
    const unsigned char *p = (const unsigned char *)in;

    if (outsz == 0) {
        return -1;
    }
    for (; *p != '\0'; p++) {
        const char *esc = NULL;
        char unicode[7];
        size_t need;
        if (*p == '"' || *p == '\\') {
            esc = (*p == '"') ? "\\\"" : "\\\\";
        } else if (*p == '\n') {
            esc = "\\n";
        } else if (*p == '\r') {
            esc = "\\r";
        } else if (*p == '\t') {
            esc = "\\t";
        } else if (*p < 0x20) {
            snprintf(unicode, sizeof(unicode), "\\u%04x", *p);
            esc = unicode;
        }
        need = esc ? strlen(esc) : 1;
        if (used + need + 1 > outsz) {
            return -1;
        }
        if (esc) {
            memcpy(out + used, esc, need);
        } else {
            out[used] = (char)*p;
        }
        used += need;
    }
    out[used] = '\0';
    return (int)used;
}

void lg_iso8601(char *out, size_t outsz)
{
    struct timespec ts;
    struct tm tm;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0 || gmtime_r(&ts.tv_sec, &tm) == NULL) {
        snprintf(out, outsz, "1970-01-01T00:00:00Z");
        return;
    }
    snprintf(out, outsz, "%04d-%02d-%02dT%02d:%02d:%02dZ",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
}

int lg_parse_size(const char *text, unsigned long long *out)
{
    char *end = NULL;
    unsigned long long value;
    unsigned long long mult = 1;

    if (text == NULL || *text == '\0' || out == NULL) {
        return -1;
    }
    errno = 0;
    value = strtoull(text, &end, 0);
    if (errno != 0 || end == text) {
        return -1;
    }
    if (*end != '\0') {
        if (end[1] != '\0') {
            return -1;
        }
        switch (*end) {
        case 'k': case 'K': mult = 1024ULL; break;
        case 'm': case 'M': mult = 1024ULL * 1024ULL; break;
        case 'g': case 'G': mult = 1024ULL * 1024ULL * 1024ULL; break;
        default: return -1;
        }
    }
    if (value > (unsigned long long)-1 / mult) {
        return -1;
    }
    *out = value * mult;
    return 0;
}

unsigned long long lg_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)(ts.tv_nsec / 1000000L);
}

unsigned long long lg_mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)(ts.tv_nsec / 1000000L);
}

int lg_path_join(char *out, size_t outsz, const char *dir, const char *name)
{
    int n;
    if (out == NULL || outsz == 0 || dir == NULL || name == NULL) {
        errno = EINVAL;
        return -1;
    }
    n = snprintf(out, outsz, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= outsz) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int lg_read_file(const char *path, char *buf, size_t cap, size_t *out_len)
{
    int fd;
    size_t used = 0;

    if (path == NULL || buf == NULL || cap == 0) {
        errno = EINVAL;
        return -1;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    for (;;) {
        ssize_t n;
        if (used + 1 >= cap) {
            errno = EFBIG;
            (void)close(fd);
            return -1;
        }
        n = read(fd, buf + used, cap - used - 1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            (void)close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
    }
    (void)close(fd);
    buf[used] = '\0';
    if (out_len != NULL) {
        *out_len = used;
    }
    return 0;
}

int lg_atomic_write_path_mode(const char *path, const char *data, size_t len, mode_t mode)
{
    char tmp[512];
    char dir[512];
    const char *slash;
    int fd = -1;
    int rc = -1;
    int n;

    if (path == NULL || data == NULL) {
        errno = EINVAL;
        return -1;
    }
    slash = strrchr(path, '/');
    if (slash == NULL || slash == path) {
        errno = EINVAL;
        return -1;
    }
    if ((size_t)(slash - path) >= sizeof(dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(dir, path, (size_t)(slash - path));
    dir[slash - path] = '\0';
    n = snprintf(tmp, sizeof(tmp), "%s/.%s.tmp.%ld", dir, slash + 1, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, mode);
    if (fd < 0) {
        return -1;
    }
    /* The process umask must not widen or narrow what the caller asked for: a
     * credential file is 0600 before it holds a single byte. */
    (void)fchmod(fd, mode);
    if (lg_write_all(fd, data, len) != 0 || fsync(fd) != 0) {
        goto out;
    }
    if (close(fd) != 0) {
        fd = -1;
        goto out;
    }
    fd = -1;
    if (rename(tmp, path) != 0) {
        goto out;
    }
    {
        int dfd = open(dir, O_RDONLY | O_DIRECTORY);
        if (dfd >= 0) {
            (void)fsync(dfd);
            (void)close(dfd);
        }
    }
    rc = 0;
out:
    if (fd >= 0) {
        int saved = errno;
        (void)close(fd);
        errno = saved;
    }
    if (rc != 0) {
        int saved = errno;
        (void)unlink(tmp);
        errno = saved;
    }
    return rc;
}

int lg_atomic_write_path(const char *path, const char *data, size_t len)
{
    return lg_atomic_write_path_mode(path, data, len, 0644);
}

int lg_dir_free_bytes(const char *path, unsigned long long *out)
{
    struct statvfs st;
    if (path == NULL || out == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (statvfs(path, &st) != 0) {
        return -1;
    }
    *out = (unsigned long long)st.f_bavail * (unsigned long long)st.f_frsize;
    return 0;
}

/* Whole-file overwrite with no rename: sysfs/procfs attributes (an LED
 * brightness, a fan pwm) cannot be renamed over, so the atomic-write paths
 * are wrong for them. Truncating open + bounded write + close is the
 * interface those files offer. */
int lg_write_file(const char *path, const char *buf, size_t len)
{
    int fd;

    if (path == NULL || buf == NULL) {
        errno = EINVAL;
        return -1;
    }
    fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (lg_write_all(fd, buf, len) != 0) {
        int saved = errno;
        (void)close(fd);
        errno = saved;
        return -1;
    }
    return close(fd);
}

/* Run argv and capture its first line of stdout (bounded). Used for one-shot
 * helper commands such as hostname/date; never for service discovery. */
static int spawn_capture(const char *const *argv, char *out, size_t outsz,
                         int *exit_code, int with_stderr)
{
    int pipefd[2];
    pid_t pid;
    size_t used = 0;
    int status = 0;

    if (argv == NULL || argv[0] == NULL || out == NULL || outsz == 0) {
        errno = EINVAL;
        return -1;
    }
    if (exit_code != NULL) {
        *exit_code = -1;
    }
    out[0] = '\0';
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        (void)close(pipefd[0]);
        (void)close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        (void)close(pipefd[0]);
        (void)dup2(pipefd[1], STDOUT_FILENO);
        if (with_stderr) {
            (void)dup2(pipefd[1], STDERR_FILENO);
        }
        (void)close(pipefd[1]);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    (void)close(pipefd[1]);
    for (;;) {
        ssize_t n;
        if (used + 1 >= outsz) {
            break;
        }
        n = read(pipefd[0], out + used, outsz - used - 1);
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
    (void)close(pipefd[0]);
    out[used] = '\0';
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            status = -1;
            break;
        }
    }
    out[strcspn(out, "\r\n")] = '\0';
    if (exit_code != NULL && status >= 0) {
        if (WIFEXITED(status)) {
            *exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            *exit_code = 128 + WTERMSIG(status);
        }
    }
    return 0;
}

int lg_spawn_capture_rc(const char *const *argv, char *out, size_t outsz,
                        int *exit_code)
{
    return spawn_capture(argv, out, outsz, exit_code, 0);
}

int lg_spawn_capture_err(const char *const *argv, char *out, size_t outsz,
                         int *exit_code)
{
    return spawn_capture(argv, out, outsz, exit_code, 1);
}

int lg_spawn_capture(const char *const *argv, char *out, size_t outsz)
{
    int code = 0;

    if (lg_spawn_capture_rc(argv, out, outsz, &code) != 0) {
        return -1;
    }
    return code == 0 ? 0 : -1;
}

char *lg_trim(char *text)
{
    char *end;
    if (text == NULL) {
        return NULL;
    }
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
        text++;
    }
    end = text + strlen(text);
    while (end > text) {
        char c = end[-1];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
        end--;
    }
    *end = '\0';
    return text;
}

int lg_parse_u64(const char *text, unsigned long long *out)
{
    char *end = NULL;
    unsigned long long value;

    if (text == NULL || out == NULL || *text == '\0') {
        return -1;
    }
    errno = 0;
    value = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') {
        return -1;
    }
    *out = value;
    return 0;
}

int lg_ssh_port(const char *path, int fallback)
{
    char text[32];
    unsigned long long port = 0;

    if (path == NULL || lg_read_file(path, text, sizeof(text), NULL) != 0 ||
        lg_parse_u64(lg_trim(text), &port) != 0 || port < 1 || port > 65535) {
        return fallback;
    }
    return (int)port;
}

int lg_is_digits(const char *text)
{
    if (text == NULL || *text == '\0') {
        return 0;
    }
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return 0;
        }
    }
    return 1;
}

size_t lg_utf8_prefix(const char *text, size_t max)
{
    size_t i = 0;

    if (text == NULL) {
        return 0;
    }
    while (text[i] != '\0' && i < max) {
        unsigned char c = (unsigned char)text[i];
        size_t need;

        if (c < 0x80) {
            need = 1;
        } else if ((c & 0xe0) == 0xc0) {
            need = 2;
        } else if ((c & 0xf0) == 0xe0) {
            need = 3;
        } else if ((c & 0xf8) == 0xf0) {
            need = 4;
        } else {
            /* A stray continuation/invalid byte: keep it out of a JSON string
             * rather than emitting invalid UTF-8. */
            break;
        }
        if (i + need > max) {
            break;
        }
        i += need;
    }
    return i;
}

const char *lg_mem_find(const char *s, size_t n, const char *needle)
{
    size_t m;

    if (s == NULL || needle == NULL) {
        return NULL;
    }
    m = strlen(needle);
    if (m == 0 || m > n) {
        return NULL;
    }
    for (size_t i = 0; i + m <= n; i++) {
        if (memcmp(s + i, needle, m) == 0) {
            return s + i;
        }
    }
    return NULL;
}

int lg_at_final(const char *s, size_t n, int *ok)
{
    size_t end = n;

    if (s == NULL || ok == NULL) {
        return 0;
    }
    if (lg_mem_find(s, n, "ERROR") != NULL) {
        *ok = 0;
        return 1;
    }
    /* A code in the middle of the text still ends the answer: what follows
     * a final result code is not part of it. */
    if (lg_mem_find(s, n, "OK\r") != NULL) {
        *ok = 1;
        return 1;
    }
    while (end > 0 && (s[end - 1] == '\0' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        end--;
    }
    /* "OK" ends a line of its own: at the start, or after a line end. */
    if (end >= 2 && memcmp(s + end - 2, "OK", 2) == 0 &&
        (end == 2 || s[end - 3] == '\0' || s[end - 3] == '\r' || s[end - 3] == '\n')) {
        *ok = 1;
        return 1;
    }
    return 0;
}

/* --- the wall clock, and what may be judged by it -------------------------- */

int lg_clock_sane(long long epoch_s)
{
    return epoch_s >= 1609459200LL; /* 2021-01-01: a board booting at the
                                     * epoch has no comparable wall time. */
}

/* Days since 1970-01-01 (Howard Hinnant's civil_from_days inverse). */
static long long days_from_civil(long long y, unsigned m, unsigned d)
{
    long long era;
    unsigned yoe;
    unsigned doy;
    unsigned doe;

    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153u * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

long long lg_iso8601_epoch(const char *ts)
{
    int y = -1, mo = -1, d = -1, h = -1, mi = -1, s = -1;

    if (ts == NULL) {
        return -1;
    }
    if (sscanf(ts, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return -1;
    }
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 ||
        mi > 59 || s < 0 || s > 60) {
        return -1;
    }
    return days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + s;
}

int lg_boot_id(char *out, size_t outsz)
{
    char text[80];

    if (out == NULL || outsz == 0) {
        return -1;
    }
    out[0] = '\0';
    if (lg_read_file("/proc/sys/kernel/random/boot_id", text, sizeof(text), NULL) != 0) {
        return -1;
    }
    snprintf(out, outsz, "%s", lg_trim(text));
    return out[0] != '\0' ? 0 : -1;
}

/* --- what a child's text is worth ------------------------------------------ */

static const char *ci_find(const char *s, const char *needle)
{
    size_t m = strlen(needle);

    for (; *s != '\0'; s++) {
        size_t i;

        for (i = 0; i < m; i++) {
            if (tolower((unsigned char)s[i]) != tolower((unsigned char)needle[i])) {
                break;
            }
        }
        if (i == m) {
            return s;
        }
    }
    return NULL;
}

/* Whether the word that starts at `hit` is a counter standing at zero: the
 * rest of the word, then "=" ":" or spaces, then a lone 0. "failed=0",
 * "fail 0" and "errors: 0" report health; "failed", "fail 3" do not. */
static int zero_counter(const char *hit)
{
    const char *p = hit;

    while (isalpha((unsigned char)*p)) {
        p++;
    }
    while (*p == '=' || *p == ':' || *p == ' ') {
        p++;
    }
    return p[0] == '0' && !isdigit((unsigned char)p[1]);
}

const char *lg_log_text_level(const char *line)
{
    /* A counter of failures is the one place these words report good news. */
    static const char *const counted[] = { "fail", "error", NULL };
    static const char *const words[] = {
        "fatal", "abort", "segfault", "assert", "panic", "cannot", "unable",
        "denied", "refused", "corrupt", "timeout", "timed out", "warn", NULL
    };
    const char *p;

    if (line == NULL || line[0] == '\0') {
        return "info";
    }
    /* dropbear ends a session with "[pid] Dec 05 05:26:05 Exit (root) from
     * <ip:port>: Error: <reason>" or "Exit before auth": the session ending
     * is not a failure of the box. */
    if (ci_find(line, "exit (") != NULL || ci_find(line, "exit before auth") != NULL) {
        return "info";
    }
    for (int i = 0; counted[i] != NULL; i++) {
        for (p = ci_find(line, counted[i]); p != NULL; p = ci_find(p + 1, counted[i])) {
            if (!zero_counter(p)) {
                return "warn";
            }
        }
    }
    for (int i = 0; words[i] != NULL; i++) {
        if (ci_find(line, words[i]) != NULL) {
            return "warn";
        }
    }
    /* "exit 2:" - a helper's status in its parent's line. */
    for (p = ci_find(line, "exit "); p != NULL; p = ci_find(p + 1, "exit ")) {
        p += 5;
        if (isdigit((unsigned char)*p) && !(p[0] == '0' && !isdigit((unsigned char)p[1]))) {
            return "warn";
        }
    }
    return "info";
}

/* --- the incident ledger's intake ------------------------------------------ */

static void intake_field(char *out, size_t outsz, const char *src)
{
    size_t j = 0;

    for (const char *p = src != NULL ? src : ""; *p != '\0' && j + 1 < outsz; p++) {
        out[j++] = (*p == '\t' || *p == '\n' || *p == '\r') ? ' ' : *p;
    }
    out[j] = '\0';
}

int lg_incident_intake(const char *path, const char *severity, const char *category,
                       const char *component, unsigned long long duration_ms,
                       const char *evidence_ref, const char *detail)
{
    char line[640];
    char f_component[96];
    char f_evidence[160];
    char f_detail[256];
    int len;
    int fd;

    if (path == NULL || path[0] == '\0' || severity == NULL || category == NULL ||
        component == NULL || component[0] == '\0') {
        return -1;
    }
    intake_field(f_component, sizeof(f_component), component);
    intake_field(f_evidence, sizeof(f_evidence), evidence_ref);
    intake_field(f_detail, sizeof(f_detail), detail);
    len = snprintf(line, sizeof(line), "%s\t%s\t%s\t%llu\t%s\t%s\n", severity, category,
                   f_component, duration_ms, f_evidence, f_detail);
    if (len < 0 || (size_t)len >= sizeof(line)) {
        return -1;
    }
    /* Best effort and deliberately silent: a failure to report a crash must
     * not turn into another crash report. */
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        return -1;
    }
    if (lg_write_all(fd, line, (size_t)len) != 0) {
        (void)close(fd);
        return -1;
    }
    return close(fd);
}

int lg_parse_int(const char *text, int base, int *out)
{
    char *end = NULL;
    long v;

    if (text == NULL || out == NULL || *text == '\0' ||
        (base != 0 && (base < 2 || base > 36))) {
        return -1;
    }
    errno = 0;
    v = strtol(text, &end, base);
    if (errno != 0 || end == text || *end != '\0' || v < INT_MIN || v > INT_MAX) {
        return -1;
    }
    *out = (int)v;
    return 0;
}

int lg_parse_int_prefix(const char *text, int *out)
{
    char *end = NULL;
    long v;

    if (text == NULL || out == NULL) {
        return -1;
    }
    while (*text == ' ' || *text == '\t') {
        text++;
    }
    if (*text == '\0') {
        return -1;
    }
    errno = 0;
    v = strtol(text, &end, 10);
    if (errno != 0 || end == text || v < INT_MIN || v > INT_MAX) {
        return -1;
    }
    *out = (int)v;
    return 0;
}
