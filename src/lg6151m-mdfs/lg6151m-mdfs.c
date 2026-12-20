/* lg6151m-mdfs - V5-owned CCCI file-service daemon.
 *
 * Original code, MIT. The modem asks the AP for file operations over the
 * "ccci_fs" character port (port_cfg.c:63-65: CCCI_FS_TX/CCCI_FS_RX, minor 1,
 * PORT_F_USER_HEADER, plus one extra word in the header region -
 * port_proxy.c:217-218). The vendor daemon that serves it (ccci_fsd) is what
 * this replaces.
 *
 * Round 1 is a capture instrument: it holds the port, decodes the framing and
 * prints every request with its op id and payload, so the op numbering comes
 * from the modem instead of from a guess. Answering is opt-in per op
 * (--echo OP[,OP...] / --echo-all) and is a probe, not an implementation.
 *
 * The port tolerates the absence of a client - the driver only drops messages
 * for ports in a fixed list that excludes CCCI_FS_RX (port_char.c:184-196) - so
 * the daemon may be restarted without stopping the modem. It is still started
 * before the modem, because the modem waits for its file service during boot.
 *
 * Exit codes: 0 clean, 2 device open, 3 write, 4 read, 5 usage.
 */
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "fs_binregion.h"
#include "fs_msg.h"
#include "fs_serve.h"
#include "port_write.h"
#include "lg_ccci.h"

#define LG_MDFS_VERSION "0.2.0"
#define DEFAULT_NODE "/dev/ccci_fs"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static long now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

static void print_hex(const uint8_t *p, size_t n, size_t cap)
{
    size_t i;
    size_t lim = n > cap ? cap : n;

    for (i = 0; i < lim; i++)
        printf("%02x", p[i]);
    if (n > cap)
        printf("...");
}

static long now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long)ts.tv_sec * 1000L + (long)(ts.tv_nsec / 1000000L);
}

/* The file-service port has to be configured before it delivers anything.
 * The vendor daemon opens /dev/ccci_fs and issues this request in the same
 * millisecond, immediately before the modem's first 0x1001 frame arrives (the
 * one captured vendor boot, t=7.682 s: _local/evidence/2026-11-13-ccci-daemons/
 * a18-dev7-vendor-fsd.log). Without it the port is open and silent - measured
 * 2026-11-14, a cell with the port open for 40 s served ops=0 and the modem
 * parked at md1:2, while the vendor pair on the same boot reached md1:4 in 4 s.
 *
 * _IOR('C', 1, 68): the driver fills a 68-byte configuration block. The block
 * is logged, not interpreted - the served contract does not depend on it yet,
 * and a request this direction can only write into our own buffer. */
#define CCCI_IOC_FS_CFG 0x8044301UL
#define CCCI_FS_CFG_BYTES 68

static void port_configure(int fd)
{
    uint8_t cfg[CCCI_FS_CFG_BYTES];
    size_t i;

    memset(cfg, 0, sizeof cfg);
    if (ioctl(fd, CCCI_IOC_FS_CFG, cfg) != 0) {
        printf("mdfs.portcfg=failed %s\n", strerror(errno));
        fflush(stdout);
        return;
    }
    printf("mdfs.portcfg=ok bytes=");
    for (i = 0; i < sizeof cfg; i++)
        printf("%02x", cfg[i]);
    printf("\n");
    fflush(stdout);
}

/* The vendor daemon waits for the modem's first handshake before it opens the
 * file-service port (measured: port open at 7.755 s, right after HS1), and the
 * port is a data queue, so opening it early costs the boot its credits. */
static int md1_state(void)
{
    FILE *f = fopen("/sys/kernel/ccci/boot", "r");
    int v = -1;

    if (f == NULL)
        return -1;
    if (fscanf(f, "md1:%d", &v) != 1)
        v = -1;
    fclose(f);
    return v;
}

/* The vendor daemon keeps the MD status node open and drains it for the whole
 * boot (measured: md_status_fd=3, opened before the file-service port). The
 * node reports one event per modem state change and the FSM expects a reader. */
static void *status_thread(void *arg)
{
    const char *node = (const char *)arg;
    int fd = open(node, O_RDONLY);

    if (fd < 0) {
        printf("mdfs.status=open %s: %s\n", node, strerror(errno));
        return NULL;
    }
    printf("mdfs.status=open %s ok\n", node);
    fflush(stdout);
    while (!g_stop) {
        uint8_t ev[256];
        ssize_t n = read(fd, ev, sizeof ev);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            printf("mdfs.status=read %s\n", strerror(errno));
            fflush(stdout);
            (void)sleep(1);
            continue;
        }
        if (n == 0) {
            printf("mdfs.status=eof %s\n", node);
            fflush(stdout);
            break;
        }
    }
    (void)close(fd);
    return NULL;
}

/* Every write on the reply path is bounded: the port is a ring, and a full
 * one blocks write(2) - measured at about 58 s on this board, which is a
 * file service that has stopped reading while the modem waits on it. The
 * modem times a request out in a fraction of a millisecond, so a reply that
 * cannot go out in 200 ms is already lost; give up on it and keep reading. */
#define PORT_WRITE_MS 200

/* The file service's writer. A reply that does not fit one frame is a stream:
 * the port takes 3,476 bytes per write, so every frame is a write of its own
 * and they must go out in order. A frame that does not go out ends the
 * stream - half a record is a record the modem will reject anyway - and says
 * so, because a silent short stream reads exactly like a slow one. */
static int on_emit(void *ctx, const uint8_t *buf, size_t len)
{
    int fd = *(int *)ctx;
    size_t n = port_write_bounded(fd, buf, len, PORT_WRITE_MS);

    if (n != len) {
        printf("mdfs.shortwrite want=%zu got=%zu\n", len, n);
        return -1;
    }
    return 0;
}

/* A frame that arrives in pieces is the one event the op log cannot show: the
 * next rx line is late by however long the modem takes to send the rest, and a
 * port that has gone idle looks exactly the same. Name it where it happens. */
static void on_frag(size_t got, uint32_t want)
{
    printf("mdfs.frag got=%zu want=%u t=%ldms\n", got, want, now_ms());
    fflush(stdout);
}

/* The port must be opened while the modem is booting - not before and not
 * after. The driver's queue for this port belongs to the modem session, so an
 * fd opened before DO_START_MD reads a queue that is never filled (measured
 * 2026-11-14: --no-wait, port open at t=0, forty seconds of silence, ops=0),
 * and one opened after the modem has given up on its file service is already
 * too late (the same swap with the old wait: thirty seconds of silence, the
 * modem parked at md1:2, ops=0).
 *
 * The rule this replaces was circular. It waited for HS1 (md1:3) because the
 * vendor's port open lands at 7.755 s "right after HS1", but the modem only
 * reaches HS1 once a client is reading the port: with the port closed it sits at
 * md1:2 for as long as anyone watches, which is what every measured cell did
 * while the vendor pair on the same boot reached md1:4 in four seconds. What the
 * vendor trace actually shows is the order, not the instant: md start (1),
 * status node, port open while the modem is at 2, and the modem's first 0x1001
 * frame in the same millisecond as the open.
 *
 * So: wait for a low state (the previous session's 4 is not this boot's), then
 * for the start (>= 1), then open. Both bounded by the caller's timeout. */
static void wait_for_ready(int timeout_ms)
{
    int i;
    int seen_low = 0;

    /* /sys/kernel/ccci/boot can still carry the state the previous session left
     * behind when this runs at 3 s, so a bare ">= 3" returns immediately and the
     * port opens before the modem has even been powered - the one ordering the
     * measurement above forbids. Require the low state first, then the HS1
     * transition; both are bounded by the caller's timeout. */
    for (i = 0; i < timeout_ms / 20 && !g_stop; i++) {
        int st = md1_state();

        if (!seen_low) {
            if (st >= 0 && st <= 2)
                seen_low = 1;
        } else if (st >= 2) {
            /* md1:2 is the modem's own boot stage: it is the transition after
             * the start, and the vendor opens the port between 1 and 3 while
             * the modem sits at 2. Opening at 1 is still the previous stage and
             * the fd reads a queue the modem has not initialised yet (measured
             * 2026-11-14: port open at md1=1, forty seconds of silence, ops=0,
             * modem parked at md1:2). */
            return;
        }
        {
            struct timespec ts;

            ts.tv_sec = 0;
            ts.tv_nsec = 20000000L; /* 20 ms */
            (void)nanosleep(&ts, NULL);
        }
    }
}

static int add_ops(const char *list, uint32_t *ops, size_t *n, size_t cap)
{
    const char *p = list;

    while (*p != '\0') {
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 0);

        if (end == p || v > 0xFFFFFFFFul)
            return 0;
        if (*n < cap)
            ops[(*n)++] = (uint32_t)v;
        p = end;
        while (*p == ',' || *p == ' ')
            p++;
    }
    return 1;
}

static int parse_ulong_arg(const char *flag, const char *s,
                           unsigned long max_val, unsigned long *out)
{
    char *end = NULL;
    unsigned long v;

    if (s == NULL || s[0] == '\0' || s[0] == '-' || s[0] == '+' ||
        isspace((unsigned char)s[0])) {
        fprintf(stderr, "lg6151m-mdfs: invalid %s: %s\n", flag, s ? s : "(null)");
        return 0;
    }
    errno = 0;
    v = strtoul(s, &end, 0);
    if (errno == ERANGE || end == s || *end != '\0' || v > max_val) {
        fprintf(stderr, "lg6151m-mdfs: invalid %s: %s\n", flag, s);
        return 0;
    }
    *out = v;
    return 1;
}

int main(int argc, char **argv)
{
    /* The modem times a request out in a fraction of a millisecond (its own
     * trace prints spend:<us> per op), so the only latency worth recording is
     * the one that went over that line. */
    long slow_us = 0;
    int slow_n = 0;

    /* Replies must go out before the log line does: a per-request flush to
     * /data cost about a millisecond, and the modem times a request out well
     * below that. */
    static char outbuf[1u << 16];

    setvbuf(stdout, outbuf, _IOFBF, sizeof outbuf);

    const char *node = DEFAULT_NODE;
    uint32_t echo_ops[8];
    size_t n_echo = 0;
    int echo_all = 0;
    int verbose = 0;
    int quiet = 0;
    int once = 0;
    int serve = 0;
    int no_wait = 0;
    int no_status = 0;
    struct fs_server srv;
    size_t dump = 96;
    unsigned reply_delay_us = 0;
    long exit_after = 0;
    long seen = 0;
    int fd;
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--version")) {
            printf("lg6151m-mdfs %s (source-built CCCI file-service daemon)\n",
                   LG_MDFS_VERSION);
            return 0;
        } else if (!strcmp(argv[i], "--node") && i + 1 < argc) {
            node = argv[++i];
        } else if (!strcmp(argv[i], "--serve")) {
            serve = 1;
        } else if (!strcmp(argv[i], "--no-wait")) {
            no_wait = 1;
        } else if (!strcmp(argv[i], "--no-status-node")) {
            /* /dev/ccci_md1_sta may be one queue for the whole FSM: the
             * bootstrap holds the monitor node for the life of the boot, and a
             * second reader that opens the status node *before* the modem is
             * started is a bench question, not a default (2026-11-14). */
            no_status = 1;
        } else if (!strcmp(argv[i], "--log-only")) {
            n_echo = 0;
            echo_all = 0;
        } else if (!strcmp(argv[i], "--echo-all")) {
            echo_all = 1;
        } else if (!strcmp(argv[i], "--echo") && i + 1 < argc) {
            if (!add_ops(argv[++i], echo_ops, &n_echo,
                         sizeof echo_ops / sizeof echo_ops[0])) {
                fprintf(stderr, "lg6151m-mdfs: bad op list\n");
                return 5;
            }
        } else if (!strcmp(argv[i], "--dump") && i + 1 < argc) {
            unsigned long v = 0;

            if (!parse_ulong_arg("--dump", argv[++i], ULONG_MAX, &v))
                return 5;
            dump = (size_t)v;
        } else if (!strcmp(argv[i], "--refuse-delay-us") && i + 1 < argc) {
            /* An instrument, not a behaviour: see fs_set_refuse_delay. */
            unsigned long v = 0;

            if (!parse_ulong_arg("--refuse-delay-us", argv[++i], UINT_MAX, &v))
                return 5;
            fs_set_refuse_delay((unsigned)v);
        } else if (!strcmp(argv[i], "--delay-us") && i + 1 < argc) {
            /* Hold every reply back by this much. The vendor daemon is about
             * 3 ms slower per request than this one, and a modem boot that
             * reaches the same trace line 1 s earlier than the vendor's takes a
             * different branch there; this makes the pace match so a cell can
             * say whether the branch depends on it. Zero is the shipping
             * value. */
            unsigned long v = 0;

            if (!parse_ulong_arg("--delay-us", argv[++i], UINT_MAX, &v))
                return 5;
            reply_delay_us = (unsigned)v;
        } else if (!strcmp(argv[i], "--reuse-handles")) {
            /* Number handles the vendor's way - slot + 1, reused on close. This
             * is the shipped rule now, so the flag only states it explicitly;
             * --no-reuse-handles selects this daemon's own counter, which is the
             * instrument a cell uses to measure the difference. */
            fs_set_reuse_handles(1);
        } else if (!strcmp(argv[i], "--no-reuse-handles")) {
            fs_set_reuse_handles(0);
        } else if (!strcmp(argv[i], "--roots") && i + 1 < argc) {
            fs_path_set_prefix(argv[++i]);
        } else if (!strcmp(argv[i], "--binregion") && i + 1 < argc) {
            fs_binregion_set_dir(argv[++i]);
        } else if (!strcmp(argv[i], "--verbose")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "--quiet")) {
            quiet = 1;
        } else if (!strcmp(argv[i], "--once")) {
            once = 1;
        } else if (!strcmp(argv[i], "--exit-after") && i + 1 < argc) {
            unsigned long v = 0;

            if (!parse_ulong_arg("--exit-after", argv[++i], (unsigned long)LONG_MAX, &v))
                return 5;
            exit_after = (long)v;
        } else {
            fprintf(stderr,
                    "usage: lg6151m-mdfs [--node PATH] [--roots DIR] "
                    "[--binregion DIR] [--log-only] "
                    "[--echo OP[,OP...]] [--echo-all] [--dump N] [--verbose] "
                    "[--quiet] [--serve] [--no-wait] [--no-status-node] "
                    "[--once] [--exit-after N] [--refuse-delay-us N] "
                    "[--reuse-handles|--no-reuse-handles]\n");
            return 5;
        }
    }

    {
        struct sigaction sa;

        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
    }

    if (serve && !no_status) {
        pthread_t thr;

        if (pthread_create(&thr, NULL, status_thread,
                           (void *)"/dev/ccci_md1_sta") == 0)
            pthread_detach(thr);
    }
    if (serve && !no_wait) {
        printf("mdfs.wait=start md1=%d\n", md1_state());
        fflush(stdout);
        wait_for_ready(30000);
        printf("mdfs.wait=done md1=%d\n", md1_state());
        fflush(stdout);
    }
    fd = open(node, O_RDWR);
    if (fd < 0) {
        printf("mdfs.error=open %s: %s\n", node, strerror(errno));
        return 2;
    }
    port_configure(fd);
    fs_server_init(&srv);
    fs_serve_set_talk(!quiet);
    ccci_frame_frag_hook = quiet ? NULL : on_frag;
    printf("mdfs.version=%s node=%s echo=%s all=%d ops=%zu table=%zu serve=%d\n",
           LG_MDFS_VERSION, node, n_echo ? "yes" : "no", echo_all, n_echo,
           fs_op_count(), serve);
    /* Only a bench sets this; it says so, because a reply built against a
     * fixture tree is not a reply built against the device's NVRAM. */
    if (fs_path_prefix()[0] != '\0')
        printf("mdfs.roots=%s (bench: every FsRootDir under this prefix)\n",
               fs_path_prefix());
    /* The bin region is where 0x1021 reads from; naming it costs one line and
     * saves a boot when a cell's tree moves. */
    printf("mdfs.binregion=%s\n", fs_binregion_dir());
    fflush(stdout);

    /* A frame can be larger than any stack area worth reserving, and the
     * driver splits one across reads (see ccci_frame_read), so the rx and reply
     * areas live in BSS and the loop only ever sees whole frames. */
    while (!g_stop) {
        static uint8_t buf[CCCI_PORT_MAX];
        static uint8_t reply[CCCI_PORT_MAX];
        struct fs_msg_view msg;
        ssize_t n;

        n = ccci_frame_read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            printf("mdfs.error=read: %s\n", strerror(errno));
            close(fd);
            return 4;
        }
        if (n == 0)
            continue;
        seen++;
        if (fs_msg_parse(buf, (size_t)n, &msg) != 0) {
            printf("mdfs.error=short len=%zd hdr=", n);
            print_hex(buf, (size_t)n, 32);
            printf("\n");
            fflush(stdout);
            if (once)
                break;
            continue;
        }
        fs_msg_note_request(lg_ccci_rd32(buf + 8), lg_ccci_rd32(buf + 12));
        if (!quiet) {
            printf("mdfs.rx t=%ldms n=%ld slot=%u op=0x%x name=%s len=%zu "
                   "ch=0x%x frm=%u raw=",
                   now_ms(), seen, msg.slot, msg.op_id, fs_op_name(msg.op_id),
                   (size_t)n, msg.channel, msg.frame_len);
            print_hex(buf, (size_t)n, verbose ? 128 : dump);
            printf("\n");
        }

        if (serve) {
            long t0 = now_us();
            size_t rlen;

            srv.streamed = 0;
            if (reply_delay_us) {
                struct timespec ts;

                ts.tv_sec = (time_t)(reply_delay_us / 1000000u);
                ts.tv_nsec = (long)(reply_delay_us % 1000000u) * 1000L;
                while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
                    ;
            }
            rlen = fs_serve_emit(&srv, buf, (size_t)n, reply, sizeof reply,
                                 on_emit, &fd);
            long t1 = now_us();
            long dt;

            if (rlen == 0 && srv.streamed == 0) {
                /* A request with no reply leaves an rx line and nothing else,
                 * which reads exactly like a request that was never answered
                 * on purpose. Name it. */
                printf("mdfs.noreply op=0x%x len=%zu\n", msg.op_id, (size_t)n);
                fflush(stdout);
            } else if (rlen != 0) {
                size_t w = port_write_bounded(fd, reply, rlen, PORT_WRITE_MS);

                if (w != rlen) {
                    printf("mdfs.error=write got=%zu want=%zu\n", w, rlen);
                    fflush(stdout);
                }
            }
            dt = now_us() - t0;
            if (dt > 500) {
                long served = t1 - t0;

                slow_n++;
                if (dt > slow_us)
                    slow_us = dt;
                printf("mdfs.slow us=%ld serve_us=%ld write_us=%ld op=0x%x "
                       "len=%zu\n",
                       dt, served, dt - served, msg.op_id, rlen);
                fflush(stdout);
            }
            /* The log is buffered so a log write never delays a reply; flush it
             * often enough that a killed daemon leaves the tail behind. */
            if ((seen & 31) == 0) {
                printf("mdfs.tick n=%ld served=%u failed=%u\n", seen,
                       srv.served, srv.failed);
                fflush(stdout);
            }
            if (once || (exit_after > 0 && seen >= exit_after))
                break;
            continue;
        }
        {
            int want = echo_all;
            uint32_t zero = 0;
            size_t len;

            for (i = 0; !want && (size_t)i < n_echo; i++) {
                if (echo_ops[i] == msg.op_id)
                    want = 1;
            }
            if (!want)
                goto next;
            /* probe only: echo the op id and one zero word */
            len = fs_msg_build_reply(reply, sizeof reply, msg.slot, msg.op_id,
                                     (const uint8_t *)&zero, sizeof zero);
            if (len == 0) {
                printf("mdfs.error=build op=0x%x\n", msg.op_id);
                fflush(stdout);
            } else if (write(fd, reply, len) != (ssize_t)len) {
                printf("mdfs.error=write op=0x%x: %s\n", msg.op_id,
                       strerror(errno));
                fflush(stdout);
                close(fd);
                return 3;
            } else if (!quiet) {
                printf("mdfs.tx op=0x%x slot=%u words=1 len=%zu\n", msg.op_id,
                       msg.slot, len);
                fflush(stdout);
            }
        }
next:
        if (once || (exit_after > 0 && seen >= exit_after))
            break;
    }

    printf("mdfs.exit=clean seen=%ld slow=%d worst_us=%ld\n", seen, slow_n,
           slow_us);
    fflush(stdout);
    close(fd);
    return 0;
}
