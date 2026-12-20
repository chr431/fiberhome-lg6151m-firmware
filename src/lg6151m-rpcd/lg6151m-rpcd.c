/* lg6151m-rpcd - V5-owned CCCI RPC responder.
 *
 * Original code, MIT. The kernel answers most modem RPC requests itself
 * (port_rpc.c); exactly three op ids are passed to user space on the
 * "ccci_rpc" character device (port_rpc.c:1587-1594):
 *
 *   0x400f  IPC_RPC_QUERY_AP_SYS_PROPERTY   AP system property query
 *   0x4010  IPC_RPC_SAR_TABLE_IDX_QUERY_OP  SAR table index
 *   0x4014  IPC_RPC_AMMS_DRDI_CONTROL       AMMS v3 DRDI control
 *
 * The port is PORT_F_USER_HEADER: the 16-byte CCCI header is part of what user
 * space reads and part of what it must write back (common/lg_ccci.h). The
 * device is opened once and held - the kernel tracks a usage count per port,
 * and the FSM treats a vanished client as a stop
 * (docs/investigations/ccci-rpcd-fsd.md E3).
 *
 * Answering is opt-in per op id: --answer 0x4014 answers that op, --answer-all
 * answers everything the table knows. Without either the daemon is a pure
 * measurement instrument.
 *
 * A host bench runs the same responder against the same recorded requests:
 * --node is a pty, --img-node a fixture file carrying a md1drdi header, and
 * --window anon puts the copies in an anonymous buffer because a pty has no
 * SMEM behind it. Nothing about the answer changes - the window's content is
 * the one thing a bench cannot compare, and it is compared on the device.
 * tools/devkit/fsd_replay.py --port rpc is that bench.
 *
 * Exit codes: 0 clean, 2 device open, 3 write, 4 read, 5 usage.
 */
#define _POSIX_C_SOURCE 200809L
/* MAP_ANONYMOUS, for the bench window below: glibc hides it behind this. */
#define _DEFAULT_SOURCE 1

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "port_write.h"

#include "drdi.h"
#include "rpc_msg.h"
#include "lg_ccci.h"

#define LG_RPCD_VERSION "0.8.0"
#define DEFAULT_IMG_NODE "/dev/block/md1img"

struct drdi_state {
    int img_fd;
    uint64_t img_base;
    uint32_t img_size;
    uint8_t *win;
    int ready;
    uint32_t slots; /* region count of the last init command */
    int latch;      /* the modem's copy flag, set by a copy with flag 1 */
};
#define DEFAULT_NODE "/dev/ccci_rpc"
/* The vendor client also holds the MD status node for the life of the boot
 * (measured with a syscall trace, 2026-11-13). A boot whose only CCCI client is
 * /dev/ccci_rpc stalls at md1:3 - the FSM is still in HS1 when the modem
 * reports ready, and ccci_fsm.c:154 drops that event. */
#define DEFAULT_STATUS_NODE "/dev/ccci_md1_sta"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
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

/* Drain the MD status node in the background. The node reports one event per
 * modem state change; the client has to keep reading it, so the thread never
 * gives up the descriptor even when a read fails. */
static void *status_thread(void *arg)
{
    const char *node = (const char *)arg;
    int fd;

    fd = open(node, O_RDONLY);
    if (fd < 0) {
        printf("rpcd.status=open %s: %s\n", node, strerror(errno));
        fflush(stdout);
        return NULL;
    }
    printf("rpcd.status=open %s ok\n", node);
    fflush(stdout);
    while (!g_stop) {
        uint8_t ev[256];
        ssize_t n = read(fd, ev, sizeof ev);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            printf("rpcd.status=read %s\n", strerror(errno));
            fflush(stdout);
            (void)sleep(1);
            continue;
        }
        if (n == 0) {
            printf("rpcd.status=eof %s\n", node);
            fflush(stdout);
            break;
        }
        printf("rpcd.status n=%zd event=%u", n,
               n >= 4 ? (unsigned)lg_ccci_rd32(ev) : 0u);
        if (n >= 8)
            printf(" arg=%u", (unsigned)lg_ccci_rd32(ev + 4));
        printf(" raw=");
        print_hex(ev, (size_t)n, 32);
        printf("\n");
        fflush(stdout);
    }
    printf("rpcd.status=closed\n");
    fflush(stdout);
    (void)close(fd);
    return NULL;
}

/* CRC-32 (IEEE, reflected) over one copied range: the boot evidence records it
 * so a wrong slot parse shows up as a wrong checksum instead of a silent stall.
 * Bitwise on purpose - it runs 49 times per boot, not in a hot loop. */
static uint32_t crc32_of(const uint8_t *p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int b;

    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

/* The SAR table id query, op 0x4010. The modem sends it immediately after the
 * DRDI burst and the vendor answers two four-byte packets of zeros (captured
 * reply: op|0xffff0000, count 2, {4,0,0,0,0}, {4,0,0,0,0} - 40 bytes on the
 * wire). Evidence: docs/investigations/ccci-rpcd-fsd.md E10. */
static int answer_sar(struct rpc_reply *out)
{
    static const uint8_t zero[4] = { 0, 0, 0, 0 };

    if (rpc_reply_add(out, zero, sizeof zero) != 0)
        return -1;
    if (rpc_reply_add(out, zero, sizeof zero) != 0)
        return -1;
    return 0;
}

/* The AMMS v3 DRDI control answer. Two commands share the op id (measured on
 * hardware and read out of the vendor responder, 2026-11-13):
 *
 *   init  remembers the region count and answers version 3 - it copies nothing
 *   copy  carries one 12-byte { src, dst, len } slot per region and this
 *         responder executes every non-zero slot into window + dst, exactly as
 *         the vendor does (lseek src + image base, read len)
 *
 * The reply is eight bytes { status, seq, 0, 0, ver, 0, err, 0 }: ver is 3 for
 * init and 0x00/0xff for copy depending on the request's flag, and status is
 * 0xff when no slot carried data, because that is what the vendor's own
 * "nothing copied yet" state produces. Evidence:
 * docs/investigations/ccci-rpcd-fsd.md E9. */
static int answer_drdi(const struct rpc_msg_view *msg, struct rpc_reply *out,
                       struct drdi_state *ds)
{
    uint8_t status[4] = { 0, 0, 0, 0 };
    uint8_t data[8] = { 0, 0, 0, 0, 3, 0, 0, 0 };
    struct drdi_plan plan;
    uint32_t slots = ds != NULL ? ds->slots : 0;
    uint32_t i;
    int rc;

    if (msg->data_len < 12)
        return -1;
    rc = drdi_parse(msg->data, msg->data_len, ds ? ds->img_size : 0, slots,
                    &plan);
    if (rc != 0) {
        /* reject in the vendor's own encoding: -1 malformed, -2 out of range */
        status[0] = (uint8_t)(rc == -2 ? 0xFE : 0xFF);
        data[6] = 0xFF;
        return (rpc_reply_add(out, status, sizeof status) == 0 &&
                rpc_reply_add(out, data, sizeof data) == 0) ? 0 : -1;
    }
    data[1] = plan.seq;
    if (plan.cmd == 2u) {
        uint32_t done = 0;

        data[4] = plan.version == 1u ? 0x00 : 0xFF;
        if (ds != NULL && ds->ready && !ds->latch) {
            for (i = 0; i < plan.ncopy; i++) {
                const struct drdi_copy *req = &plan.copy[i];

                if (req->len == 0)
                    continue;
                if (drdi_copy_run(ds->img_fd, ds->img_base, ds->win, req) !=
                    0) {
                    printf("rpcd.drdi=copy failed src=0x%x dst=%u len=%u: %s\n",
                           req->src, req->dst, req->len, strerror(errno));
                    status[0] = 0xFF;
                    data[6] = 0xFF;
                    break;
                }
                printf("rpcd.drdi=slot seq=%u i=%u src=0x%x dst=%u "
                       "len=%u crc=%08x\n",
                       plan.seq, i, req->src, req->dst, req->len,
                       crc32_of(ds->win + req->dst, req->len));
                done++;
            }
            if (status[0] == 0) {
                if (done > 0) {
                    ds->latch = plan.version == 1u;
                } else {
                    /* the vendor answers 0xff when its copy state is still the
                     * one the init command left behind */
                    status[0] = 0xFF;
                }
            }
        } else if (ds != NULL && !ds->ready) {
            printf("rpcd.drdi=copy seq=%u refused (window not mapped)\n",
                   plan.seq);
            status[0] = 0xFF;
        }
        if (ds != NULL && ds->ready) {
            printf("rpcd.drdi=copy seq=%u slots=%u done=%u status=%u latch=%d\n",
                   plan.seq, plan.ncopy, done, status[0], ds ? ds->latch : 0);
            /* the flag poll closes the burst: record what the window holds so
             * the boot log can be diffed against the vendor's 49 reads */
            if (done > 0 && plan.version == 1u)
                printf("rpcd.drdi=window len=%u crc=%08x\n",
                       (unsigned)DRDI_WINDOW_LEN,
                       crc32_of(ds->win, DRDI_WINDOW_LEN));
            fflush(stdout);
        }
    } else {
        if (ds != NULL) {
            ds->slots = plan.count;
            ds->latch = 0;
            printf("rpcd.drdi=init seq=%u regions=%u\n", plan.seq, plan.count);
            fflush(stdout);
        }
    }
    if (rpc_reply_add(out, status, sizeof status) != 0)
        return -1;
    if (rpc_reply_add(out, data, sizeof data) != 0)
        return -1;
    return 0;
}

/* --answer a comma separated list of op ids; returns 1 when it parsed. */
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

int main(int argc, char **argv)
{
    const char *node = DEFAULT_NODE;
    const char *status_node = DEFAULT_STATUS_NODE;
    const char *img_node = DEFAULT_IMG_NODE;
    struct drdi_state drdi;
    int want_drdi = 1;
    pthread_t thr;
    int have_thr = 0;
    uint32_t answer_ops[8] = { RPC_OP_AMMS_DRDI_CONTROL,
                                RPC_OP_SAR_TABLE_IDX_QUERY };
    size_t n_answer = 2;
    int answer_all = 0;
    int verbose = 0;
    int quiet = 0;
    int once = 0;
    long exit_after = 0;
    long seen = 0;
    int anon_window = 0;
    int fd;
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--version")) {
            printf("lg6151m-rpcd %s (source-built CCCI RPC responder)\n",
                   LG_RPCD_VERSION);
            return 0;
        } else if (!strcmp(argv[i], "--node") && i + 1 < argc) {
            node = argv[++i];
        } else if (!strcmp(argv[i], "--img-node") && i + 1 < argc) {
            img_node = argv[++i];
        } else if (!strcmp(argv[i], "--no-drdi")) {
            want_drdi = 0;
        } else if (!strcmp(argv[i], "--window") && i + 1 < argc) {
            const char *what = argv[++i];

            if (!strcmp(what, "anon")) {
                anon_window = 1;
            } else if (strcmp(what, "port")) {
                fprintf(stderr, "lg6151m-rpcd: --window takes anon or port\n");
                return 5;
            }
        } else if (!strcmp(argv[i], "--status-node") && i + 1 < argc) {
            status_node = argv[++i];
        } else if (!strcmp(argv[i], "--no-status-node")) {
            status_node = NULL;
        } else if (!strcmp(argv[i], "--log-only")) {
            n_answer = 0;
            answer_all = 0;
        } else if (!strcmp(argv[i], "--answer-all")) {
            answer_all = 1;
        } else if (!strcmp(argv[i], "--answer") && i + 1 < argc) {
            if (!add_ops(argv[++i], answer_ops, &n_answer,
                         sizeof answer_ops / sizeof answer_ops[0])) {
                fprintf(stderr, "lg6151m-rpcd: bad op list\n");
                return 5;
            }
        } else if (!strcmp(argv[i], "--verbose")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "--quiet")) {
            quiet = 1;
        } else if (!strcmp(argv[i], "--once")) {
            once = 1;
        } else if (!strcmp(argv[i], "--exit-after") && i + 1 < argc) {
            exit_after = strtol(argv[++i], NULL, 0);
        } else {
            fprintf(stderr,
                    "usage: lg6151m-rpcd [--node PATH] [--status-node PATH] "
                    "[--no-status-node] [--img-node PATH] [--no-drdi] "
                    "[--window port|anon] [--log-only] "
                    "[--answer OP[,OP...]] [--answer-all] [--verbose] "
                    "[--quiet] [--once] [--exit-after N]\n");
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

    fd = open(node, O_RDWR);
    if (fd < 0) {
        printf("rpcd.error=open %s: %s\n", node, strerror(errno));
        return 2;
    }
    printf("rpcd.version=%s\n", LG_RPCD_VERSION);
    printf("rpcd.node=%s\n", node);
    printf("rpcd.answer=%s all=%d ops=%zu\n", n_answer ? "yes" : "no",
           answer_all, n_answer);
    printf("rpcd.status_node=%s\n", status_node ? status_node : "none");
    fflush(stdout);
    if (status_node != NULL &&
        pthread_create(&thr, NULL, status_thread, (void *)status_node) == 0) {
        have_thr = 1;
        (void)pthread_detach(thr);
    } else if (status_node != NULL)
        printf("rpcd.status=thread not started\n");

    memset(&drdi, 0, sizeof drdi);
    drdi.img_fd = -1;
    if (want_drdi) {
        drdi.img_fd = open(img_node, O_RDONLY);
        if (drdi.img_fd < 0) {
            printf("rpcd.drdi=image open %s: %s\n", img_node,
                   strerror(errno));
        } else if (drdi_locate(drdi.img_fd, &drdi.img_base,
                               &drdi.img_size) != 0) {
            printf("rpcd.drdi=image not found in %s\n", img_node);
        } else {
            /* On the board the window is SMEM behind the port's own mmap. A
             * host pty has nothing to map, so --window anon puts the copies in
             * an anonymous buffer of the same size: the copy path runs end to
             * end against a fixture image and the window never reaches a
             * modem. Measured on hardware 2026-11-13: the port's mmap is the
             * window, MAP_SHARED, 64 KiB. */
            drdi.win = mmap(NULL, DRDI_WINDOW_LEN, PROT_READ | PROT_WRITE,
                            anon_window ? (MAP_PRIVATE | MAP_ANONYMOUS)
                                        : MAP_SHARED,
                            anon_window ? -1 : fd, 0);
            if (drdi.win == MAP_FAILED) {
                drdi.win = NULL;
                printf("rpcd.drdi=window mmap: %s\n", strerror(errno));
            } else {
                drdi.ready = 1;
                if (anon_window)
                    printf("rpcd.drdi=window=anon (bench, not on the wire)\n");
                printf("rpcd.drdi=ok base=0x%llx size=%u\n",
                       (unsigned long long)drdi.img_base, drdi.img_size);
            }
        }
        fflush(stdout);
    }

/* The reply goes out through the same bounded write as the file service's
 * (common/port_write.h): this port is the same CCCI ring, and a full ring blocks
 * write(2) for about 58 seconds on this board - which for a responder is time
 * the modem spends waiting for an answer that cannot come. */
#define RPC_WRITE_MS 200

    /* Whole frames only; see ccci_frame_read for why the buffers are BSS. */
    while (!g_stop) {
        static uint8_t buf[CCCI_PORT_MAX];
        static uint8_t reply[CCCI_PORT_MAX];
        struct rpc_msg_view msg;
        ssize_t n;

        n = ccci_frame_read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            printf("rpcd.error=read: %s\n", strerror(errno));
            close(fd);
            return 4;
        }
        if (n == 0)
            continue;
        seen++;
        if (rpc_msg_parse(buf, (size_t)n, &msg) != 0) {
            printf("rpcd.error=short len=%zd hdr=", n);
            print_hex(buf, (size_t)n, 32);
            printf("\n");
            fflush(stdout);
            if (once)
                break;
            continue;
        }
        if (!quiet) {
            printf("rpcd.rx t=%ldms n=%ld op=0x%x name=%s packets=%u "
                   "len=%zu ch=0x%x frm=%u raw=",
                   now_ms(), seen, msg.op_id, rpc_op_name(msg.op_id),
                   msg.packet_count, (size_t)n, msg.channel, msg.frame_len);
            print_hex(buf, (size_t)n, verbose ? 96 : 48);
            if (verbose) {
                printf(" data=");
                print_hex(msg.data, msg.data_len, 64);
            }
            printf("\n");
            fflush(stdout);
        }

        {
            int want = answer_all;

            for (i = 0; !want && (size_t)i < n_answer; i++) {
                if (answer_ops[i] == msg.op_id)
                    want = 1;
            }
            if (want) {
                struct rpc_reply rep;
                uint32_t zero = 0;
                size_t len;

                memset(&rep, 0, sizeof rep);
                if (msg.op_id == RPC_OP_AMMS_DRDI_CONTROL)
                    i = answer_drdi(&msg, &rep, &drdi) == 0 ? 0 : -1;
                else if (msg.op_id == RPC_OP_SAR_TABLE_IDX_QUERY)
                    i = answer_sar(&rep) == 0 ? 0 : -1;
                else
                    i = rpc_reply_add(&rep, &zero, sizeof zero) == 0 ? 0 : -1;
                len = i == 0 ? rpc_msg_build_reply(reply, sizeof reply,
                                                   msg.op_id, &rep)
                             : 0;
                if (len == 0) {
                    printf("rpcd.error=build op=0x%x\n", msg.op_id);
                    fflush(stdout);
                } else {
                    size_t w = port_write_bounded(fd, reply, len, RPC_WRITE_MS);

                    if (w != len) {
                        /* A frame that will not go out is a frame the modem
                         * never completes; the port is dropped rather than
                         * left half-written, exactly as the file service does. */
                        printf("rpcd.error=write op=0x%x: %zu of %zu bytes\n",
                               msg.op_id, w, len);
                        fflush(stdout);
                        close(fd);
                        return 3;
                    }
                    if (!quiet) {
                        printf("rpcd.tx op=0x%x packets=%u len=%zu\n",
                               msg.op_id, rep.count, len);
                        fflush(stdout);
                    }
                }
            }
        }
        if (once || (exit_after > 0 && seen >= exit_after))
            break;
    }

    printf("rpcd.exit=clean seen=%ld\n", seen);
    fflush(stdout);
    if (drdi.win != NULL)
        (void)munmap(drdi.win, DRDI_WINDOW_LEN);
    if (drdi.img_fd >= 0)
        (void)close(drdi.img_fd);
    close(fd);
    (void)have_thr;
    return 0;
}
