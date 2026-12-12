/* v5probe - do our own listeners answer?
 *
 * The health plane judges what is published; it does not probe, because its
 * loop must never stall on anything but a local read (docs/adr/0018-health-plane.md).
 * So the two liveness claims that need a socket live here, in their own
 * process, on their own clock:
 *
 *   svc.dns_answers   the resolver at 127.0.0.1:53 answers an A query for
 *                     this box's own name (any rcode counts - NXDOMAIN is
 *                     still an answer; a dead process sends nothing)
 *   svc.ssh_banner    a TCP connect to the port S40ssh serves dropbear on
 *                     (127.0.0.1:22 unless the operator moved it, which
 *                     S40ssh publishes in /run/v5/ssh.port) yields an
 *                     SSH-2.0 banner
 *
 * Both facts are published every cycle, so the registry's staleness bound is
 * a real liveness bound: a prober that died reads unknown, and a listener
 * that stopped answering reads down. The story behind the rows is
 * docs/investigations/wedge-2026-11-23.md (open item 3): dnsmasq stopped
 * answering at 02:37:38 on 2026-11-23 and the process row stayed green.
 *
 * The probe does block - that is the point of it being a separate process -
 * and every wait is bounded by --timeout-ms. A probe failure is data, not an
 * error: the daemon never exits because a service is down, and its own death
 * is the supervisor's business.
 *
 * Facts: svc.dns_answers 1/0, svc.ssh_banner 1/0.
 */
#define _GNU_SOURCE
#include "probe_core.h"
#include "lg_ipc.h"
#include "lg_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--dns-host ADDR] [--dns-port N] [--dns-name NAME]\n"
            "          [--ssh-host ADDR] [--ssh-port N] [--ssh-port-file PATH]\n"
            "          [--state-socket PATH]\n"
            "          [--log-socket PATH] [--interval-ms N] [--timeout-ms N]\n"
            "          [--hostapd-dir DIR] [--sys-net DIR] [--gadget-dir DIR]\n"
            "          [--udc-dir DIR] [--once] [--version]\n"
            "  Probes the box's own listeners and its access surfaces, and publishes\n"
            "  svc.dns_answers, svc.ssh_banner, svc.wifi_ap, wifi.clients, wifi.mlo,\n"
            "  usb.gadget and usb.link. --once: one cycle, then exit.\n",
            argv0);
}

struct probe_cfg {
    const char *dns_host;
    const char *ssh_host;
    const char *dns_name;
    const char *state_socket;
    const char *log_socket;
    const char *hostapd_dir;
    const char *sys_net;
    const char *gadget_dir;
    const char *udc_dir;
    /* Where S40ssh publishes the SSH port; NULL once --ssh-port fixes it. */
    const char *ssh_port_file;
    int dns_port;
    int ssh_port;
    unsigned long long interval_ms;
    unsigned long long timeout_ms;
    int once;
};

/* The name to ask for: this box's own host name, which dnsmasq answers from
 * /etc/hosts. A name the resolver would have to forward would make the row
 * claim the WAN's health instead of the resolver's. */
static void default_dns_name(char *out, size_t outsz)
{
    FILE *fp = fopen("/etc/hostname", "r");
    char line[128];

    snprintf(out, outsz, "localhost");
    if (fp == NULL) {
        return;
    }
    if (fgets(line, sizeof(line), fp) != NULL) {
        char *p = line;
        size_t n;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        n = strlen(p);
        while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ' ||
                         p[n - 1] == '\t')) {
            p[--n] = '\0';
        }
        if (n > 0 && outsz > 0) {
            size_t copy = n;
            if (copy >= outsz) {
                copy = outsz - 1;
            }
            memcpy(out, p, copy);
            out[copy] = '\0';
        }
    }
    fclose(fp);
}

/* One DNS exchange. 1 when an answer came back and passed the validator; 0
 * with *note naming the stage that failed. */
static int probe_dns(const struct probe_cfg *cfg, char *note, size_t notesz)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char port_text[8];
    unsigned char query[V5_PROBE_DNS_MAX];
    unsigned char answer[V5_PROBE_DNS_MAX];
    unsigned short id = (unsigned short)(lg_mono_ms() & 0xffff);
    size_t qlen;
    const char *why = "none";
    int fd = -1;
    int ok = 0;

    qlen = v5_probe_dns_query(query, sizeof(query), cfg->dns_name, id);
    if (qlen == 0) {
        snprintf(note, notesz, "name");
        return 0;
    }
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(port_text, sizeof(port_text), "%d", cfg->dns_port);
    if (getaddrinfo(cfg->dns_host, port_text, &hints, &res) != 0 || res == NULL) {
        snprintf(note, notesz, "resolve");
        return 0;
    }
    for (ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, 0);
        if (fd < 0) {
            continue;
        }
        if (sendto(fd, query, qlen, 0, ai->ai_addr, ai->ai_addrlen) == (ssize_t)qlen) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, (int)cfg->timeout_ms) > 0 && (pfd.revents & POLLIN)) {
                ssize_t n = recv(fd, answer, sizeof(answer), 0);
                if (n > 0 && v5_probe_dns_answer(answer, (size_t)n, id, &why) == 0) {
                    ok = 1;
                } else {
                    snprintf(note, notesz, "%s", n <= 0 ? "recv" : why);
                }
            } else {
                snprintf(note, notesz, "timeout");
            }
        } else {
            snprintf(note, notesz, "send");
        }
        close(fd);
        fd = -1;
        if (ok) {
            break;
        }
    }
    freeaddrinfo(res);
    if (!ok && note[0] == '\0') {
        snprintf(note, notesz, "socket");
    }
    if (ok) {
        snprintf(note, notesz, "answered");
    }
    return ok;
}

/* One SSH exchange: connect, read lines up to a bounded buffer, and judge
 * them. 1 when the banner was seen; 0 with *note naming the stage. */
static int probe_ssh(const struct probe_cfg *cfg, char *note, size_t notesz)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char port_text[8];
    char banner[V5_PROBE_SSH_MAX];
    size_t blen = 0;
    const char *why = "none";
    int fd = -1;
    int ok = 0;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port_text, sizeof(port_text), "%d", cfg->ssh_port);
    if (getaddrinfo(cfg->ssh_host, port_text, &hints, &res) != 0 || res == NULL) {
        snprintf(note, notesz, "resolve");
        return 0;
    }
    for (ai = res; ai != NULL && !ok; ai = ai->ai_next) {
        unsigned long long deadline;
        int flags;

        fd = socket(ai->ai_family, ai->ai_socktype, 0);
        if (fd < 0) {
            continue;
        }
        flags = fcntl(fd, F_GETFL, 0);
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
            int err = errno;
            if (err == EINPROGRESS || err == EAGAIN) {
                struct pollfd pfd;
                int soerr = 0;
                socklen_t solen = sizeof(soerr);
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                if (poll(&pfd, 1, (int)cfg->timeout_ms) <= 0 ||
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &solen) != 0 ||
                    soerr != 0) {
                    snprintf(note, notesz, "connect");
                    close(fd);
                    fd = -1;
                    continue;
                }
            } else {
                snprintf(note, notesz, "connect");
                close(fd);
                fd = -1;
                continue;
            }
        }
        deadline = lg_mono_ms() + cfg->timeout_ms;
        while (blen < sizeof(banner) - 1) {
            struct pollfd pfd;
            unsigned long long now = lg_mono_ms();
            int left;
            ssize_t n;

            if (now >= deadline) {
                break;
            }
            left = (int)(deadline - now);
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, left) <= 0) {
                break;
            }
            n = recv(fd, banner + blen, sizeof(banner) - 1 - blen, 0);
            if (n <= 0) {
                break;
            }
            blen += (size_t)n;
            banner[blen] = '\0';
            if (v5_probe_ssh_banner(banner, blen, &why) == 0) {
                ok = 1;
                break;
            }
            /* A complete non-ssh line may be a server notice; keep reading
             * within the same deadline, the buffer bounds the exposure. */
            if (memchr(banner, '\n', blen) == NULL) {
                continue;
            }
        }
        if (blen == 0) {
            snprintf(note, notesz, "no-banner");
        } else if (!ok) {
            snprintf(note, notesz, "%s", why);
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (!ok && note[0] == '\0') {
        snprintf(note, notesz, "socket");
    }
    if (ok) {
        snprintf(note, notesz, "SSH-2.0");
    }
    return ok;
}


/* ---- the access and gadget readers (2026-11-25) ----------------------- */

struct wifi_state {
    int sockets;
    int enabled;
    int clients;
    int mlo;
};

struct usb_state {
    int gadgets;
    int bound;
    int declared;
    int wired;
    int link;
};

/* Join up to three path components, refusing overflow instead of truncating:
 * a silently shortened path would read the wrong file (or none). */
static int path_join3(char *out, size_t outsz, const char *a, const char *b,
                      const char *c)
{
    size_t na = a != NULL ? strlen(a) : 0;
    size_t nb = b != NULL ? strlen(b) : 0;
    size_t nc = c != NULL ? strlen(c) : 0;
    size_t need = na + nb + nc + 4;

    if (need > outsz) {
        return -1;
    }
    if (b == NULL) {
        snprintf(out, outsz, "%s", a);
    } else if (c == NULL) {
        snprintf(out, outsz, "%s/%s", a, b);
    } else {
        snprintf(out, outsz, "%s/%s/%s", a, b, c);
    }
    return 0;
}
/* A whole small file, trimmed; 0 on success. */
static int read_small_file(const char *path, char *out, size_t outsz)
{
    FILE *fp;
    size_t n;

    if (outsz == 0) {
        return -1;
    }
    out[0] = '\0';
    fp = fopen(path, "r");
    if (fp == NULL) {
        return -1;
    }
    if (fgets(out, (int)outsz, fp) == NULL) {
        fclose(fp);
        out[0] = '\0';
        return -1;
    }
    fclose(fp);
    n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return n > 0 ? 0 : -1;
}

/* One hostapd control-interface exchange on a unix datagram socket. Returns
 * the reply length, or -1. Never blocks past |timeout_ms|: control sockets
 * live on /data, and a hostapd that is alive but wedged must read as silent,
 * not as a probe that stopped.
 *
 * The client must bind a path of its own: hostapd replies with sendto() to the
 * sender address, and an unbound datagram socket has none (measured on the
 * host: recvfrom() reports a NULL peer and the reply goes nowhere). hostapd_cli
 * does the same thing. The client socket lives next to the server's, named
 * after this pid, and is removed before returning. */
static ssize_t hostapd_status(const char *path, char *buf, size_t cap,
                              unsigned long long timeout_ms)
{
    struct sockaddr_un sa;
    struct sockaddr_un cli;
    struct pollfd pfd;
    size_t dirlen = 0;
    size_t i;
    int fd;
    ssize_t n;
    const char *cmd = "STATUS";

    for (i = 0; path[i] != '\0'; i++) {
        if (path[i] == '/') {
            dirlen = i;
        }
    }
    if (i >= sizeof(sa.sun_path)) {
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, i + 1);

    memset(&cli, 0, sizeof(cli));
    cli.sun_family = AF_UNIX;
    if (dirlen > 0 && dirlen + 24 < sizeof(cli.sun_path)) {
        memcpy(cli.sun_path, path, dirlen);
        snprintf(cli.sun_path + dirlen, sizeof(cli.sun_path) - dirlen,
                 "/.v5probe.%ld", (long)getpid());
    } else {
        snprintf(cli.sun_path, sizeof(cli.sun_path), "/tmp/.v5probe.%ld",
                 (long)getpid());
    }

    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)unlink(cli.sun_path);
    if (bind(fd, (struct sockaddr *)&cli, sizeof(cli)) != 0) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        (void)unlink(cli.sun_path);
        return -1;
    }
    if (send(fd, cmd, strlen(cmd), 0) != (ssize_t)strlen(cmd)) {
        close(fd);
        (void)unlink(cli.sun_path);
        return -1;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, (int)timeout_ms) <= 0 || !(pfd.revents & POLLIN)) {
        close(fd);
        (void)unlink(cli.sun_path);
        return -1;
    }
    n = recv(fd, buf, cap - 1, 0);
    close(fd);
    (void)unlink(cli.sun_path);
    if (n <= 0) {
        return -1;
    }
    buf[n] = '\0';
    return n;
}

static void probe_wifi(const struct probe_cfg *cfg, struct wifi_state *w)
{
    DIR *dir;
    struct dirent *de;
    char path[512];
    char netdev[512];

    memset(w, 0, sizeof(*w));
    if (path_join3(netdev, sizeof(netdev), cfg->sys_net, "ap-mld0", NULL) == 0) {
        w->mlo = access(netdev, F_OK) == 0 ? 1 : 0;
    }
    dir = opendir(cfg->hostapd_dir);
    if (dir == NULL) {
        return;
    }
    while ((de = readdir(dir)) != NULL) {
        char reply[2048];
        ssize_t got;
        int sta = 0;
        const char *why = "none";

        if (de->d_name[0] == '.') {
            continue;
        }
        /* Only a BSS that has a netdev right now is this box's AP. A killed
         * hostapd leaves its control socket behind on /data, and a probe that
         * counted those would read a healthy AP as silent (measured
         * 2026-11-25: three ap-mld0 sockets outlived a failed MLD attempt).
         * An MLD's link sockets have no netdev of their own; the MLD's own
         * ap-mld0 is the one that is judged. */
        if (path_join3(netdev, sizeof(netdev), cfg->sys_net, de->d_name, NULL) != 0 ||
            access(netdev, F_OK) != 0) {
            continue;
        }
        if (path_join3(path, sizeof(path), cfg->hostapd_dir, de->d_name, NULL) != 0) {
            continue;
        }
        got = hostapd_status(path, reply, sizeof(reply), cfg->timeout_ms);
        if (got < 0) {
            /* A socket file with nobody behind it is still a BSS this box
             * configured: it counts as found and not answering. */
            if (access(path, F_OK) == 0) {
                w->sockets++;
            }
            continue;
        }
        w->sockets++;
        if (v5_probe_hostapd_status(reply, (size_t)got, &sta, &why) == 0) {
            w->enabled++;
            w->clients += sta;
        }
    }
    closedir(dir);
}

static void probe_usb(const struct probe_cfg *cfg, struct usb_state *u)
{
    DIR *gdir;
    struct dirent *gde;
    char path[512];

    memset(u, 0, sizeof(*u));
    gdir = opendir(cfg->gadget_dir);
    if (gdir == NULL) {
        return;
    }
    while ((gde = readdir(gdir)) != NULL) {
        DIR *fdir;
        struct dirent *fde;
        char udc[128];
        char funcs[512];

        if (gde->d_name[0] == '.') {
            continue;
        }
        u->gadgets++;
        if (path_join3(path, sizeof(path), cfg->gadget_dir, gde->d_name, "UDC") == 0 &&
            read_small_file(path, udc, sizeof(udc)) == 0) {
            u->bound++;
        }
        if (path_join3(funcs, sizeof(funcs), cfg->gadget_dir, gde->d_name, "functions") != 0) {
            continue;
        }
        fdir = opendir(funcs);
        if (fdir == NULL) {
            continue;
        }
        while ((fde = readdir(fdir)) != NULL) {
            char ifname[64];
            char netdev[512];

            if (fde->d_name[0] == '.') {
                continue;
            }
            u->declared++;
            if (path_join3(path, sizeof(path), funcs, fde->d_name, "ifname") != 0 ||
                read_small_file(path, ifname, sizeof(ifname)) != 0) {
                continue;
            }
            if (path_join3(netdev, sizeof(netdev), cfg->sys_net, ifname, NULL) == 0 &&
                access(netdev, F_OK) == 0) {
                u->wired++;
            }
        }
        closedir(fdir);
    }
    closedir(gdir);

    {
        DIR *udir = opendir(cfg->udc_dir);
        struct dirent *ude;

        if (udir != NULL) {
            while ((ude = readdir(udir)) != NULL) {
                char state[64];

                if (ude->d_name[0] == '.') {
                    continue;
                }
                if (path_join3(path, sizeof(path), cfg->udc_dir, ude->d_name, "state") != 0) {
                    continue;
                }
                if (read_small_file(path, state, sizeof(state)) == 0 &&
                    strcmp(state, "configured") == 0) {
                    u->link = 1;
                }
            }
            closedir(udir);
        }
    }
}
static void publish(const struct probe_cfg *cfg, int dns_ok, int ssh_ok,
                     const struct wifi_state *w, int ap_ok, const struct usb_state *u,
                     int gadget_ok)
{
    const char *keys[7];
    const char *vals[7];
    char clients[16];
    char mlo[4];
    char gadget[4];
    char link[4];

    if (cfg->state_socket == NULL || cfg->state_socket[0] == '\0') {
        return;
    }
    snprintf(clients, sizeof(clients), "%d", w->clients);
    snprintf(mlo, sizeof(mlo), "%d", w->mlo);
    snprintf(gadget, sizeof(gadget), "%d", gadget_ok);
    snprintf(link, sizeof(link), "%d", u->link);
    keys[0] = V5_PROBE_DNS_FACT;
    vals[0] = dns_ok ? "1" : "0";
    keys[1] = V5_PROBE_SSH_FACT;
    vals[1] = ssh_ok ? "1" : "0";
    keys[2] = V5_PROBE_AP_FACT;
    vals[2] = ap_ok ? "1" : "0";
    keys[3] = V5_PROBE_AP_CLIENTS_FACT;
    vals[3] = clients;
    keys[4] = V5_PROBE_MLO_FACT;
    vals[4] = mlo;
    keys[5] = V5_PROBE_USB_GADGET_FACT;
    vals[5] = gadget;
    keys[6] = V5_PROBE_USB_LINK_FACT;
    vals[6] = link;
    (void)lg_state_push_many(cfg->state_socket, keys, vals, 7, 400);
}

/* A transition is worth one line: the fact says what, and this says why. */
static void log_change(const struct probe_cfg *cfg, const char *key, int ok, const char *note,
                       int *last)
{
    char msg[192];

    if (*last == ok) {
        return;
    }
    *last = ok;
    snprintf(msg, sizeof(msg), "%s %s (%s)", key, ok ? "answers" : "stopped answering", note);
    (void)lg_log_line(cfg->log_socket, "v5probe", ok ? "info" : "warn", msg, 400);
}

int main(int argc, char **argv)
{
    struct probe_cfg cfg;
    struct sigaction sa;
    char dns_name[64];
    int last_dns = -1;
    int last_ssh = -1;
    int last_ap = -1;
    int last_usb = -1;

    memset(&cfg, 0, sizeof(cfg));
    cfg.dns_host = "127.0.0.1";
    cfg.ssh_host = "127.0.0.1";
    cfg.state_socket = "/run/v5/state.sock";
    cfg.log_socket = "/run/v5/log.sock";
    cfg.hostapd_dir = "/data/v5/run/hostapd";
    cfg.sys_net = "/sys/class/net";
    cfg.gadget_dir = "/sys/kernel/config/usb_gadget";
    cfg.udc_dir = "/sys/class/udc";
    cfg.dns_port = 53;
    cfg.ssh_port = 22;
    cfg.ssh_port_file = "/run/v5/ssh.port";
    cfg.interval_ms = 30000;
    cfg.timeout_ms = 2000;
    default_dns_name(dns_name, sizeof(dns_name));
    cfg.dns_name = dns_name;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dns-host") == 0 && i + 1 < argc) {
            cfg.dns_host = argv[++i];
        } else if (strcmp(argv[i], "--dns-name") == 0 && i + 1 < argc) {
            cfg.dns_name = argv[++i];
        } else if (strcmp(argv[i], "--ssh-host") == 0 && i + 1 < argc) {
            cfg.ssh_host = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            cfg.state_socket = argv[++i];
        } else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc) {
            cfg.log_socket = argv[++i];
        } else if (strcmp(argv[i], "--hostapd-dir") == 0 && i + 1 < argc) {
            cfg.hostapd_dir = argv[++i];
        } else if (strcmp(argv[i], "--sys-net") == 0 && i + 1 < argc) {
            cfg.sys_net = argv[++i];
        } else if (strcmp(argv[i], "--gadget-dir") == 0 && i + 1 < argc) {
            cfg.gadget_dir = argv[++i];
        } else if (strcmp(argv[i], "--udc-dir") == 0 && i + 1 < argc) {
            cfg.udc_dir = argv[++i];
        } else if (strcmp(argv[i], "--dns-port") == 0 && i + 1 < argc) {
            cfg.dns_port = atoi(argv[++i]);
            if (cfg.dns_port <= 0 || cfg.dns_port > 65535) {
                fprintf(stderr, "v5probe: invalid --dns-port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--ssh-port") == 0 && i + 1 < argc) {
            cfg.ssh_port = atoi(argv[++i]);
            cfg.ssh_port_file = NULL;
            if (cfg.ssh_port <= 0 || cfg.ssh_port > 65535) {
                fprintf(stderr, "v5probe: invalid --ssh-port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--ssh-port-file") == 0 && i + 1 < argc) {
            cfg.ssh_port_file = argv[++i];
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &cfg.interval_ms) != 0 || cfg.interval_ms < 1000 ||
                cfg.interval_ms > 3600000) {
                fprintf(stderr, "v5probe: invalid --interval-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            if (lg_parse_u64(argv[++i], &cfg.timeout_ms) != 0 || cfg.timeout_ms < 100 ||
                cfg.timeout_ms > cfg.interval_ms) {
                fprintf(stderr, "v5probe: invalid --timeout-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--once") == 0) {
            cfg.once = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("v5probe 0.2.0 (dns, ssh, wifi, usb)");
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "v5probe: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    printf("v5probe: dns=%s:%d name=%s ssh=%s:%d interval=%llums timeout=%llums\n",
           cfg.dns_host, cfg.dns_port, cfg.dns_name, cfg.ssh_host, cfg.ssh_port,
           cfg.interval_ms, cfg.timeout_ms);
    fflush(stdout);

    while (!stop_requested) {
        char dns_note[32];
        char ssh_note[32];
        struct wifi_state wifi;
        struct usb_state usb;
        const char *ap_why = "none";
        const char *usb_why = "none";
        int dns_ok;
        int ssh_ok;
        int ap_ok;
        int gadget_ok;

        dns_note[0] = '\0';
        ssh_note[0] = '\0';
        /* The operator can move the SSH port (S40ssh reads ssh.conf); a
         * banner probe fixed to 22 would read a healthy box as down and
         * restart dropbear for it. */
        if (cfg.ssh_port_file != NULL) {
            int port = lg_ssh_port(cfg.ssh_port_file, cfg.ssh_port);

            if (port != cfg.ssh_port) {
                printf("v5probe: ssh port %d (%s)\n", port, cfg.ssh_port_file);
                cfg.ssh_port = port;
            }
        }
        dns_ok = probe_dns(&cfg, dns_note, sizeof(dns_note));
        ssh_ok = probe_ssh(&cfg, ssh_note, sizeof(ssh_note));
        probe_wifi(&cfg, &wifi);
        probe_usb(&cfg, &usb);
        ap_ok = v5_probe_ap_ok(wifi.sockets, wifi.enabled, &ap_why);
        gadget_ok = v5_probe_gadget_ok(usb.gadgets, usb.bound, usb.declared, usb.wired,
                                       &usb_why);
        publish(&cfg, dns_ok, ssh_ok, &wifi, ap_ok, &usb, gadget_ok);
        log_change(&cfg, V5_PROBE_DNS_FACT, dns_ok, dns_note, &last_dns);
        log_change(&cfg, V5_PROBE_SSH_FACT, ssh_ok, ssh_note, &last_ssh);
        log_change(&cfg, V5_PROBE_AP_FACT, ap_ok, ap_why, &last_ap);
        log_change(&cfg, V5_PROBE_USB_GADGET_FACT, gadget_ok, usb_why, &last_usb);
        if (cfg.once) {
            printf("v5probe: %s=%d (%s) %s=%d (%s)\n", V5_PROBE_DNS_FACT, dns_ok, dns_note,
                   V5_PROBE_SSH_FACT, ssh_ok, ssh_note);
            printf("v5probe: wifi bss=%d enabled=%d clients=%d mlo=%d ap=%d (%s)\n",
                   wifi.sockets, wifi.enabled, wifi.clients, wifi.mlo, ap_ok, ap_why);
            printf("v5probe: usb gadgets=%d bound=%d functions=%d wired=%d link=%d"
                   " gadget=%d (%s)\n", usb.gadgets, usb.bound, usb.declared, usb.wired,
                   usb.link, gadget_ok, usb_why);
            break;
        }
        {
            unsigned long long until = lg_mono_ms() + cfg.interval_ms;
            while (!stop_requested && lg_mono_ms() < until) {
                struct timespec req = {0, 100 * 1000 * 1000};
                nanosleep(&req, NULL);
            }
        }
    }
    return 0;
}
