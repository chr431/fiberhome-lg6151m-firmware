/* On-demand multithreaded LAN speedtest server for FiberHome LG6151M.
 *
 * Serves HTTP/1.1 (default) or HTTPS/TLS (when --cert and --key are passed)
 * over the LAN interface with constant-time token auth, optional client-IP
 * pinning, strict Origin-echo CORS, zero flash I/O, and bounded RAM.
 *
 * Endpoints:
 *   GET  /ping                   -> 204 No Content
 *   GET  /dl[?bytes=N|duration_ms=M] -> pseudo-random octet-stream
 *   POST /ul                     -> drains body, returns {"rx_bytes","duration_us"}
 *   GET  /stats[?reset=1]        -> live RAM counters + /proc/stat CPU %
 *   OPTIONS *                    -> CORS preflight (Origin validated)
 *
 * MIT License.
 */
#define _GNU_SOURCE

#include "speedtest_core.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ST_MAX_CONNS 16
#define ST_PAYLOAD_SIZE (256U * 1024U)
#define ST_MEMFD_SIZE (2U * 1024U * 1024U)
#define ST_RECV_BUF_SIZE (256U * 1024U)
#define ST_STAT_FLUSH_BYTES (1024ULL * 1024ULL)
#define ST_DEFAULT_DL_BYTES (64ULL * 1024ULL * 1024ULL)
#define ST_MAX_DL_BYTES (512ULL * 1024ULL * 1024ULL)
#define ST_MAX_UL_BYTES (256ULL * 1024ULL * 1024ULL)
#define ST_MIN_CHUNK_MS 100U
#define ST_WORKER_STACK_SIZE (256U * 1024U)

struct st_config {
    const char *bind_addr;
    const char *iface;
    int port;
    const char *token_arg;
    const char *token_file;
    char token[ST_MAX_TOKEN_LEN];
    const char *client_ip;
    const char *allowed_origin_host;
    const char *cert_path;
    const char *key_path;
    const char *state_file;
    const char *cleanup_nft_table;
    int unlink_token;
    int idle_timeout_s;
    int max_lifetime_s;
    int max_duration_s;
    int use_tls;
    const char *proto;
};

struct st_slot {
    int used;
    int joined;
    int fd;
    pthread_t tid;
    char peer_ip[INET6_ADDRSTRLEN];
};

struct st_conn {
    int fd;
    int is_wifi;
    SSL *ssl;
    char peer_ip[INET6_ADDRSTRLEN];
    char rx_buf[ST_MAX_HDR_LEN];
    size_t rx_len;
};

static struct st_config g_cfg;
static SSL_CTX *g_ssl_ctx = NULL;
static uint8_t g_chunk_frame[16 + ST_PAYLOAD_SIZE + 2];
static size_t g_chunk_hdr_len = 0;
static size_t g_chunk_frame_len = 0;
static int g_payload_memfd = -1;

_Alignas(64) static _Atomic int g_stop = 0;
_Alignas(64) static _Atomic int g_active_conns = 0;
_Alignas(64) static _Atomic uint64_t g_dl_bytes = 0;
_Alignas(64) static _Atomic uint64_t g_ul_bytes = 0;
_Alignas(64) static _Atomic uint64_t g_last_activity_ms = 0;
static uint64_t g_start_ms = 0;

static pthread_mutex_t g_slots_mu = PTHREAD_MUTEX_INITIALIZER;
static struct st_slot g_slots[ST_MAX_CONNS];

static pthread_mutex_t g_cpu_mu = PTHREAD_MUTEX_INITIALIZER;
static struct st_cpu_sample g_cpu_prev;
static int g_cpu_have_prev = 0;

static uint64_t now_mono_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static uint64_t now_mono_ms(void)
{
    return now_mono_us() / 1000ULL;
}

static void touch_activity(void)
{
    atomic_store_explicit(&g_last_activity_ms, now_mono_ms(), memory_order_relaxed);
}

static void on_signal(int sig)
{
    (void)sig;
    atomic_store_explicit(&g_stop, 1, memory_order_relaxed);
}

static int parse_int_range(const char *s, int lo, int hi, int *out)
{
    char *end = NULL;
    long v;

    if (!s || !*s)
        return -1;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < lo || v > hi)
        return -1;
    *out = (int)v;
    return 0;
}

static int load_token(struct st_config *cfg)
{
    if (cfg->token_file && cfg->token_file[0]) {
        FILE *fp = fopen(cfg->token_file, "r");
        char buf[ST_MAX_TOKEN_LEN + 8];
        size_t len;

        if (!fp) {
            fprintf(stderr, "lg6151m-speedtestd: cannot open token file: %s\n", strerror(errno));
            return -1;
        }
        if (!fgets(buf, (int)sizeof(buf), fp)) {
            fclose(fp);
            fprintf(stderr, "lg6151m-speedtestd: token file is empty\n");
            return -1;
        }
        fclose(fp);
        len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                           buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
            buf[--len] = '\0';
        }
        if (len < ST_MIN_TOKEN_LEN || len >= sizeof(cfg->token)) {
            fprintf(stderr, "lg6151m-speedtestd: invalid token length (%zu)\n", len);
            return -1;
        }
        memcpy(cfg->token, buf, len + 1);
        return 0;
    }

    if (cfg->token_arg && cfg->token_arg[0]) {
        size_t len = strlen(cfg->token_arg);
        if (len < ST_MIN_TOKEN_LEN || len >= sizeof(cfg->token)) {
            fprintf(stderr, "lg6151m-speedtestd: invalid token length (%zu)\n", len);
            return -1;
        }
        memcpy(cfg->token, cfg->token_arg, len + 1);
        return 0;
    }

    fprintf(stderr, "lg6151m-speedtestd: --token or --token-file is required\n");
    return -1;
}

static void read_proc_stat_sample(struct st_cpu_sample *out, int *valid)
{
    FILE *fp;
    char buf[4096];
    size_t n;

    *valid = 0;
    fp = fopen("/proc/stat", "r");
    if (!fp)
        return;
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (n == 0)
        return;
    buf[n] = '\0';
    if (st_parse_proc_stat(buf, out) == 0)
        *valid = 1;
}

static void sample_cpu_pct(double *total_pct, double *max_core_pct)
{
    struct st_cpu_sample cur;
    int valid = 0;

    *total_pct = 0.0;
    *max_core_pct = 0.0;

    read_proc_stat_sample(&cur, &valid);
    if (!valid)
        return;

    pthread_mutex_lock(&g_cpu_mu);
    if (g_cpu_have_prev) {
        st_cpu_delta_pct(&g_cpu_prev, &cur, total_pct, max_core_pct);
    }
    g_cpu_prev = cur;
    g_cpu_have_prev = 1;
    pthread_mutex_unlock(&g_cpu_mu);
}

static int init_tls(struct st_config *cfg)
{
    SSL_CTX *ctx;

    if (!cfg->use_tls)
        return 0;

    ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) {
        fprintf(stderr, "lg6151m-speedtestd: SSL_CTX_new failed\n");
        return -1;
    }

    if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1) {
        fprintf(stderr, "lg6151m-speedtestd: failed to set TLS 1.2 minimum\n");
        SSL_CTX_free(ctx);
        return -1;
    }

    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

    if (SSL_CTX_use_certificate_chain_file(ctx, cfg->cert_path) != 1) {
        fprintf(stderr, "lg6151m-speedtestd: failed to load cert chain %s\n", cfg->cert_path);
        ERR_print_errors_fp(stderr);
        SSL_CTX_free(ctx);
        return -1;
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, cfg->key_path, SSL_FILETYPE_PEM) != 1) {
        fprintf(stderr, "lg6151m-speedtestd: failed to load private key %s\n", cfg->key_path);
        ERR_print_errors_fp(stderr);
        SSL_CTX_free(ctx);
        return -1;
    }
    if (SSL_CTX_check_private_key(ctx) != 1) {
        fprintf(stderr, "lg6151m-speedtestd: cert/key mismatch\n");
        SSL_CTX_free(ctx);
        return -1;
    }

    g_ssl_ctx = ctx;
    return 0;
}

static int write_state_file(const struct st_config *cfg, int bound_port)
{
    char tmp[512];
    FILE *fp;
    int n;

    if (!cfg->state_file || !cfg->state_file[0])
        return 0;

    n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", cfg->state_file, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp))
        return -1;

    fp = fopen(tmp, "w");
    if (!fp)
        return -1;

    fprintf(fp, "pid=%ld\nport=%d\nproto=%s\nready=1\n",
            (long)getpid(), bound_port, cfg->proto);
    if (fflush(fp) != 0 || fclose(fp) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, cfg->state_file) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int open_listen_socket(const struct st_config *cfg, int *bound_port_out)
{
    struct in_addr v4;
    struct in6_addr v6;
    const char *bind_str = (cfg->bind_addr && cfg->bind_addr[0]) ? cfg->bind_addr : "::";
    int fd = -1;
    int one = 1;
    int use_v6 = 0;

    if (inet_pton(AF_INET, bind_str, &v4) == 1) {
        use_v6 = 0;
    } else if (inet_pton(AF_INET6, bind_str, &v6) == 1) {
        use_v6 = 1;
    } else {
        fprintf(stderr, "lg6151m-speedtestd: invalid --bind address: %s\n", bind_str);
        return -1;
    }

    fd = socket(use_v6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "lg6151m-speedtestd: socket() failed: %s\n", strerror(errno));
        return -1;
    }

    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    if (use_v6 && strcmp(bind_str, "::") == 0) {
        int zero = 0;
        (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
    }

    if (cfg->iface && cfg->iface[0]) {
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, cfg->iface,
                       (socklen_t)(strlen(cfg->iface) + 1)) != 0) {
            fprintf(stderr, "lg6151m-speedtestd: SO_BINDTODEVICE(%s) failed: %s\n",
                    cfg->iface, strerror(errno));
            close(fd);
            return -1;
        }
    }

    if (use_v6) {
        struct sockaddr_in6 addr6;
        socklen_t alen = sizeof(addr6);
        memset(&addr6, 0, sizeof(addr6));
        addr6.sin6_family = AF_INET6;
        addr6.sin6_addr = v6;
        addr6.sin6_port = htons((uint16_t)cfg->port);
        if (bind(fd, (struct sockaddr *)&addr6, sizeof(addr6)) != 0) {
            fprintf(stderr, "lg6151m-speedtestd: bind() failed: %s\n", strerror(errno));
            close(fd);
            return -1;
        }
        if (getsockname(fd, (struct sockaddr *)&addr6, &alen) != 0) {
            close(fd);
            return -1;
        }
        *bound_port_out = (int)ntohs(addr6.sin6_port);
    } else {
        struct sockaddr_in addr4;
        socklen_t alen = sizeof(addr4);
        memset(&addr4, 0, sizeof(addr4));
        addr4.sin_family = AF_INET;
        addr4.sin_addr = v4;
        addr4.sin_port = htons((uint16_t)cfg->port);
        if (bind(fd, (struct sockaddr *)&addr4, sizeof(addr4)) != 0) {
            fprintf(stderr, "lg6151m-speedtestd: bind() failed: %s\n", strerror(errno));
            close(fd);
            return -1;
        }
        if (getsockname(fd, (struct sockaddr *)&addr4, &alen) != 0) {
            close(fd);
            return -1;
        }
        *bound_port_out = (int)ntohs(addr4.sin_port);
    }

    /* Inherit cubic onto accepted children at SYN-ACK time so bbr_init()
     * never runs and latches sk->sk_pacing_status = SK_PACING_NEEDED (which
     * tcp_reinit_congestion_control() does not clear after accept()).
     */
    (void)setsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, "cubic", 5);

    if (listen(fd, 32) != 0) {
        fprintf(stderr, "lg6151m-speedtestd: listen() failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    return fd;
}

static void tune_client_socket(int fd)
{
    int one = 1;
    struct timeval tv;

    /* Leave SO_SNDBUF/SO_RCVBUF unset so Linux TCP autotuning applies.
     * Prefer cubic per-socket on LAN queues (fq_codel) to avoid BBR internal
     * hrtimer pacing splitting TSO bursts without changing global WAN BBR.
     */
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, "cubic", 5);
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

struct st_fdb_entry {
    uint8_t mac_addr[6];
    uint8_t port_no;
    uint8_t is_local;
    uint32_t ageing_timer_value;
    uint8_t port_hi;
    uint8_t pad0;
    uint16_t unused;
};

_Static_assert(sizeof(struct st_fdb_entry) == 16, "fdb entry size");

static int valid_nft_table_name(const char *s)
{
    size_t i, len;

    if (!s || !s[0])
        return 0;
    len = strlen(s);
    if (len > 63)
        return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '_';
        if (!ok)
            return 0;
    }
    return 1;
}

static void cleanup_nft_table_exec(const char *table_name)
{
    const char *nft_bin = NULL;
    pid_t pid;

    if (!valid_nft_table_name(table_name))
        return;
    if (access("/usr/sbin/nft", X_OK) == 0)
        nft_bin = "/usr/sbin/nft";
    else if (access("/sbin/nft", X_OK) == 0)
        nft_bin = "/sbin/nft";
    else
        return;

    pid = fork();
    if (pid < 0)
        return;
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        char *const argv[] = {
            (char *)nft_bin,
            (char *)"delete",
            (char *)"table",
            (char *)"inet",
            (char *)table_name,
            NULL
        };
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO)
                close(devnull);
        }
        execv(nft_bin, argv);
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            break;
    }
}

/* Query kernel neighbor table via NETLINK_ROUTE RTM_GETNEIGH (IPv4 and IPv6).
 * Returns 1 if MAC was found, 0 if not found, -1 on netlink error.
 */
static int lookup_neigh_mac_netlink(const char *bridge_iface, const char *norm_ip,
                                    uint8_t mac_out[6])
{
    unsigned int ifidx = if_nametoindex(bridge_iface);
    uint8_t target[16];
    int family;
    size_t addr_len;
    int fd;
    struct timeval tv;
    struct {
        struct nlmsghdr nlh;
        struct ndmsg ndm;
    } req;
    const uint32_t seq = 1;
    uint8_t buf[8192];
    int found = 0;

    if (ifidx == 0)
        return -1;
    if (strchr(norm_ip, ':') != NULL) {
        struct in6_addr a6;
        if (inet_pton(AF_INET6, norm_ip, &a6) != 1)
            return -1;
        family = AF_INET6;
        addr_len = 16;
        memcpy(target, &a6.s6_addr, 16);
    } else {
        struct in_addr a4;
        if (inet_pton(AF_INET, norm_ip, &a4) != 1)
            return -1;
        family = AF_INET;
        addr_len = 4;
        memset(target, 0, sizeof(target));
        memcpy(target, &a4.s_addr, 4);
    }

    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0)
        return -1;

    tv.tv_sec = 0;
    tv.tv_usec = 200000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(req.ndm));
    req.nlh.nlmsg_type = RTM_GETNEIGH;
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    req.nlh.nlmsg_seq = seq;
    req.ndm.ndm_family = (unsigned char)family;
    req.ndm.ndm_ifindex = (int)ifidx;

    if (send(fd, &req, req.nlh.nlmsg_len, 0) < 0) {
        close(fd);
        return -1;
    }

    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return found ? 1 : -1;
        }
        if (n == 0)
            break;

        const struct nlmsghdr *nlh = (const struct nlmsghdr *)buf;
        size_t rem = (size_t)n;
        for (; NLMSG_OK(nlh, rem); nlh = NLMSG_NEXT(nlh, rem)) {
            if (nlh->nlmsg_type == NLMSG_DONE) {
                close(fd);
                return found ? 1 : 0;
            }
            if (nlh->nlmsg_type == NLMSG_ERROR) {
                close(fd);
                return found ? 1 : -1;
            }
            if (nlh->nlmsg_type != RTM_NEWNEIGH ||
                nlh->nlmsg_len < NLMSG_LENGTH(sizeof(struct ndmsg))) {
                continue;
            }
            struct ndmsg ndm;
            memcpy(&ndm, NLMSG_DATA(nlh), sizeof(ndm));
            if (ndm.ndm_family != (unsigned char)family ||
                (unsigned int)ndm.ndm_ifindex != ifidx) {
                continue;
            }
            const struct rtattr *rta =
                (const struct rtattr *)((const uint8_t *)NLMSG_DATA(nlh) +
                                        NLMSG_ALIGN(sizeof(struct ndmsg)));
            int rta_len = (int)nlh->nlmsg_len -
                          (int)NLMSG_LENGTH(sizeof(struct ndmsg));
            int dst_match = 0;
            int has_mac = 0;
            uint8_t cand_mac[6];

            for (; rta_len > 0 && RTA_OK(rta, rta_len); rta = RTA_NEXT(rta, rta_len)) {
                size_t plen = RTA_PAYLOAD(rta);
                if (rta->rta_type == NDA_DST && plen == addr_len) {
                    if (memcmp(RTA_DATA(rta), target, addr_len) == 0)
                        dst_match = 1;
                } else if (rta->rta_type == NDA_LLADDR && plen == 6) {
                    memcpy(cand_mac, RTA_DATA(rta), 6);
                    has_mac = 1;
                }
            }
            if (dst_match && has_mac && !found) {
                memcpy(mac_out, cand_mac, 6);
                found = 1;
            }
        }
    }

    close(fd);
    return found ? 1 : 0;
}

/* Pure netlink/procfs/sysfs lookup: returns 1 if peer is on a Wi-Fi bridge port,
 * 0 if wired/non-Wi-Fi bridge port, or -1 if unknown (e.g. missing neighbor).
 */
static int detect_peer_is_wifi(const char *bridge_iface, const char *peer_ip)
{
    char norm_ip[INET6_ADDRSTRLEN];
    uint8_t mac[6];
    int found_mac = 0;
    char line[256];
    FILE *fp;
    char path[512];
    int n;

    if (!bridge_iface || !bridge_iface[0] || strchr(bridge_iface, '/') != NULL)
        return -1;
    if (!peer_ip || st_normalize_ip(peer_ip, norm_ip, sizeof(norm_ip)) != 0)
        return -1;

    if (lookup_neigh_mac_netlink(bridge_iface, norm_ip, mac) == 1)
        found_mac = 1;

    if (!found_mac && strchr(norm_ip, ':') == NULL) {
        fp = fopen("/proc/net/arp", "r");
        if (fp) {
            if (fgets(line, (int)sizeof(line), fp)) {
                while (fgets(line, (int)sizeof(line), fp)) {
                    char ip_col[48], mac_col[32], dev_col[64];
                    if (sscanf(line, "%45s %*s %*s %31s %*s %63s", ip_col, mac_col, dev_col) == 3 &&
                        strcmp(dev_col, bridge_iface) == 0 &&
                        strcmp(ip_col, norm_ip) == 0) {
                        unsigned int m[6];
                        if (sscanf(mac_col, "%2x:%2x:%2x:%2x:%2x:%2x",
                                   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6) {
                            int k;
                            for (k = 0; k < 6; k++)
                                mac[k] = (uint8_t)m[k];
                            found_mac = 1;
                        }
                        break;
                    }
                }
            }
            fclose(fp);
        }
    }
    if (!found_mac)
        return -1;

    n = snprintf(path, sizeof(path), "/sys/class/net/%s/brforward", bridge_iface);
    if (n < 0 || (size_t)n >= sizeof(path))
        return -1;
    fp = fopen(path, "rb");
    if (!fp)
        return -1;

    unsigned int port_num = 0;
    int found_port = 0;
    struct st_fdb_entry ents[32];
    size_t got;
    while ((got = fread(ents, sizeof(ents[0]), 32, fp)) > 0) {
        size_t i;
        for (i = 0; i < got; i++) {
            if (!ents[i].is_local && memcmp(ents[i].mac_addr, mac, 6) == 0) {
                port_num = ((unsigned int)ents[i].port_hi << 8) | (unsigned int)ents[i].port_no;
                found_port = 1;
                break;
            }
        }
        if (found_port)
            break;
    }
    fclose(fp);
    if (!found_port || port_num == 0)
        return -1;

    n = snprintf(path, sizeof(path), "/sys/class/net/%s/brif", bridge_iface);
    if (n < 0 || (size_t)n >= sizeof(path))
        return -1;
    DIR *dir = opendir(path);
    if (!dir)
        return -1;

    int result = -1;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.' &&
            (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'))) {
            continue;
        }
        n = snprintf(path, sizeof(path), "/sys/class/net/%s/brif/%s/port_no",
                     bridge_iface, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(path))
            continue;
        FILE *pfp = fopen(path, "r");
        if (!pfp)
            continue;
        char pbuf[32];
        int ok = (fgets(pbuf, (int)sizeof(pbuf), pfp) != NULL);
        fclose(pfp);
        if (!ok)
            continue;
        char *end = NULL;
        errno = 0;
        unsigned long pv = strtoul(pbuf, &end, 0);
        if (errno == 0 && end != pbuf && pv == (unsigned long)port_num) {
            int is_wifi = 0;
            n = snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", de->d_name);
            if (n >= 0 && (size_t)n < sizeof(path) && access(path, F_OK) == 0)
                is_wifi = 1;
            if (!is_wifi) {
                n = snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", de->d_name);
                if (n >= 0 && (size_t)n < sizeof(path) && access(path, F_OK) == 0)
                    is_wifi = 1;
            }
            result = is_wifi;
            break;
        }
    }
    closedir(dir);
    return result;
}

/* Zero-copy send of ST_PAYLOAD_SIZE bytes from g_payload_memfd on plain TCP. */
static int st_conn_sendfile_all(int fd, int memfd, size_t len, uint64_t deadline_ms)
{
    off_t off = 0;
    size_t sent = 0;

    while (sent < len && !atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        if (deadline_ms > 0 && now_mono_ms() >= deadline_ms)
            return -1;
        ssize_t n = sendfile(fd, memfd, &off, len - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        return -1;
    }
    return (sent == len) ? 0 : -1;
}

/* Zero-copy discard from plain TCP receive queue using MSG_TRUNC.
 * Passes a valid scratch pointer (ignored by kernel) to stay ASan-clean.
 */
static ssize_t st_conn_drain_plain(int fd, void *scratch, size_t want, uint64_t deadline_ms)
{
    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        if (deadline_ms > 0 && now_mono_ms() >= deadline_ms)
            return -1;
        ssize_t n = recv(fd, scratch, want, MSG_TRUNC);
        if (n >= 0)
            return n;
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            continue;
        return -1;
    }
    return -1;
}

static int init_payload_memfd(const uint8_t *tile, size_t tile_len, size_t total_len)
{
    if (!tile || tile_len == 0 || total_len == 0)
        return -1;
    int fd = memfd_create("lg_st_payload", MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    size_t written = 0;
    while (written < total_len) {
        size_t chunk = total_len - written;
        if (chunk > tile_len)
            chunk = tile_len;
        size_t off = 0;
        while (off < chunk) {
            ssize_t n = write(fd, tile + off, chunk - off);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                close(fd);
                return -1;
            }
            off += (size_t)n;
        }
        written += chunk;
    }
    return fd;
}

/* Read up to cap bytes. Returns >0 on bytes read, 0 on clean EOF, -1 on error/stop/deadline. */
static ssize_t st_conn_read(struct st_conn *c, void *buf, size_t cap, uint64_t deadline_ms)
{
    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        if (deadline_ms > 0 && now_mono_ms() >= deadline_ms)
            return -1;

        if (c->ssl) {
            int n = SSL_read(c->ssl, buf, (int)(cap > (size_t)INT_MAX ? (size_t)INT_MAX : cap));
            if (n > 0)
                return (ssize_t)n;
            int err = SSL_get_error(c->ssl, n);
            if (err == SSL_ERROR_ZERO_RETURN)
                return 0;
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                continue;
            if (err == SSL_ERROR_SYSCALL && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            return -1;
        } else {
            ssize_t n = recv(c->fd, buf, cap, 0);
            if (n >= 0)
                return n;
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            return -1;
        }
    }
    return -1;
}

/* Write all len bytes. Returns 0 on success, -1 on error/stop/deadline. */
static int st_conn_write_all_flags(struct st_conn *c, const void *buf, size_t len,
                                   uint64_t deadline_ms, int plain_flags)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;

    while (off < len && !atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        if (deadline_ms > 0 && now_mono_ms() >= deadline_ms)
            return -1;

        if (c->ssl) {
            size_t rem = len - off;
            int chunk = (rem > (size_t)INT_MAX) ? INT_MAX : (int)rem;
            int n = SSL_write(c->ssl, p + off, chunk);
            if (n > 0) {
                off += (size_t)n;
                continue;
            }
            int err = SSL_get_error(c->ssl, n);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                continue;
            if (err == SSL_ERROR_SYSCALL && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            return -1;
        } else {
            ssize_t n = send(c->fd, p + off, len - off, MSG_NOSIGNAL | plain_flags);
            if (n > 0) {
                off += (size_t)n;
                continue;
            }
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            return -1;
        }
    }

    return (off == len) ? 0 : -1;
}

static int st_conn_write_all(struct st_conn *c, const void *buf, size_t len, uint64_t deadline_ms)
{
    return st_conn_write_all_flags(c, buf, len, deadline_ms, 0);
}

static void build_cors_hdrs(const struct st_http_req *req, int include_cors,
                            char *buf, size_t cap)
{
    if (!include_cors || !req->origin[0]) {
        buf[0] = '\0';
        return;
    }
    int n = snprintf(buf, cap, "Access-Control-Allow-Origin: %s\r\nVary: Origin\r\n", req->origin);
    if (n < 0 || (size_t)n >= cap)
        buf[0] = '\0';
}

static int send_simple_resp(struct st_conn *c, int code, const char *reason,
                            const char *content_type, const char *body,
                            size_t body_len, const char *extra_hdrs,
                            int keep_alive)
{
    char hdr[1024];
    int n;

    if (content_type && content_type[0]) {
        n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "%s"
                     "Connection: %s\r\n\r\n",
                     code, reason, content_type, body_len,
                     extra_hdrs ? extra_hdrs : "",
                     keep_alive ? "keep-alive" : "close");
    } else {
        n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "%s"
                     "Connection: %s\r\n\r\n",
                     code, reason, body_len,
                     extra_hdrs ? extra_hdrs : "",
                     keep_alive ? "keep-alive" : "close");
    }

    if (n < 0 || (size_t)n >= sizeof(hdr))
        return -1;

    if (st_conn_write_all(c, hdr, (size_t)n, now_mono_ms() + 5000ULL) != 0)
        return -1;
    if (body && body_len > 0) {
        if (st_conn_write_all(c, body, body_len, now_mono_ms() + 5000ULL) != 0)
            return -1;
    }
    return 0;
}

static int handle_dl(struct st_conn *c, const struct st_http_req *req,
                     const char *cors_hdrs, int *keep_alive)
{
    uint64_t now_ms = now_mono_ms();
    uint64_t max_ms = (uint64_t)g_cfg.max_duration_s * 1000ULL;
    uint64_t deadline_ms = now_ms + max_ms;
    char hdr[512];
    int n;

    if (req->dl_duration_ms > 0) {
        uint64_t dur_ms = req->dl_duration_ms;
        if (dur_ms < ST_MIN_CHUNK_MS)
            dur_ms = ST_MIN_CHUNK_MS;
        if (dur_ms > max_ms)
            dur_ms = max_ms;
        deadline_ms = now_ms + dur_ms;

        n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "Transfer-Encoding: chunked\r\n"
                     "Cache-Control: no-store\r\n"
                     "%s"
                     "Connection: %s\r\n\r\n",
                     cors_hdrs, *keep_alive ? "keep-alive" : "close");
        if (n < 0 || (size_t)n >= sizeof(hdr))
            return -1;
        if (st_conn_write_all(c, hdr, (size_t)n, deadline_ms + 2000ULL) != 0)
            return -1;

        uint64_t pending = 0;
        while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
            if (now_mono_ms() >= deadline_ms)
                break;
            if (st_conn_write_all(c, g_chunk_frame, g_chunk_frame_len,
                                  deadline_ms + 1000ULL) != 0) {
                if (pending > 0) {
                    atomic_fetch_add_explicit(&g_dl_bytes, pending, memory_order_relaxed);
                    touch_activity();
                }
                return -1;
            }
            pending += ST_PAYLOAD_SIZE;
            if (pending >= ST_STAT_FLUSH_BYTES) {
                atomic_fetch_add_explicit(&g_dl_bytes, pending, memory_order_relaxed);
                pending = 0;
                touch_activity();
            }
        }
        if (pending > 0) {
            atomic_fetch_add_explicit(&g_dl_bytes, pending, memory_order_relaxed);
            touch_activity();
        }

        if (st_conn_write_all(c, "0\r\n\r\n", 5, now_mono_ms() + 2000ULL) != 0)
            return -1;
        return 0;
    }

    uint64_t target = req->dl_bytes ? req->dl_bytes : ST_DEFAULT_DL_BYTES;
    if (target > ST_MAX_DL_BYTES)
        target = ST_MAX_DL_BYTES;

    n = snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: application/octet-stream\r\n"
                 "Content-Length: %llu\r\n"
                 "Cache-Control: no-store\r\n"
                 "%s"
                 "Connection: %s\r\n\r\n",
                 (unsigned long long)target, cors_hdrs,
                 *keep_alive ? "keep-alive" : "close");
    if (n < 0 || (size_t)n >= sizeof(hdr))
        return -1;
    if (st_conn_write_all_flags(c, hdr, (size_t)n, deadline_ms, MSG_MORE) != 0)
        return -1;

    uint64_t sent = 0;
    uint64_t pending = 0;
    /* Wi-Fi mac80211 netdevs lack scatter-gather/TSO/TX-CSUM; use linear send()
     * for Wi-Fi peers to avoid paged-skb linearization in softirq.
     */
    int use_memfd = (!c->ssl && c->is_wifi != 1 && g_payload_memfd >= 0);
    size_t max_chunk = use_memfd ? ST_MEMFD_SIZE : ST_PAYLOAD_SIZE;
    const uint8_t *payload = g_chunk_frame + g_chunk_hdr_len;
    while (sent < target && !atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        size_t chunk = max_chunk;
        if (target - sent < chunk)
            chunk = (size_t)(target - sent);
        int wrc;
        if (use_memfd)
            wrc = st_conn_sendfile_all(c->fd, g_payload_memfd, chunk, deadline_ms);
        else
            wrc = st_conn_write_all(c, payload, chunk, deadline_ms);
        if (wrc != 0) {
            if (pending > 0) {
                atomic_fetch_add_explicit(&g_dl_bytes, pending, memory_order_relaxed);
                touch_activity();
            }
            *keep_alive = 0;
            return -1;
        }
        sent += chunk;
        pending += chunk;
        if (pending >= ST_STAT_FLUSH_BYTES) {
            atomic_fetch_add_explicit(&g_dl_bytes, pending, memory_order_relaxed);
            pending = 0;
            touch_activity();
        }
    }
    if (pending > 0) {
        atomic_fetch_add_explicit(&g_dl_bytes, pending, memory_order_relaxed);
        touch_activity();
    }
    return 0;
}

/* Buffered byte-stream helper over leftover rx_buf + socket for chunked POST /ul. */
static ssize_t conn_read_buffered(struct st_conn *c, uint8_t *dst, size_t cap,
                                  uint64_t deadline_ms)
{
    if (c->rx_len > 0) {
        size_t take = (c->rx_len < cap) ? c->rx_len : cap;
        memcpy(dst, c->rx_buf, take);
        if (take < c->rx_len)
            memmove(c->rx_buf, c->rx_buf + take, c->rx_len - take);
        c->rx_len -= take;
        return (ssize_t)take;
    }
    return st_conn_read(c, dst, cap, deadline_ms);
}

static int read_line_buffered(struct st_conn *c, char *line, size_t cap,
                              uint64_t deadline_ms)
{
    size_t len = 0;
    while (len + 1 < cap) {
        uint8_t ch;
        ssize_t n = conn_read_buffered(c, &ch, 1, deadline_ms);
        if (n <= 0)
            return -1;
        line[len++] = (char)ch;
        if (len >= 2 && line[len - 2] == '\r' && line[len - 1] == '\n') {
            line[len - 2] = '\0';
            return 0;
        }
    }
    return -1;
}

static int parse_chunk_size_line(const char *line, uint64_t *size_out)
{
    const char *p = line;
    uint64_t val = 0;
    int digits = 0;

    while (*p && *p != ';' && *p != ' ' && *p != '\t') {
        int d = -1;
        if (*p >= '0' && *p <= '9')
            d = *p - '0';
        else if (*p >= 'a' && *p <= 'f')
            d = 10 + (*p - 'a');
        else if (*p >= 'A' && *p <= 'F')
            d = 10 + (*p - 'A');
        else
            return -1;
        if (val > (UINT64_MAX - (uint64_t)d) / 16ULL)
            return -1;
        val = (val << 4) | (uint64_t)d;
        digits++;
        p++;
    }
    if (digits == 0)
        return -1;
    *size_out = val;
    return 0;
}

static int handle_ul(struct st_conn *c, const struct st_http_req *req,
                     const char *cors_hdrs, int *keep_alive, uint8_t *scratch)
{
    uint64_t t0_us = now_mono_us();
    uint64_t deadline_ms = now_mono_ms() + (uint64_t)g_cfg.max_duration_s * 1000ULL;
    uint64_t rx_total = 0;
    uint64_t pending = 0;
    int ok_body = 0;

    if (req->is_chunked) {
        char line[128];
        for (;;) {
            uint64_t chunk_sz = 0;
            if (read_line_buffered(c, line, sizeof(line), deadline_ms) != 0)
                break;
            if (parse_chunk_size_line(line, &chunk_sz) != 0)
                break;
            if (chunk_sz == 0) {
                /* Drain trailing headers until empty line */
                for (;;) {
                    if (read_line_buffered(c, line, sizeof(line), deadline_ms) != 0) {
                        *keep_alive = 0;
                        goto done;
                    }
                    if (line[0] == '\0')
                        break;
                }
                ok_body = 1;
                break;
            }
            if (rx_total > ST_MAX_UL_BYTES || chunk_sz > ST_MAX_UL_BYTES - rx_total) {
                if (pending > 0) {
                    atomic_fetch_add_explicit(&g_ul_bytes, pending, memory_order_relaxed);
                    pending = 0;
                    touch_activity();
                }
                *keep_alive = 0;
                return send_simple_resp(c, 413, "Payload Too Large", "text/plain",
                                        "payload too large\n", 18, cors_hdrs, 0);
            }
            uint64_t rem = chunk_sz;
            while (rem > 0) {
                size_t want = (rem > ST_RECV_BUF_SIZE) ? ST_RECV_BUF_SIZE : (size_t)rem;
                ssize_t n;
                if (!c->ssl && c->rx_len == 0)
                    n = st_conn_drain_plain(c->fd, scratch, want, deadline_ms);
                else
                    n = conn_read_buffered(c, scratch, want, deadline_ms);
                if (n <= 0) {
                    *keep_alive = 0;
                    goto done;
                }
                rem -= (uint64_t)n;
                rx_total += (uint64_t)n;
                pending += (uint64_t)n;
                if (pending >= ST_STAT_FLUSH_BYTES) {
                    atomic_fetch_add_explicit(&g_ul_bytes, pending, memory_order_relaxed);
                    pending = 0;
                    touch_activity();
                }
            }
            /* Consume trailing CRLF after chunk payload */
            uint8_t crlf[2];
            size_t got = 0;
            while (got < 2) {
                ssize_t n = conn_read_buffered(c, crlf + got, 2 - got, deadline_ms);
                if (n <= 0) {
                    *keep_alive = 0;
                    goto done;
                }
                got += (size_t)n;
            }
            if (crlf[0] != '\r' || crlf[1] != '\n') {
                *keep_alive = 0;
                goto done;
            }
        }
    } else if (req->has_content_length) {
        if (req->content_length > ST_MAX_UL_BYTES) {
            *keep_alive = 0;
            return send_simple_resp(c, 413, "Payload Too Large", "text/plain",
                                    "payload too large\n", 18, cors_hdrs, 0);
        }
        uint64_t rem = req->content_length;
        if (c->rx_len > 0) {
            size_t take = (rem < c->rx_len) ? (size_t)rem : c->rx_len;
            if (take < c->rx_len)
                memmove(c->rx_buf, c->rx_buf + take, c->rx_len - take);
            c->rx_len -= take;
            rem -= take;
            rx_total += take;
            pending += take;
        }
        while (rem > 0) {
            size_t want = (rem > ST_RECV_BUF_SIZE) ? ST_RECV_BUF_SIZE : (size_t)rem;
            ssize_t n;
            if (!c->ssl)
                n = st_conn_drain_plain(c->fd, scratch, want, deadline_ms);
            else
                n = st_conn_read(c, scratch, want, deadline_ms);
            if (n <= 0) {
                *keep_alive = 0;
                goto done;
            }
            rem -= (uint64_t)n;
            rx_total += (uint64_t)n;
            pending += (uint64_t)n;
            if (pending >= ST_STAT_FLUSH_BYTES) {
                atomic_fetch_add_explicit(&g_ul_bytes, pending, memory_order_relaxed);
                pending = 0;
                touch_activity();
            }
        }
        ok_body = 1;
    } else {
        return send_simple_resp(c, 411, "Length Required", "text/plain",
                                "content-length required\n", 24, cors_hdrs, *keep_alive);
    }

done:
    if (pending > 0) {
        atomic_fetch_add_explicit(&g_ul_bytes, pending, memory_order_relaxed);
        touch_activity();
    }
    if (!ok_body) {
        *keep_alive = 0;
        return -1;
    }
    uint64_t dur_us = now_mono_us() - t0_us;
    if (dur_us == 0)
        dur_us = 1;
    char json[128];
    int jlen = st_format_ul_json(json, sizeof(json), rx_total, dur_us);
    if (jlen < 0)
        return -1;
    return send_simple_resp(c, 200, "OK", "application/json", json, (size_t)jlen,
                            cors_hdrs, *keep_alive);
}

static int handle_stats(struct st_conn *c, const struct st_http_req *req,
                        const char *cors_hdrs, int keep_alive)
{
    uint64_t dl_b, ul_b;
    double cpu_pct = 0.0, cpu_max = 0.0;
    uint64_t uptime_ms = now_mono_ms() - g_start_ms;
    int active = atomic_load_explicit(&g_active_conns, memory_order_relaxed);

    if (req->reset_stats) {
        dl_b = atomic_exchange_explicit(&g_dl_bytes, 0, memory_order_relaxed);
        ul_b = atomic_exchange_explicit(&g_ul_bytes, 0, memory_order_relaxed);
    } else {
        dl_b = atomic_load_explicit(&g_dl_bytes, memory_order_relaxed);
        ul_b = atomic_load_explicit(&g_ul_bytes, memory_order_relaxed);
    }

    sample_cpu_pct(&cpu_pct, &cpu_max);

    char json[320];
    int jlen = st_format_stats_json(json, sizeof(json), dl_b, ul_b, active,
                                    uptime_ms, cpu_pct, cpu_max, c->peer_ip);
    if (jlen < 0)
        return -1;
    return send_simple_resp(c, 200, "OK", "application/json", json, (size_t)jlen,
                            cors_hdrs, keep_alive);
}

static void *worker_main(void *arg)
{
    struct st_slot *slot = (struct st_slot *)arg;
    struct st_conn conn;
    uint8_t *scratch = NULL;

    memset(&conn, 0, sizeof(conn));
    conn.fd = slot->fd;
    conn.is_wifi = -1;
    snprintf(conn.peer_ip, sizeof(conn.peer_ip), "%s", slot->peer_ip);
    if (g_cfg.iface && g_cfg.iface[0])
        conn.is_wifi = detect_peer_is_wifi(g_cfg.iface, conn.peer_ip);

    atomic_fetch_add_explicit(&g_active_conns, 1, memory_order_relaxed);
    touch_activity();

    tune_client_socket(conn.fd);

    if (g_cfg.use_tls && g_ssl_ctx) {
        conn.ssl = SSL_new(g_ssl_ctx);
        if (!conn.ssl)
            goto cleanup;
        if (SSL_set_fd(conn.ssl, conn.fd) != 1)
            goto cleanup;

        uint64_t hs_deadline = now_mono_ms() + 5000ULL;
        int accepted = 0;
        while (!atomic_load_explicit(&g_stop, memory_order_relaxed) &&
               now_mono_ms() < hs_deadline) {
            int rc = SSL_accept(conn.ssl);
            if (rc == 1) {
                accepted = 1;
                break;
            }
            int err = SSL_get_error(conn.ssl, rc);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                continue;
            if (err == SSL_ERROR_SYSCALL && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            break;
        }
        if (!accepted)
            goto cleanup;
    }

    scratch = (uint8_t *)malloc(ST_RECV_BUF_SIZE);
    if (!scratch)
        goto cleanup;

    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        struct st_http_req req;
        size_t hdr_end = 0;
        int parsed = 0;
        uint64_t hdr_deadline = now_mono_ms() + 5000ULL;

        for (;;) {
            parsed = st_parse_http_req(conn.rx_buf, conn.rx_len, &req, &hdr_end);
            if (parsed != 0)
                break;
            if (conn.rx_len >= sizeof(conn.rx_buf)) {
                parsed = -1;
                break;
            }
            ssize_t n = st_conn_read(&conn, conn.rx_buf + conn.rx_len,
                                     sizeof(conn.rx_buf) - conn.rx_len, hdr_deadline);
            if (n <= 0) {
                parsed = -2; /* clean idle close or timeout */
                break;
            }
            conn.rx_len += (size_t)n;
        }

        if (parsed == -2)
            break;
        if (parsed < 0) {
            (void)send_simple_resp(&conn, 400, "Bad Request", "text/plain",
                                   "bad request\n", 12, NULL, 0);
            break;
        }

        /* Remove header bytes, keeping any pipelined/body bytes intact */
        if (hdr_end < conn.rx_len)
            memmove(conn.rx_buf, conn.rx_buf + hdr_end, conn.rx_len - hdr_end);
        conn.rx_len -= hdr_end;

        touch_activity();

        int keep_alive = req.keep_alive;
        int has_origin = (req.origin[0] != '\0');
        int origin_ok = !has_origin ||
                        st_origin_allowed(req.origin, g_cfg.proto, g_cfg.allowed_origin_host);
        char cors_hdrs[ST_MAX_ORIGIN_LEN + 96];
        build_cors_hdrs(&req, has_origin && origin_ok, cors_hdrs, sizeof(cors_hdrs));

        if (!origin_ok) {
            (void)send_simple_resp(&conn, 403, "Forbidden", "text/plain",
                                   "origin rejected\n", 16, NULL, 0);
            break;
        }

        if (req.method == ST_METHOD_OPTIONS) {
            char preflight_hdrs[ST_MAX_ORIGIN_LEN + 256];
            int plen = snprintf(preflight_hdrs, sizeof(preflight_hdrs),
                                "%sAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                                "Access-Control-Allow-Headers: X-Speedtest-Token, Content-Type\r\n"
                                "Access-Control-Max-Age: 600\r\n",
                                cors_hdrs);
            if (plen < 0 || (size_t)plen >= sizeof(preflight_hdrs))
                break;
            if (send_simple_resp(&conn, 204, "No Content", NULL, NULL, 0,
                                 preflight_hdrs, keep_alive) != 0)
                break;
            if (!keep_alive)
                break;
            continue;
        }

        /* Client IP check + constant-time token check on all non-OPTIONS routes */
        if (g_cfg.client_ip && g_cfg.client_ip[0] &&
            !st_ip_matches(conn.peer_ip, g_cfg.client_ip)) {
            (void)send_simple_resp(&conn, 403, "Forbidden", "text/plain",
                                   "client ip rejected\n", 19, cors_hdrs, 0);
            break;
        }
        if (!st_token_equal(g_cfg.token, req.token)) {
            (void)send_simple_resp(&conn, 403, "Forbidden", "text/plain",
                                   "unauthorized\n", 13, cors_hdrs, 0);
            break;
        }

        int rc = 0;
        if (req.method == ST_METHOD_GET && strcmp(req.path, "/ping") == 0) {
            rc = send_simple_resp(&conn, 204, "No Content", NULL, NULL, 0,
                                  cors_hdrs, keep_alive);
        } else if (req.method == ST_METHOD_GET && strcmp(req.path, "/dl") == 0) {
            rc = handle_dl(&conn, &req, cors_hdrs, &keep_alive);
        } else if (req.method == ST_METHOD_POST && strcmp(req.path, "/ul") == 0) {
            rc = handle_ul(&conn, &req, cors_hdrs, &keep_alive, scratch);
        } else if (req.method == ST_METHOD_GET && strcmp(req.path, "/stats") == 0) {
            rc = handle_stats(&conn, &req, cors_hdrs, keep_alive);
        } else {
            rc = send_simple_resp(&conn, 404, "Not Found", "text/plain",
                                  "not found\n", 10, cors_hdrs, keep_alive);
        }

        if (rc != 0 || !keep_alive)
            break;
    }

cleanup:
    free(scratch);
    if (conn.ssl) {
        SSL_shutdown(conn.ssl);
        SSL_free(conn.ssl);
    }
    close(conn.fd);

    pthread_mutex_lock(&g_slots_mu);
    slot->fd = -1;
    slot->joined = 1;
    pthread_mutex_unlock(&g_slots_mu);

    atomic_fetch_sub_explicit(&g_active_conns, 1, memory_order_relaxed);
    touch_activity();
    return NULL;
}

static void reap_finished_slots(void)
{
    int i;
    for (i = 0; i < ST_MAX_CONNS; i++) {
        pthread_t tid;
        int need_join = 0;

        pthread_mutex_lock(&g_slots_mu);
        if (g_slots[i].used && g_slots[i].joined) {
            tid = g_slots[i].tid;
            g_slots[i].used = 0;
            g_slots[i].joined = 0;
            need_join = 1;
        }
        pthread_mutex_unlock(&g_slots_mu);

        if (need_join)
            pthread_join(tid, NULL);
    }
}

static void shutdown_all_slots(void)
{
    int i;
    for (i = 0; i < ST_MAX_CONNS; i++) {
        pthread_mutex_lock(&g_slots_mu);
        int used = g_slots[i].used;
        int fd = g_slots[i].fd;
        pthread_t tid = g_slots[i].tid;
        if (used && fd >= 0)
            shutdown(fd, SHUT_RDWR);
        pthread_mutex_unlock(&g_slots_mu);

        if (used) {
            pthread_join(tid, NULL);
            pthread_mutex_lock(&g_slots_mu);
            g_slots[i].used = 0;
            g_slots[i].joined = 0;
            g_slots[i].fd = -1;
            pthread_mutex_unlock(&g_slots_mu);
        }
    }
}

static void send_busy_and_close(int fd)
{
    static const char msg[] =
        "HTTP/1.1 503 Service Unavailable\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 5\r\n"
        "Connection: close\r\n\r\n"
        "busy\n";
    (void)send(fd, msg, sizeof(msg) - 1, MSG_NOSIGNAL);
    close(fd);
}

static void format_peer_ip(const struct sockaddr_storage *ss, char out[INET6_ADDRSTRLEN])
{
    out[0] = '\0';
    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)ss;
        inet_ntop(AF_INET, &s4->sin_addr, out, INET6_ADDRSTRLEN);
    } else if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;
        inet_ntop(AF_INET6, &s6->sin6_addr, out, INET6_ADDRSTRLEN);
    }
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "  --bind <ip>                bind address (default ::)\n"
            "  --iface <dev>              SO_BINDTODEVICE interface restriction\n"
            "  --port <0..65535>          listen port (default 0)\n"
            "  --token <hex>              shared auth token (16..127 chars)\n"
            "  --token-file <path>        read auth token from file (preferred)\n"
            "  --client-ip <ip>           restrict requests to peer IP\n"
            "  --allowed-origin-host <h>  restrict CORS Origin host\n"
            "  --cert <pem> --key <pem>   enable HTTPS/TLS mode\n"
            "  --state-file <path>        write pid/port/proto/ready atomically\n"
            "  --unlink-token             unlink --token-file on exit\n"
            "  --cleanup-nft-table <name> delete inet nft table on exit\n"
            "  --idle-timeout <1..300>    exit after idle seconds (default 30)\n"
            "  --max-lifetime <5..600>    hard lifetime seconds (default 120)\n"
            "  --max-duration <1..60>     per-transfer cap seconds (default 30)\n",
            prog);
}

static int parse_args(int argc, char **argv, struct st_config *cfg)
{
    int i;

    memset(cfg, 0, sizeof(*cfg));
    cfg->bind_addr = "::";
    cfg->port = 0;
    cfg->idle_timeout_s = 30;
    cfg->max_lifetime_s = 120;
    cfg->max_duration_s = 30;
    cfg->proto = "http";

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(argv[0]);
            exit(0);
        }
        if (strcmp(a, "--unlink-token") == 0) {
            cfg->unlink_token = 1;
            continue;
        }
        if (i + 1 >= argc) {
            fprintf(stderr, "lg6151m-speedtestd: missing value for %s\n", a);
            return -1;
        }
        const char *v = argv[++i];
        if (strcmp(a, "--bind") == 0)
            cfg->bind_addr = v;
        else if (strcmp(a, "--iface") == 0)
            cfg->iface = v;
        else if (strcmp(a, "--port") == 0) {
            if (parse_int_range(v, 0, 65535, &cfg->port) != 0)
                return -1;
        } else if (strcmp(a, "--token") == 0)
            cfg->token_arg = v;
        else if (strcmp(a, "--token-file") == 0)
            cfg->token_file = v;
        else if (strcmp(a, "--client-ip") == 0)
            cfg->client_ip = v;
        else if (strcmp(a, "--allowed-origin-host") == 0)
            cfg->allowed_origin_host = v;
        else if (strcmp(a, "--cert") == 0)
            cfg->cert_path = v;
        else if (strcmp(a, "--key") == 0)
            cfg->key_path = v;
        else if (strcmp(a, "--state-file") == 0)
            cfg->state_file = v;
        else if (strcmp(a, "--cleanup-nft-table") == 0) {
            if (!valid_nft_table_name(v)) {
                fprintf(stderr, "lg6151m-speedtestd: invalid --cleanup-nft-table name\n");
                return -1;
            }
            cfg->cleanup_nft_table = v;
        } else if (strcmp(a, "--idle-timeout") == 0) {
            if (parse_int_range(v, 1, 300, &cfg->idle_timeout_s) != 0)
                return -1;
        } else if (strcmp(a, "--max-lifetime") == 0) {
            if (parse_int_range(v, 5, 600, &cfg->max_lifetime_s) != 0)
                return -1;
        } else if (strcmp(a, "--max-duration") == 0) {
            if (parse_int_range(v, 1, 60, &cfg->max_duration_s) != 0)
                return -1;
        } else {
            fprintf(stderr, "lg6151m-speedtestd: unknown option: %s\n", a);
            return -1;
        }
    }

    if ((cfg->cert_path && !cfg->key_path) || (!cfg->cert_path && cfg->key_path)) {
        fprintf(stderr, "lg6151m-speedtestd: --cert and --key must be provided together\n");
        return -1;
    }
    if (cfg->cert_path && cfg->key_path) {
        cfg->use_tls = 1;
        cfg->proto = "https";
    }
    return 0;
}

int main(int argc, char **argv)
{
    int listen_fd = -1;
    int bound_port = 0;
    struct sigaction sa;
    pthread_attr_t attr;
    int attr_ok = 0;
    int i;

    if (parse_args(argc, argv, &g_cfg) != 0)
        return 2;
    if (load_token(&g_cfg) != 0)
        return 2;

    signal(SIGPIPE, SIG_IGN);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    for (i = 0; i < ST_MAX_CONNS; i++)
        g_slots[i].fd = -1;

    {
        int chlen = snprintf((char *)g_chunk_frame, 16, "%zx\r\n", (size_t)ST_PAYLOAD_SIZE);
        if (chlen <= 0 || chlen >= 16)
            return 1;
        g_chunk_hdr_len = (size_t)chlen;
        st_fill_payload(g_chunk_frame + g_chunk_hdr_len, ST_PAYLOAD_SIZE, 0x4c47363135314d56ULL);
        g_chunk_frame[g_chunk_hdr_len + ST_PAYLOAD_SIZE] = '\r';
        g_chunk_frame[g_chunk_hdr_len + ST_PAYLOAD_SIZE + 1] = '\n';
        g_chunk_frame_len = g_chunk_hdr_len + ST_PAYLOAD_SIZE + 2;
    }
    g_payload_memfd = init_payload_memfd(g_chunk_frame + g_chunk_hdr_len,
                                         ST_PAYLOAD_SIZE, ST_MEMFD_SIZE);

    if (init_tls(&g_cfg) != 0)
        return 1;

    listen_fd = open_listen_socket(&g_cfg, &bound_port);
    if (listen_fd < 0) {
        if (g_ssl_ctx)
            SSL_CTX_free(g_ssl_ctx);
        return 1;
    }

    g_start_ms = now_mono_ms();
    touch_activity();

    {
        struct st_cpu_sample init_s;
        int valid = 0;
        read_proc_stat_sample(&init_s, &valid);
        if (valid) {
            g_cpu_prev = init_s;
            g_cpu_have_prev = 1;
        }
    }

    if (pthread_attr_init(&attr) == 0) {
        (void)pthread_attr_setstacksize(&attr, ST_WORKER_STACK_SIZE);
        attr_ok = 1;
    }

    if (write_state_file(&g_cfg, bound_port) != 0) {
        fprintf(stderr, "lg6151m-speedtestd: failed to write state file\n");
        close(listen_fd);
        if (attr_ok)
            pthread_attr_destroy(&attr);
        if (g_ssl_ctx)
            SSL_CTX_free(g_ssl_ctx);
        return 1;
    }

    fprintf(stderr, "lg6151m-speedtestd: listening proto=%s port=%d\n", g_cfg.proto, bound_port);
    fflush(stderr);

    uint64_t idle_ms = (uint64_t)g_cfg.idle_timeout_s * 1000ULL;
    uint64_t life_ms = (uint64_t)g_cfg.max_lifetime_s * 1000ULL;

    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        struct pollfd pfd;
        int prc;
        uint64_t now;

        reap_finished_slots();

        now = now_mono_ms();
        if ((now - g_start_ms) >= life_ms)
            break;
        if (atomic_load_explicit(&g_active_conns, memory_order_relaxed) == 0 &&
            (now - atomic_load_explicit(&g_last_activity_ms, memory_order_relaxed)) >= idle_ms) {
            break;
        }

        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        prc = poll(&pfd, 1, 200);
        if (prc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (prc == 0 || !(pfd.revents & POLLIN))
            continue;

        struct sockaddr_storage ss;
        socklen_t slen = sizeof(ss);
        int cfd = accept4(listen_fd, (struct sockaddr *)&ss, &slen, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            continue;
        }

        int slot_idx = -1;
        pthread_mutex_lock(&g_slots_mu);
        for (i = 0; i < ST_MAX_CONNS; i++) {
            if (!g_slots[i].used) {
                g_slots[i].used = 1;
                g_slots[i].joined = 0;
                g_slots[i].fd = cfd;
                format_peer_ip(&ss, g_slots[i].peer_ip);
                slot_idx = i;
                break;
            }
        }
        pthread_mutex_unlock(&g_slots_mu);

        if (slot_idx < 0) {
            send_busy_and_close(cfd);
            continue;
        }

        touch_activity();
        int trc = pthread_create(&g_slots[slot_idx].tid,
                                 attr_ok ? &attr : NULL,
                                 worker_main, &g_slots[slot_idx]);
        if (trc != 0) {
            pthread_mutex_lock(&g_slots_mu);
            g_slots[slot_idx].used = 0;
            g_slots[slot_idx].joined = 0;
            g_slots[slot_idx].fd = -1;
            pthread_mutex_unlock(&g_slots_mu);
            send_busy_and_close(cfd);
        }
    }

    atomic_store_explicit(&g_stop, 1, memory_order_relaxed);
    close(listen_fd);
    shutdown_all_slots();

    if (attr_ok)
        pthread_attr_destroy(&attr);
    if (g_payload_memfd >= 0) {
        close(g_payload_memfd);
        g_payload_memfd = -1;
    }
    if (g_ssl_ctx)
        SSL_CTX_free(g_ssl_ctx);
    if (g_cfg.cleanup_nft_table && g_cfg.cleanup_nft_table[0])
        cleanup_nft_table_exec(g_cfg.cleanup_nft_table);
    if (g_cfg.unlink_token && g_cfg.token_file && g_cfg.token_file[0])
        unlink(g_cfg.token_file);
    if (g_cfg.state_file && g_cfg.state_file[0])
        unlink(g_cfg.state_file);

    return 0;
}
