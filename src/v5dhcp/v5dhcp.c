/* v5dhcp - V5 DHCP/DNS config owner.
 *
 * Renders dnsmasq.conf from the declarative model, validates it with
 * "dnsmasq --test" when the binary is available, writes it atomically and
 * optionally asks a running dnsmasq to reload (SIGHUP). Process supervision
 * belongs to v5super, not v5dhcp. Original code, MIT.
 */
#define _GNU_SOURCE
#include "dhcpgen.h"
#include "netjson.h"
#include "lg_util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define V5DHCP_VERSION "0.1.0"
#define OUT_MAX 32768
#define TIMEOUT_MS 8000

static char g_config_path[256] = "/etc/v5/net/dhcp.json";
static char g_out_path[256] = "/data/v5/dnsmasq.conf";
static char g_dnsmasq_override[256] = "";
static char g_reload_pid[256] = "";

static long long now_ms_ll(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int run_capture(char *const argv[], char *out, size_t outsz, char *err, size_t errsz,
                       int timeout_ms, int *exit_code)
{
    int outp[2], errp[2];
    pid_t pid;
    size_t outlen = 0, errlen = 0;
    long long deadline;
    int status = 0;
    int killed = 0;

    out[0] = '\0';
    err[0] = '\0';
    *exit_code = -1;
    if (pipe(outp) != 0 || pipe(errp) != 0) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(outp[0]);
        close(outp[1]);
        close(errp[0]);
        close(errp[1]);
        return -1;
    }
    if (pid == 0) {
        (void)setsid();
        dup2(outp[1], STDOUT_FILENO);
        dup2(errp[1], STDERR_FILENO);
        close(outp[0]);
        close(outp[1]);
        close(errp[0]);
        close(errp[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(outp[1]);
    close(errp[1]);
    (void)fcntl(outp[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(errp[0], F_SETFL, O_NONBLOCK);
    deadline = now_ms_ll() + timeout_ms;
    while (outp[0] >= 0 || errp[0] >= 0) {
        struct pollfd fds[2];
        int nfds = 0;
        if (outp[0] >= 0) {
            fds[nfds].fd = outp[0];
            fds[nfds].events = POLLIN;
            nfds++;
        }
        if (errp[0] >= 0) {
            fds[nfds].fd = errp[0];
            fds[nfds].events = POLLIN;
            nfds++;
        }
        if (poll(fds, (nfds_t)nfds, 100) < 0 && errno != EINTR) {
            break;
        }
        if (!killed && now_ms_ll() > deadline) {
            kill(pid, SIGKILL);
            killed = 1;
        }
        for (int i = 0; i < nfds; i++) {
            if (fds[i].revents & (POLLIN | POLLHUP)) {
                char tmp[2048];
                ssize_t n = read(fds[i].fd, tmp, sizeof(tmp));
                if (n > 0) {
                    if (fds[i].fd == outp[0] && outlen + 1 < outsz) {
                        size_t room = outsz - outlen - 1;
                        size_t take = (size_t)n < room ? (size_t)n : room;
                        memcpy(out + outlen, tmp, take);
                        outlen += take;
                        out[outlen] = '\0';
                    } else if (fds[i].fd == errp[0] && errlen + 1 < errsz) {
                        size_t room = errsz - errlen - 1;
                        size_t take = (size_t)n < room ? (size_t)n : room;
                        memcpy(err + errlen, tmp, take);
                        errlen += take;
                        err[errlen] = '\0';
                    }
                } else if (n == 0) {
                    close(fds[i].fd);
                    if (fds[i].fd == outp[0]) {
                        outp[0] = -1;
                    } else {
                        errp[0] = -1;
                    }
                }
            }
        }
    }
    if (outp[0] >= 0) {
        close(outp[0]);
    }
    if (errp[0] >= 0) {
        close(errp[0]);
    }
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    if (WIFEXITED(status)) {
        *exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        *exit_code = 128 + WTERMSIG(status);
    }
    return 0;
}

static const char *dnsmasq_path(const struct dhcp_model *m)
{
    return g_dnsmasq_override[0] != '\0' ? g_dnsmasq_override : m->dnsmasq_path;
}

static int dnsmasq_present(const char *path, char *version, size_t version_sz, char *detail,
                           size_t detail_sz)
{
    char *argv[3];
    char err[512];
    int code = -1;
    char out[512];

    argv[0] = (char *)path;
    argv[1] = (char *)"--version";
    argv[2] = NULL;
    if (run_capture(argv, out, sizeof(out), err, sizeof(err), 5000, &code) != 0) {
        snprintf(detail, detail_sz, "cannot execute %s", path);
        return 0;
    }
    if (code != 0) {
        snprintf(detail, detail_sz, "%.200s", err[0] != '\0' ? err : "exit != 0");
        return 0;
    }
    {
        char *nl = strchr(out, '\n');
        if (nl != NULL) {
            *nl = '\0';
        }
    }
    snprintf(version, version_sz, "%.200s", out);
    return 1;
}

static int write_atomic(const char *path, const char *data, char *err, size_t errsz)
{
    char dir[256];
    char tmp[300];
    const char *slash = strrchr(path, '/');
    size_t n;
    int fd;

    if (slash == NULL) {
        snprintf(err, errsz, "%s: needs an absolute path", path);
        return -1;
    }
    n = (size_t)(slash - path);
    if (n >= sizeof(dir)) {
        snprintf(err, errsz, "path too long");
        return -1;
    }
    memcpy(dir, path, n);
    dir[n] = '\0';
    if (lg_mkdir_p(dir, 0755) != 0) {
        snprintf(err, errsz, "%s: %s", dir, strerror(errno));
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        snprintf(err, errsz, "%s: %s", tmp, strerror(errno));
        return -1;
    }
    if (lg_write_all(fd, data, strlen(data)) != 0 || fsync(fd) != 0) {
        snprintf(err, errsz, "write %s: %s", tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, path) != 0) {
        snprintf(err, errsz, "rename %s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int dnsmasq_test(const char *path, const char *conf, char *detail, size_t detail_sz)
{
    char *argv[4];
    char out[4096];
    char err[2048];
    char conftok[320];
    int code = -1;

    snprintf(conftok, sizeof(conftok), "--conf-file=%.280s", conf);
    argv[0] = (char *)path;
    argv[1] = (char *)"--test";
    argv[2] = conftok;
    argv[3] = NULL;
    if (run_capture(argv, out, sizeof(out), err, sizeof(err), TIMEOUT_MS, &code) != 0) {
        snprintf(detail, detail_sz, "cannot execute %s", path);
        return -1;
    }
    if (code != 0) {
        snprintf(detail, detail_sz, "%.600s", err[0] != '\0' ? err : out);
        return -1;
    }
    snprintf(detail, detail_sz, "%.400s", out[0] != '\0' ? out : err);
    return 0;
}

static int reload_running(const char *pid_path, char *detail, size_t detail_sz)
{
    FILE *fp;
    long pid = 0;
    if (pid_path[0] == '\0') {
        snprintf(detail, detail_sz, "no reload requested");
        return 0;
    }
    fp = fopen(pid_path, "r");
    if (fp == NULL) {
        snprintf(detail, detail_sz, "%.100s: not running", pid_path);
        return 1;
    }
    if (fscanf(fp, "%ld", &pid) != 1 || pid <= 0) {
        fclose(fp);
        snprintf(detail, detail_sz, "%.100s: unreadable pid", pid_path);
        return 1;
    }
    fclose(fp);
    if (kill((pid_t)pid, SIGHUP) != 0) {
        snprintf(detail, detail_sz, "kill(%ld, SIGHUP): %s", pid, strerror(errno));
        return 1;
    }
    snprintf(detail, detail_sz, "SIGHUP sent to %ld", pid);
    return 0;
}

static int status_json(const struct dhcp_model *m, int present, const char *version,
                       const char *version_detail, const char *conf_path, int conf_present,
                       int tested, const char *test_detail, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.dhcp.status.v1") != 0 ||
        jb_kv_str(&b, "version", V5DHCP_VERSION) != 0 ||
        jb_kv_str(&b, "dnsmasq", dnsmasq_path(m)) != 0 ||
        jb_kv_bool(&b, "dnsmasq_present", present) != 0 ||
        jb_kv_str(&b, "dnsmasq_version", present ? version : version_detail) != 0 ||
        jb_kv_str(&b, "config", conf_path) != 0 ||
        jb_kv_bool(&b, "config_present", conf_present) != 0 ||
        jb_kv_bool(&b, "conformant", tested) != 0 ||
        jb_kv_str(&b, "test", test_detail != NULL ? test_detail : "") != 0 ||
        jb_kv_int(&b, "pools", (long long)m->npools) != 0 ||
        jb_kv_int(&b, "static_leases", (long long)m->nleases) != 0 ||
        jb_kv_int(&b, "upstream", (long long)m->nupstream) != 0 ||
        jb_kv_bool(&b, "all_servers", m->all_servers) != 0 ||
        jb_kv_str(&b, "blocker", present ? "" : "dnsmasq-binary-missing") != 0 ||
        jb_obj_end(&b) != 0 ||
        jb_lit(&b, "\n") != 0) {
        rc = -1;
    }
    if (rc == 0) {
        if (strlen(jb_cstr(&b)) + 1 > outsz) {
            rc = -1;
        } else {
            snprintf(out, outsz, "%s", jb_cstr(&b));
        }
    }
    jb_free(&b);
    return rc;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s <command> [options]\n"
            "commands:\n"
            "  check     parse and validate the model\n"
            "  render    print the generated dnsmasq.conf\n"
            "  test      validate the rendered config with dnsmasq --test\n"
            "  apply     write the config atomically, test it, optionally SIGHUP\n"
            "  status    dnsmasq presence, config presence, syntax verdict, pool summary\n"
            "  version   print version\n"
            "options:\n"
            "  --config PATH    DHCP model (default /etc/v5/net/dhcp.json)\n"
            "  --out PATH       generated config (default /data/v5/dnsmasq.conf)\n"
            "  --dnsmasq PATH   dnsmasq binary override\n"
            "  --reload-pid P   pid file to SIGHUP after a successful apply\n",
            argv0);
}

int main(int argc, char **argv)
{
    const char *command = "check";
    int argi = 1;
    struct dhcp_model m;
    char *rendered = NULL;
    char *status = NULL;
    char err[512];
    char version[256] = "";
    char version_detail[512] = "";
    char test_detail[1024] = "";
    int present = 0;
    int tested = 0;

    if (argc > 1 && argv[1][0] != '-') {
        command = argv[1];
        argi = 2;
    }
    for (int i = argi; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            snprintf(g_config_path, sizeof(g_config_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            snprintf(g_out_path, sizeof(g_out_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--dnsmasq") == 0 && i + 1 < argc) {
            snprintf(g_dnsmasq_override, sizeof(g_dnsmasq_override), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--reload-pid") == 0 && i + 1 < argc) {
            snprintf(g_reload_pid, sizeof(g_reload_pid), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5dhcp: unknown option %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }
    if (strcmp(command, "version") == 0) {
        printf("v5dhcp %s\n", V5DHCP_VERSION);
        return 0;
    }
    if (strcmp(command, "help") == 0) {
        usage(argv[0]);
        return 0;
    }
    if (dhcp_parse_file(&m, g_config_path) != 0) {
        fprintf(stderr, "v5dhcp: %s\n", m.err);
        if (strcmp(command, "check") == 0) {
            printf("{\"schema\":\"v5.dhcp.check.v1\",\"ok\":false,\"error\":\"%.400s\"}\n", m.err);
        }
        return 2;
    }
    if (strcmp(command, "check") == 0) {
        char model_json[4096];
        if (dhcp_model_json(&m, model_json, sizeof(model_json)) != 0) {
            return 1;
        }
        fputs(model_json, stdout);
        return 0;
    }
    rendered = malloc(DHCP_RENDER_MAX);
    status = malloc(8192);
    if (rendered == NULL || status == NULL) {
        free(rendered);
        free(status);
        return 1;
    }
    if (dhcp_render(&m, rendered, DHCP_RENDER_MAX) != 0) {
        fprintf(stderr, "v5dhcp: config too large\n");
        free(rendered);
        free(status);
        return 1;
    }
    if (strcmp(command, "render") == 0) {
        fputs(rendered, stdout);
        free(rendered);
        free(status);
        return 0;
    }
    present = dnsmasq_present(dnsmasq_path(&m), version, sizeof(version), version_detail,
                              sizeof(version_detail));
    if (strcmp(command, "status") == 0) {
        int conf_present = access(g_out_path, R_OK) == 0;
        int tested = 0;
        /* The verdict is about the file the daemon loads, so test it where it
         * lies and write nothing; `test` is the verdict on the model. Without
         * this a healthy box reported conformant=false, which reads exactly
         * like a broken config. */
        if (conf_present) {
            tested = dnsmasq_test(dnsmasq_path(&m), g_out_path, test_detail,
                                  sizeof(test_detail)) == 0;
        } else {
            snprintf(test_detail, sizeof(test_detail),
                     "%s not present; nothing to test", g_out_path);
        }
        if (status_json(&m, present, version, version_detail, g_out_path, conf_present,
                        tested, test_detail, status, 8192) != 0) {
            free(rendered);
            free(status);
            return 1;
        }
        fputs(status, stdout);
        free(rendered);
        free(status);
        return present ? 0 : 3;
    }
    if (strcmp(command, "test") == 0 || strcmp(command, "apply") == 0) {
        int applied = 0;
        char reload_detail[384] = "";

        /* dnsmasq --test refuses a missing conf-dir; create it like the runtime would. */
        (void)lg_mkdir_p(m.conf_dir, 0755);
        if (!present) {
            /* Without dnsmasq, still write the config on apply but report the blocker. */
            if (strcmp(command, "apply") == 0) {
                if (write_atomic(g_out_path, rendered, err, sizeof(err)) == 0) {
                    applied = 1;
                }
            }
            if (status_json(&m, 0, version, version_detail, g_out_path,
                            access(g_out_path, R_OK) == 0, 0,
                            "dnsmasq not available; skipped --test", status, 8192) != 0) {
                free(rendered);
                free(status);
                return 1;
            }
            fputs(status, stdout);
            free(rendered);
            free(status);
            return 3;
        }
        if (write_atomic(g_out_path, rendered, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5dhcp: %s\n", err);
            free(rendered);
            free(status);
            return 1;
        }
        tested = dnsmasq_test(dnsmasq_path(&m), g_out_path, test_detail, sizeof(test_detail)) == 0;
        if (strcmp(command, "apply") == 0 && tested) {
            applied = 1;
            (void)reload_running(g_reload_pid, reload_detail, sizeof(reload_detail));
        }
        if (status_json(&m, 1, version, version_detail, g_out_path, 1, tested, test_detail,
                        status, 8192) != 0) {
            free(rendered);
            free(status);
            return 1;
        }
        fputs(status, stdout);
        free(rendered);
        free(status);
        if (!tested) {
            return 1;
        }
        if (strcmp(command, "test") == 0) {
            return 0;
        }
        return applied ? 0 : 1;
    }
    fprintf(stderr, "v5dhcp: unknown command %s\n", command);
    usage(argv[0]);
    free(rendered);
    free(status);
    return 2;
}
