/* libmipc channel: ttyCMIPC open/close, synchronous transactions, async poll.
 *
 * Original code, MIT. Timeout and retry policy are V5 choices; the observed
 * vendor client allows 1.5-2.5 s per request and opens the port read/write
 * non-blocking with a raw termios setup.
 */
#define _POSIX_C_SOURCE 200809L

#include "mipc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MIPC_BACKOFF_MS 200

static long mono_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int set_raw(int fd)
{
    struct termios tio;

    if (tcgetattr(fd, &tio) != 0) {
        return -1;
    }
    tio.c_iflag = 0;
    tio.c_oflag = 0;
    tio.c_lflag = 0;
    tio.c_cflag = CS8 | CREAD | CLOCAL;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        return -1;
    }
    (void)tcflush(fd, TCIOFLUSH);
    return 0;
}

int mipc_write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;

    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pf;

                pf.fd = fd;
                pf.events = POLLOUT;
                pf.revents = 0;
                if (poll(&pf, 1, 1000) <= 0) {
                    return -1;
                }
                continue;
            }
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

int mipc_chan_is_open(const struct mipc_chan *c)
{
    return (c != NULL && c->fd >= 0) ? 1 : 0;
}

int mipc_chan_open_index(struct mipc_chan *c, unsigned index)
{
    char dev[32];
    int fd;

    if (c == NULL || index >= MIPC_MAX_PORTS) {
        return -1;
    }
    if (c->fd >= 0) {
        return -1;
    }
    if (mipc_port_devname(index, dev, sizeof dev) != 0) {
        return -1;
    }
    fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    (void)set_raw(fd);
    c->fd = fd;
    c->index = index;
    c->next_txid = 1;
    mipc_rx_reset(&c->rx);
    {
        const struct mipc_port *p = mipc_port_by_index(index);
        if (p != NULL) {
            (void)snprintf(c->name, sizeof c->name, "%s", p->name);
        } else {
            (void)snprintf(c->name, sizeof c->name, "port%u", index);
        }
    }
    return 0;
}

int mipc_chan_open(struct mipc_chan *c, const char *client_name)
{
    const struct mipc_port *p;

    if (c == NULL) {
        return -1;
    }
    p = mipc_port_by_name(client_name);
    if (p == NULL) {
        return mipc_chan_open_any(c);
    }
    return mipc_chan_open_index(c, p->index);
}

int mipc_chan_open_any(struct mipc_chan *c)
{
    const unsigned *order = NULL;
    size_t n = mipc_port_probe_order(&order);

    if (c == NULL || order == NULL) {
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (mipc_chan_open_index(c, order[i]) == 0) {
            return 0;
        }
    }
    return -1;
}

void mipc_chan_close(struct mipc_chan *c)
{
    if (c == NULL) {
        return;
    }
    if (c->fd >= 0) {
        close(c->fd);
    }
    c->fd = -1;
    c->index = 0;
    c->next_txid = 0;
    c->name[0] = '\0';
    mipc_rx_reset(&c->rx);
}

int mipc_chan_send(struct mipc_chan *c, uint16_t msgid, uint16_t txid,
                   const void *payload, size_t plen)
{
    return mipc_chan_send_typed(c, msgid, txid, MIPC_TYPE_DEFAULT, payload, plen);
}

int mipc_chan_send_typed(struct mipc_chan *c, uint16_t msgid, uint16_t txid,
                         uint8_t type, const void *payload, size_t plen)
{
    uint8_t frame[MIPC_MAX_FRAME];
    int n;

    if (c == NULL || c->fd < 0) {
        return -1;
    }
    n = mipc_frame_encode(msgid, txid, type, payload, plen, frame, sizeof frame);
    if (n < 0) {
        return -1;
    }
    return mipc_write_all(c->fd, frame, (size_t)n);
}

/* Read whatever is pending into the reassembly buffer. Returns bytes read, 0 on
 * nothing, -1 on error/EOF. */
static int chan_pump(struct mipc_chan *c)
{
    uint8_t buf[1024];
    ssize_t n;
    int total = 0;

    for (;;) {
        n = read(c->fd, buf, sizeof buf);
        if (n > 0) {
            if (mipc_rx_feed(&c->rx, buf, (size_t)n) != 0) {
                return -1;
            }
            total += (int)n;
            if ((size_t)n < sizeof buf) {
                return total;
            }
            continue;
        }
        if (n == 0) {
            return total > 0 ? total : -1;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return total;
        }
        return -1;
    }
}

int mipc_chan_poll(struct mipc_chan *c, int timeout_ms, struct mipc_frame *out)
{
    long deadline;
    int framing_errors = 0;

    if (c == NULL || c->fd < 0 || out == NULL) {
        return -1;
    }
    deadline = mono_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        int rc = mipc_rx_next(&c->rx, out);

        if (rc == 1) {
            return 1;
        }
        if (rc < 0) {
            /* mipc_rx_next already dropped one byte and resynchronised; keep
             * going unless the stream is garbage in bulk. */
            if (++framing_errors > 16) {
                return -1;
            }
            continue;
        }
        {
            long left = deadline - mono_ms();
            struct pollfd pf;
            int pr;

            if (left <= 0) {
                return 0;
            }
            pf.fd = c->fd;
            pf.events = POLLIN;
            pf.revents = 0;
            pr = poll(&pf, 1, (int)left);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -1;
            }
            if (pr == 0) {
                return 0;
            }
            if (chan_pump(c) < 0) {
                return -1;
            }
        }
    }
}

int mipc_chan_xact_typed(struct mipc_chan *c, uint16_t msgid, uint8_t type,
                         const void *payload, size_t plen, int timeout_ms,
                         int max_retries, void *rsp, size_t rspmax,
                         struct mipc_xact_stats *stats)
{
    uint16_t want;
    int attempts;
    int got = 0;
    int backoff = MIPC_BACKOFF_MS;
    int framing_errors = 0;

    if (stats != NULL) {
        memset(stats, 0, sizeof *stats);
    }
    if (c == NULL || c->fd < 0 || rsp == NULL) {
        return -2;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 2000;
    }
    if (max_retries < 0) {
        max_retries = 0;
    }
    want = mipc_rsp_msgid(msgid);
    attempts = 1 + max_retries;
    for (int attempt = 0; attempt < attempts; attempt++) {
        uint16_t txid;
        long t0;
        long deadline;

        if (attempt > 0) {
            struct pollfd pf;
            int pr;
            /* Drain late frames from the previous attempt before retrying. */
            (void)chan_pump(c);
            pf.fd = -1;
            pf.events = 0;
            pf.revents = 0;
            pr = poll(&pf, 0, backoff);
            (void)pr;
            if (stats != NULL) {
                stats->retries++;
            }
            backoff = backoff * 2 > 1000 ? 1000 : backoff * 2;
        }
        txid = c->next_txid++;
        if (c->next_txid == 0 || c->next_txid == MIPC_TXID_ASYNC) {
            c->next_txid = 1;
        }
        got = 0;
        if (stats != NULL) {
            stats->attempts++;
        }
        t0 = mono_ms();
        if (mipc_chan_send_typed(c, msgid, txid, type, payload, plen) != 0) {
            return -2;
        }
        deadline = t0 + timeout_ms;
        framing_errors = 0;
        for (;;) {
            struct mipc_frame f;
            int rc = mipc_rx_next(&c->rx, &f);

            if (rc < 0) {
                if (++framing_errors > 16) {
                    return -3;
                }
                continue;
            }
            if (rc == 1) {
                if (f.hdr.msgid == want && (f.hdr.txid == txid || got > 0)) {
                    size_t take = f.payload_len;
                    if ((size_t)got + take > rspmax) {
                        take = rspmax - (size_t)got;
                    }
                    memcpy((uint8_t *)rsp + got, f.payload, take);
                    got += (int)take;
                    if (stats != NULL) {
                        stats->rtt_ms = mono_ms() - t0;
                    }
                    return got;
                }
                continue;
            }
            {
                long left = deadline - mono_ms();
                struct pollfd pf;
                int pr;

                if (left <= 0) {
                    break; /* timeout: retry */
                }
                pf.fd = c->fd;
                pf.events = POLLIN;
                pf.revents = 0;
                pr = poll(&pf, 1, (int)left);
                if (pr < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    return -2;
                }
                if (pr == 0) {
                    break;
                }
                if (chan_pump(c) < 0) {
                    return -2;
                }
            }
        }
    }
    return -1;
}

int mipc_chan_xact(struct mipc_chan *c, uint16_t msgid, const void *payload,
                   size_t plen, int timeout_ms, int max_retries,
                   void *rsp, size_t rspmax, struct mipc_xact_stats *stats)
{
    return mipc_chan_xact_typed(c, msgid, MIPC_TYPE_DEFAULT, payload, plen,
                                timeout_ms, max_retries, rsp, rspmax, stats);
}

int mipc_sub_payload(uint16_t target_msgid, uint8_t out[8], size_t *out_len)
{
    uint8_t le[2];
    size_t off = 0;

    if (out == NULL) {
        return -1;
    }
    le[0] = (uint8_t)(target_msgid & 0xffu);
    le[1] = (uint8_t)((target_msgid >> 8) & 0xffu);
    if (mipc_tlv_put(out, 8, 0, 0x0100u, le, 2, &off) != 0) {
        return -1;
    }
    if (out_len != NULL) {
        *out_len = off;
    }
    return 0;
}

/* 0 accepted (or answered without a result TLV), -1 no answer, 1 refused with
 * the modem's result code in *result. */
static int chan_sub_op(struct mipc_chan *c, uint16_t req_msgid, uint8_t type,
                       uint16_t target_msgid, int timeout_ms, uint32_t *result)
{
    uint8_t pay[8];
    uint8_t rsp[64];
    size_t plen = 0;
    uint32_t res = 0;
    int n;

    if (mipc_sub_payload(target_msgid, pay, &plen) != 0) {
        return -1;
    }
    n = mipc_chan_xact_typed(c, req_msgid, type, pay, plen, timeout_ms, 1,
                             rsp, sizeof rsp, NULL);
    if (n < 0) {
        return -1;
    }
    if (n > 0 && mipc_tlv_result(rsp, (size_t)n, &res) == 0 && res != 0) {
        if (result != NULL) {
            *result = res;
        }
        return 1;
    }
    return 0;
}

int mipc_chan_register_ind_rc(struct mipc_chan *c, uint8_t sim_type, uint16_t ind_msgid,
                              int timeout_ms, uint32_t *result)
{
    return chan_sub_op(c, MIPC_MSGID_REG_IND_REQ, sim_type, ind_msgid, timeout_ms, result);
}

int mipc_chan_register_cmd_rc(struct mipc_chan *c, uint16_t cmd_msgid, int timeout_ms,
                              uint32_t *result)
{
    return chan_sub_op(c, MIPC_MSGID_REG_CMD_REQ, MIPC_TYPE_SYS, cmd_msgid, timeout_ms,
                       result);
}

int mipc_chan_register_ind(struct mipc_chan *c, uint8_t sim_type, uint16_t ind_msgid,
                           int timeout_ms)
{
    return chan_sub_op(c, MIPC_MSGID_REG_IND_REQ, sim_type, ind_msgid, timeout_ms, NULL) != 0
               ? -1
               : 0;
}

int mipc_chan_unregister_ind(struct mipc_chan *c, uint8_t sim_type, uint16_t ind_msgid,
                             int timeout_ms)
{
    return chan_sub_op(c, MIPC_MSGID_UNREG_IND_REQ, sim_type, ind_msgid, timeout_ms, NULL) != 0
               ? -1
               : 0;
}

int mipc_chan_register_cmd(struct mipc_chan *c, uint16_t cmd_msgid, int timeout_ms)
{
    return chan_sub_op(c, MIPC_MSGID_REG_CMD_REQ, MIPC_TYPE_SYS, cmd_msgid, timeout_ms, NULL) != 0
               ? -1
               : 0;
}

int mipc_chan_unregister_cmd(struct mipc_chan *c, uint16_t cmd_msgid, int timeout_ms)
{
    return chan_sub_op(c, MIPC_MSGID_UNREG_CMD_REQ, MIPC_TYPE_SYS, cmd_msgid, timeout_ms, NULL) != 0
               ? -1
               : 0;
}

int mipc_chan_send_rsp(struct mipc_chan *c, const struct mipc_hdr *req_hdr,
                       const void *payload, size_t plen)
{
    if (req_hdr == NULL) {
        return -1;
    }
    return mipc_chan_send_typed(c, mipc_rsp_msgid(req_hdr->msgid), req_hdr->txid,
                                req_hdr->type, payload, plen);
}

int mipc_frame_is_ind(const struct mipc_frame *f)
{
    if (f == NULL) {
        return 0;
    }
    return ((f->hdr.msgid & MIPC_MSGID_ASYNC) != 0 &&
            (f->hdr.msgid & MIPC_MSGID_CMD) == 0) ? 1 : 0;
}

int mipc_frame_is_cmd(const struct mipc_frame *f)
{
    if (f == NULL) {
        return 0;
    }
    return (f->hdr.msgid & MIPC_MSGID_CMD) != 0 ? 1 : 0;
}
