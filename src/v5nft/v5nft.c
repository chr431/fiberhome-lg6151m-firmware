/* v5nft - V5 nftables owner.
 *
 * Renders the declarative model into an nftables ruleset and installs it as
 * one atomic nft(8) transaction. The nft binary is the only practical path
 * for a musl-static build: libnftables is not vendored into V5, and the
 * kernel ABI for nftables is unstable to hand-roll. v5nft therefore wraps
 * nft(8) with a fixed argv (never a shell) and documents the dependency.
 * Original code, MIT.
 */
#define _GNU_SOURCE
#include "nftmodel.h"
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

#define V5NFT_VERSION "0.1.0"
#define NFT_OUT_MAX 65536
#define NFT_TIMEOUT_MS 10000

/* The model the image installs. It was "/etc/v5/nft.json" - a path nothing
 * ships - which stayed invisible while S35lan and v5fw passed --config
 * explicitly; the GUI is the first caller that relies on the default, and it
 * found the file missing on the box (2026-11-19). */
static char g_config_path[256] = "/etc/v5/net/nft.json";
static char g_portmap_path[256] = "/data/v5/etc/portmap.json";
static char g_net_path[256] = "/etc/v5/net/net.json";
static char g_ruleset_path[256] = "/data/v5/run/nft-ruleset.nft";
static char g_nft_override[256] = "";

static long long now_ms_ll(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Run argv (no shell) capturing stdout and stderr with a deadline. */
static int run_capture(char *const argv[], char *out, size_t outsz, char *err, size_t errsz,
                       int timeout_ms, int *exit_code)
{
    int outp[2], errp[2];
    pid_t pid;
    size_t outlen = 0, errlen = 0;
    long long deadline;
    int status = 0;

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
    for (;;) {
        struct pollfd fds[2];
        int nfds = 0;
        int prc;
        int done = 0;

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
        if (nfds == 0) {
            break;
        }
        prc = poll(fds, (nfds_t)nfds, 100);
        if (prc < 0 && errno != EINTR) {
            break;
        }
        if (now_ms_ll() > deadline) {
            kill(pid, SIGKILL);
            done = 1;
        }
        for (int i = 0; i < nfds; i++) {
            if (fds[i].revents & (POLLIN | POLLHUP)) {
                char tmp[4096];
                ssize_t n = read(fds[i].fd, tmp, sizeof(tmp));
                if (n > 0) {
                    if (fds[i].fd == outp[0]) {
                        size_t room = outsz - outlen - 1;
                        size_t take = (size_t)n < room ? (size_t)n : room;
                        memcpy(out + outlen, tmp, take);
                        outlen += take;
                        out[outlen] = '\0';
                    } else {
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
        if (done) {
            break;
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

static const char *model_nft_path(const struct nft_model *m)
{
    if (g_nft_override[0] != '\0') {
        return g_nft_override;
    }
    return m->nft_path;
}

static int nft_version(const char *nft, char *out, size_t outsz, int *present)
{
    char *argv[3];
    char err[512];
    int code = -1;
    int rc;

    argv[0] = (char *)nft;
    argv[1] = (char *)"--version";
    argv[2] = NULL;
    *present = 0;
    rc = run_capture(argv, out, outsz, err, sizeof(err), 5000, &code);
    if (rc != 0) {
        if (outsz > 0) {
            out[0] = '\0';
        }
        return -1;
    }
    if (code == 0) {
        *present = 1;
        char *nl = strchr(out, '\n');
        if (nl != NULL) {
            *nl = '\0';
        }
        return 0;
    }
    if (err[0] != '\0') {
        char *nl = strchr(err, '\n');
        if (nl != NULL) {
            *nl = '\0';
        }
        snprintf(out, outsz, "%.200s", err);
    } else {
        snprintf(out, outsz, "exit %d", code);
    }
    return -1;
}

/* List the model table; returns 1 when present, 0 when absent, -1 on error. */
static int nft_list_table(const char *nft, const struct nft_model *m, struct nft_actual *actual,
                          char *err, size_t errsz)
{
    char *argv[6];
    char out[NFT_OUT_MAX];
    char errbuf[1024];
    int code = -1;
    int rc;

    argv[0] = (char *)nft;
    argv[1] = (char *)"list";
    argv[2] = (char *)"table";
    argv[3] = (char *)m->family;
    argv[4] = (char *)m->table;
    argv[5] = NULL;
    rc = run_capture(argv, out, sizeof(out), errbuf, sizeof(errbuf), NFT_TIMEOUT_MS, &code);
    if (rc != 0) {
        snprintf(err, errsz, "cannot run %s", nft);
        return -1;
    }
    if (code != 0) {
        if (strstr(errbuf, "No such file or directory") != NULL ||
            strstr(errbuf, "does not exist") != NULL) {
            memset(actual, 0, sizeof(*actual));
            return 0;
        }
        snprintf(err, errsz, "nft list table: %.300s", errbuf[0] != '\0' ? errbuf : "failed");
        return -1;
    }
    nft_actual_parse(out, strlen(out), actual);
    if (!actual->found) {
        snprintf(err, errsz, "nft list table output not understood");
        return -1;
    }
    return 1;
}

static int write_ruleset(const struct nft_model *m, int table_present, char *err, size_t errsz)
{
    char rendered[NFT_RENDER_MAX];
    char *buf;
    size_t len;
    int fd;

    if (nft_render(m, rendered, sizeof(rendered)) != 0) {
        snprintf(err, errsz, "ruleset does not fit in %d bytes", NFT_RENDER_MAX);
        return -1;
    }
    len = strlen(rendered) + 128;
    buf = malloc(len);
    if (buf == NULL) {
        snprintf(err, errsz, "out of memory");
        return -1;
    }
    if (table_present) {
        snprintf(buf, len, "delete table %s %s\n%s", m->family, m->table, rendered);
    } else {
        snprintf(buf, len, "%s", rendered);
    }
    {
        char dir[256];
        char *slash = strrchr(g_ruleset_path, '/');
        if (slash != NULL) {
            size_t n = (size_t)(slash - g_ruleset_path);
            if (n >= sizeof(dir)) {
                n = sizeof(dir) - 1;
            }
            memcpy(dir, g_ruleset_path, n);
            dir[n] = '\0';
            (void)lg_mkdir_p(dir, 0755);
        }
    }
    fd = open(g_ruleset_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
    if (fd < 0) {
        snprintf(err, errsz, "%s: %s", g_ruleset_path, strerror(errno));
        free(buf);
        return -1;
    }
    if (lg_write_all(fd, buf, strlen(buf)) != 0) {
        snprintf(err, errsz, "write %s: %s", g_ruleset_path, strerror(errno));
        close(fd);
        free(buf);
        return -1;
    }
    if (fsync(fd) != 0) {
        snprintf(err, errsz, "fsync %s: %s", g_ruleset_path, strerror(errno));
        close(fd);
        free(buf);
        return -1;
    }
    close(fd);
    free(buf);
    return 0;
}

static int nft_apply_file(const char *nft, char *err, size_t errsz)
{
    char *argv[4];
    char out[NFT_OUT_MAX];
    char errbuf[2048];
    int code = -1;
    int rc;

    argv[0] = (char *)nft;
    argv[1] = (char *)"-f";
    argv[2] = g_ruleset_path;
    argv[3] = NULL;
    rc = run_capture(argv, out, sizeof(out), errbuf, sizeof(errbuf), NFT_TIMEOUT_MS, &code);
    if (rc != 0) {
        snprintf(err, errsz, "cannot run %s", nft);
        return -1;
    }
    if (code != 0) {
        snprintf(err, errsz, "nft -f: %.400s", errbuf[0] != '\0' ? errbuf : "failed");
        return -1;
    }
    return 0;
}

static int status_json(const struct nft_model *m, int nft_present, const char *version,
                       const char *version_err, int table_present, const struct nft_diff *diff,
                       int applied, const char *error, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.nft.status.v1") != 0 ||
        jb_kv_str(&b, "version", V5NFT_VERSION) != 0 ||
        jb_kv_str(&b, "nft", model_nft_path(m)) != 0 ||
        jb_kv_bool(&b, "nft_present", nft_present) != 0 ||
        jb_kv_str(&b, "nft_version", nft_present ? version : version_err) != 0 ||
        jb_kv_str(&b, "table", m->table) != 0 ||
        jb_kv_str(&b, "family", m->family) != 0 ||
        jb_kv_bool(&b, "table_present", table_present) != 0 ||
        jb_kv_bool(&b, "applied", applied) != 0) {
        rc = -1;
    }
    if (rc == 0 && diff != NULL) {
        if (jb_key(&b, "diff") == 0 && jb_obj(&b) == 0) {
            if (jb_kv_bool(&b, "converged", diff->converged) != 0 ||
                jb_kv_int(&b, "rules_added", (long long)diff->nrules_added) != 0 ||
                jb_kv_int(&b, "rules_missing", (long long)diff->nrules_missing) != 0 ||
                jb_kv_int(&b, "chains_missing", (long long)diff->nchains_missing) != 0 ||
                jb_kv_int(&b, "chains_extra", (long long)diff->nchains_extra) != 0 ||
                jb_kv_int(&b, "policy_changed", (long long)diff->npolicy_changed) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
            }
        }
    }
    if (rc == 0 && error != NULL && error[0] != '\0' && jb_kv_str(&b, "error", error) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_kv_str(&b, "blocker", nft_present ? "" : "nft-binary-missing") != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_obj_end(&b) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_lit(&b, "\n") != 0) {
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
            "  check     parse and validate the model (no nft needed)\n"
            "  render    print the nftables ruleset\n"
            "  diff      compare the model with the running ruleset\n"
            "  apply     install the model as one atomic nft transaction\n"
            "  status    nft presence, table presence and drift summary\n"
            "  version   print version\n"
            "options:\n"
            "  --config PATH   firewall model (default /etc/v5/net/nft.json)\n"
            "  --nft PATH      nft(8) binary override\n"
            "  --portmap PATH  operator forwards overlay (default /data/v5/etc/portmap.json;\n"
            "                  an empty PATH disables it)\n"
            "  --net PATH      net model the overlay is judged against (default\n"
            "                  /etc/v5/net/net.json)\n"
            "  --ruleset PATH  staged ruleset file (default /data/v5/run/nft-ruleset.nft)\n",
            argv0);
}

int main(int argc, char **argv)
{
    const char *command = "check";
    int argi = 1;
    struct nft_model m;
    char err[NFT_ERRLEN];
    char version[256] = "";
    char version_err[512] = "";
    char *status = malloc(16384);
    int nft_present = 0;
    int table_present = 0;
    int rc = 1;

    if (argc > 1 && argv[1][0] != '-') {
        command = argv[1];
        argi = 2;
    }
    for (int i = argi; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            snprintf(g_config_path, sizeof(g_config_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--nft") == 0 && i + 1 < argc) {
            snprintf(g_nft_override, sizeof(g_nft_override), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--portmap") == 0 && i + 1 < argc) {
            /* "" means "no overlay": the lab proof installs a throwaway model
             * without letting the operator's rows ride along. */
            snprintf(g_portmap_path, sizeof(g_portmap_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--net") == 0 && i + 1 < argc) {
            snprintf(g_net_path, sizeof(g_net_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--ruleset") == 0 && i + 1 < argc) {
            snprintf(g_ruleset_path, sizeof(g_ruleset_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            free(status);
            return 0;
        } else {
            fprintf(stderr, "v5nft: unknown option %s\n", argv[i]);
            usage(argv[0]);
            free(status);
            return 2;
        }
    }
    if (status == NULL) {
        return 1;
    }
    if (strcmp(command, "version") == 0) {
        printf("v5nft %s\n", V5NFT_VERSION);
        free(status);
        return 0;
    }
    if (strcmp(command, "help") == 0) {
        usage(argv[0]);
        free(status);
        return 0;
    }
    if (nft_parse_file(&m, g_config_path) != 0) {
        fprintf(stderr, "v5nft: %s\n", m.err);
        if (strcmp(command, "check") == 0) {
            printf("{\"schema\":\"v5.nft.check.v1\",\"ok\":false,\"error\":\"%.400s\"}\n", m.err);
        }
        free(status);
        return 2;
    }
    /* The operator's overlay is runtime data: the tracked model never carries
     * a forward (docs/archive/reference/port-forwards.md decision 1), so every command that renders or
     * judges the ruleset has to merge the same file - including the ones v5fw
     * and S35lan run, or a reconcile would delete the operator's rows. */
    if (g_portmap_path[0] != '\0' && access(g_portmap_path, R_OK) == 0) {
        if (nft_parse_portmap(&m, g_portmap_path, g_net_path) != 0) {
            fprintf(stderr, "v5nft: %s\n", m.err);
            if (strcmp(command, "check") == 0) {
                printf("{\"schema\":\"v5.nft.check.v1\",\"ok\":false,\"error\":\"%.400s\"}\n",
                       m.err);
            }
            free(status);
            return 2;
        }
    }
    if (strcmp(command, "check") == 0) {
        char model_json[2048];
        if (nft_model_json(&m, model_json, sizeof(model_json)) != 0) {
            free(status);
            return 1;
        }
        fputs(model_json, stdout);
        free(status);
        return 0;
    }
    if (strcmp(command, "render") == 0) {
        char *rendered = malloc(NFT_RENDER_MAX);
        if (rendered == NULL) {
            free(status);
            return 1;
        }
        if (nft_render(&m, rendered, NFT_RENDER_MAX) != 0) {
            fprintf(stderr, "v5nft: ruleset too large\n");
            free(rendered);
            free(status);
            return 1;
        }
        fputs(rendered, stdout);
        free(rendered);
        free(status);
        return 0;
    }

    /* Everything below needs nft(8). */
    {
        const char *nft = model_nft_path(&m);
        char verr[512];
        if (nft_version(nft, version, sizeof(version), &nft_present) != 0 || !nft_present) {
            snprintf(version_err, sizeof(version_err), "%.200s", version);
            (void)verr;
            if (status_json(&m, 0, version, version_err, 0, NULL, 0,
                            "nft binary not found; stage it under /data/v5/stage and pass --nft",
                            status, 16384) != 0) {
                free(status);
                return 1;
            }
            fputs(status, stdout);
            free(status);
            return 3;
        }
    }

    if (strcmp(command, "status") == 0 || strcmp(command, "diff") == 0 ||
        strcmp(command, "apply") == 0) {
        const char *nft = model_nft_path(&m);
        struct nft_actual actual;
        struct nft_diff diff;
        int present;
        int applied = 0;
        char error[512] = "";

        present = nft_list_table(nft, &m, &actual, err, sizeof(err));
        if (present < 0) {
            fprintf(stderr, "v5nft: %s\n", err);
            free(status);
            return 1;
        }
        table_present = present;
        nft_diff_model(&m, &actual, &diff);
        if (strcmp(command, "apply") == 0) {
            if (write_ruleset(&m, table_present, err, sizeof(err)) != 0) {
                snprintf(error, sizeof(error), "%.300s", err);
            } else if (nft_apply_file(nft, err, sizeof(err)) != 0) {
                snprintf(error, sizeof(error), "%.300s", err);
            } else {
                applied = 1;
            }
            /* Verify by re-reading the kernel table. */
            memset(&actual, 0, sizeof(actual));
            present = nft_list_table(nft, &m, &actual, err, sizeof(err));
            if (present < 0) {
                snprintf(error, sizeof(error), "verify: %.300s", err);
                diff.converged = 0;
            } else {
                table_present = present;
                nft_diff_model(&m, &actual, &diff);
            }
            if (applied && diff.converged && error[0] == '\0') {
                rc = 0;
            } else {
                rc = 1;
            }
        } else {
            rc = diff.converged ? 0 : 1;
        }
        if (strcmp(command, "diff") == 0) {
            char *dj = malloc(8192);
            if (dj != NULL && nft_diff_json(&diff, dj, 8192) == 0) {
                fputs(dj, stdout);
            }
            free(dj);
        } else {
            if (status_json(&m, 1, version, "", table_present, &diff, applied,
                            error[0] != '\0' ? error : NULL, status, 16384) != 0) {
                free(status);
                return 1;
            }
            fputs(status, stdout);
        }
        free(status);
        return rc;
    }
    fprintf(stderr, "v5nft: unknown command %s\n", command);
    usage(argv[0]);
    free(status);
    return 2;
}
