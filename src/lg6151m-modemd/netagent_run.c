/* netagent_run - the AP side of MD1's own interfaces (ADR-0047), and of the
 * services MD1 runs for itself: the IMS bring-up, the modem clock and the
 * native SMS store (mdsvc.h).
 *
 * Original code, MIT. netagent.h owns the wire facts; this unit owns the
 * Linux side: each interface's addresses, source rules and routes in table
 * NETAGENT_TABLE_IMS, and the sockets that keep MD1's ports reserved.
 */
#define _POSIX_C_SOURCE 200809L

#include "netagent_run.h"

#include "mdsvc.h"
#include "netagent.h"
#include "mipc.h"
#include "sms_pdu.h"
#include "lg_sink.h"
#include "lg_util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define NA_SRC "lg6151m-modemd"
#define NA_MAX_PORTS 32
#define NA_MAX_IFACES 8
#define NA_MAX_RULES 3
#define NA_AT_MSGID 0x0003u
#define NA_AT_TLV 0x8100u
#define NA_AT_RSP_TLV 0x0100u

static volatile sig_atomic_t na_stop;
static int na_trace;
static lg_sink_t *g_sink;
static const char *g_wan_map;
static const char *g_dial_marker;

struct na_port {
    int used;
    int fd;
    uint32_t if_id;
    uint8_t proto;
    uint16_t port;
};

struct na_iface {
    int active;
    uint32_t trans_if_id;
    uint32_t ccmni_id;
    uint8_t sim_type;
    int v6_reported;
    uint8_t v6[16];
    int nrules;
    char rule_addr[NA_MAX_RULES][80]; /* the source of each rule added */
    uint8_t rule_v6[NA_MAX_RULES];
    int rule_slot_v6;                 /* where the global address's rule lives, -1 none */
};

/* One request of this process's own is in flight at a time, so a poll that
 * waits for its answer never drops an indication that arrives beside it. */
enum na_req_kind {
    NA_REQ_NONE = 0,
    NA_REQ_IMS,      /* 0x0A04, 0x0A02 or 0x0A00: the IMS decision's action */
    NA_REQ_AT,       /* AT+CSMS?, or AT+CSMS=1 after another service's reading */
    NA_REQ_SMS_READ, /* 0x0607: the message a 0x4603 indication named */
    NA_REQ_TIME      /* 0x0041: the modem clock */
};

struct na_req {
    int kind;
    int action;   /* NA_REQ_IMS: the mdsvc_ims_action being served */
    int csms_set; /* NA_REQ_AT: this is the set, not the read */
    uint16_t rsp_msgid;
    unsigned long long sent_ms;
    unsigned timeout_ms;
    int index;      /* NA_REQ_SMS_READ */
    char text[768]; /* NA_REQ_AT: the answer so far */
    size_t used;
};

struct na_ctx {
    struct mipc_chan *chan;
    struct na_port ports[NA_MAX_PORTS];
    struct na_iface ifaces[NA_MAX_IFACES];
    char bearer_orig[24]; /* V5's own bearer as the modem names it (wan.map) */
    struct mdsvc_ims ims;
    struct na_req req;
    int sms_read_idx; /* a 0x4603 indication's message, read when nothing is in flight */
    int clock_tfd;    /* readable when the system clock is set */
    int clock_want;   /* the modem clock is to be handed over */
    const char *clock_why;
    unsigned long long clock_sync_ms;
};

static void on_term(int sig)
{
    (void)sig;
    na_stop = 1;
}

static void na_logf(const char *level, const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    printf("[%llu.%03llu] lg6151m-modemd[netagent]: %s\n",
           (unsigned long long)(lg_mono_ms() / 1000u),
           (unsigned long long)(lg_mono_ms() % 1000u), msg);
    fflush(stdout);
    if (g_sink != NULL && strcmp(level, "debug") != 0) {
        (void)lg_sink_log(g_sink, level, msg, 200);
    }
}

static void na_frame_trace(const char *kind, const struct mipc_frame *f)
{
    char hex[600];
    size_t pos = 0;

    if (!na_trace) {
        return;
    }
    for (size_t i = 0; i < f->payload_len && pos + 3 < sizeof hex; i++) {
        pos += (size_t)snprintf(hex + pos, sizeof hex - pos, "%02x", f->payload[i]);
        if ((i & 3u) == 3u && pos + 2 < sizeof hex) {
            hex[pos++] = ' ';
        }
    }
    hex[pos] = '\0';
    na_logf("debug", "%s msgid=0x%04x type=0x%02x txid=0x%04x len=%zu: %s", kind,
            (unsigned)f->hdr.msgid, (unsigned)f->hdr.type, (unsigned)f->hdr.txid,
            f->payload_len, hex);
}

static void na_ip(const char *const *argv)
{
    char out[256];
    int rc = 0;

    (void)lg_spawn_capture_err(argv, out, sizeof out, &rc);
}

static void na_write_proc(const char *path, const char *val)
{
    (void)lg_write_file(path, val, strlen(val));
}

static int na_if_exists(const char *ifname)
{
    char path[64];

    snprintf(path, sizeof path, "/sys/class/net/%s", ifname);
    return access(path, F_OK) == 0;
}

static void na_ifname(uint32_t trans_if_id, int if_index, char ifname[24])
{
    snprintf(ifname, 24, "ccmni%u", (unsigned)netagent_ccmni_id(trans_if_id, if_index));
}

/* The shipped bearer state is the pair lg6151m-modem-up recorded; MD1 raises an EIF for
 * it too, and the dial is what configures that one. */
static void na_load_bearer(struct na_ctx *na)
{
    char buf[128];
    size_t n = 0;

    na->bearer_orig[0] = '\0';
    if (g_wan_map == NULL || g_wan_map[0] == '\0' ||
        lg_read_file(g_wan_map, buf, sizeof buf - 1, &n) != 0 || n == 0) {
        return;
    }
    buf[n] = '\0';
    {
        char *end = strpbrk(buf, " \t\r\n");
        if (end != NULL) {
            *end = '\0';
        }
    }
    if (strncmp(buf, "ccmni", 5) == 0 && strlen(buf) < sizeof na->bearer_orig) {
        memcpy(na->bearer_orig, buf, strlen(buf) + 1);
    }
}

static int na_is_configured_bearer(const struct na_ctx *na, const char *ifname)
{
    return na->bearer_orig[0] != '\0' && strcmp(na->bearer_orig, ifname) == 0;
}

/* The dial chain owns the interfaces while its marker is absent
 * (lg6151m-modem-up removes it when it starts and writes it back once the
 * route is in): then this process only confirms, and never configures a
 * netdev the chain is about to rename. */
static int na_dial_idle(void)
{
    return g_dial_marker != NULL && g_dial_marker[0] != '\0' &&
           access(g_dial_marker, F_OK) == 0;
}

static int na_req_active(const struct na_ctx *na)
{
    return na->req.kind != NA_REQ_NONE;
}

static void na_req_end(struct na_ctx *na)
{
    memset(&na->req, 0, sizeof na->req);
}

/* Send one request of ours and remember what answers it. AT goes out with
 * a zero transaction id, as every AT client here sends it; the rest get a
 * counted one. */
static int na_req_start(struct na_ctx *na, int kind, uint16_t msgid, const void *pay,
                        size_t len, unsigned timeout_ms)
{
    uint16_t txid = 0u;

    if (na_req_active(na)) {
        return -1;
    }
    if (msgid != NA_AT_MSGID) {
        txid = na->chan->next_txid++;
        if (txid == 0u || txid == MIPC_TXID_ASYNC) {
            na->chan->next_txid = 1;
            txid = na->chan->next_txid++;
        }
    }
    if (mipc_chan_send_typed(na->chan, msgid, txid, MDSVC_SIM_TYPE, pay, len) != 0) {
        return -1;
    }
    memset(&na->req, 0, sizeof na->req);
    na->req.kind = kind;
    na->req.rsp_msgid = mipc_rsp_msgid(msgid);
    na->req.sent_ms = lg_mono_ms();
    na->req.timeout_ms = timeout_ms;
    return 0;
}

/* Whole once it carries a final result code; *ok says which. The rule is
 * lg_at_final's, the one every AT exchange in this daemon shares. */
static int na_at_finished(const char *s, size_t n, int *ok)
{
    return lg_at_final(s, n, ok);
}

/* One printable line of an answer, for the log. */
static void na_flat(const char *s, size_t n, char *out, size_t outsz)
{
    size_t o = 0;

    for (size_t i = 0; i < n && o + 1 < outsz; i++) {
        char ch = s[i];

        if (ch == '\r' || ch == '\n' || ch == '\t') {
            if (o > 0u && out[o - 1u] != ' ') {
                out[o++] = ' ';
            }
        } else if ((unsigned char)ch >= 0x20 && (unsigned char)ch < 0x7F) {
            out[o++] = ch;
        }
    }
    while (o > 0u && out[o - 1u] == ' ') {
        o--;
    }
    out[o] = '\0';
}

static int na_at_start(struct na_ctx *na, const char *cmd, int csms_set, unsigned timeout_ms)
{
    uint8_t pay[96];
    size_t off = 0;
    size_t len = strlen(cmd);

    if (len + 1 >= sizeof pay - 8u ||
        mipc_tlv_put(pay, sizeof pay, 0, NA_AT_TLV, cmd, len, &off) != 0 ||
        na_req_start(na, NA_REQ_AT, NA_AT_MSGID, pay, off, timeout_ms) != 0) {
        return -1;
    }
    na->req.csms_set = csms_set;
    na->req.action = MDSVC_IMS_ENSURE_CSMS;
    return 0;
}

static void na_ims_reg(struct na_ctx *na, unsigned long long now, int reg)
{
    if (mdsvc_ims_state_result(&na->ims, now, reg)) {
        na_logf("info", "IMS %s", reg ? "registered" : "not registered");
    }
}

/* The IMS decision, served when nothing is in flight. */
static void na_ims_work(struct na_ctx *na)
{
    unsigned long long now = lg_mono_ms();
    int action = mdsvc_ims_next(&na->ims, now);
    uint8_t pay[64];
    uint16_t msgid;
    int n;

    if (action == MDSVC_IMS_NOTHING) {
        return;
    }
    if (action == MDSVC_IMS_ENSURE_CSMS) {
        if (na_at_start(na, "AT+CSMS?\r", 0, 3000) != 0) {
            mdsvc_ims_failed(&na->ims, now, action);
        }
        return;
    }
    msgid = action == MDSVC_IMS_QUERY_STATE ? MDSVC_REQ_IMS_GET_STATE
             : action == MDSVC_IMS_QUERY_CONFIG ? MDSVC_REQ_IMS_GET_CONFIG
                                                : MDSVC_REQ_IMS_SET_CONFIG;
    n = action == MDSVC_IMS_WRITE_CONFIG
            ? mdsvc_ims_set_config_payload(mdsvc_ims_config_want, pay, sizeof pay)
            : mdsvc_ims_query_payload(pay, sizeof pay);
    if (n <= 0 || na_req_start(na, NA_REQ_IMS, msgid, pay, (size_t)n, 2500) != 0) {
        mdsvc_ims_failed(&na->ims, now, action);
        return;
    }
    na->req.action = action;
}

static void na_ims_answer(struct na_ctx *na, const struct mipc_frame *f)
{
    unsigned long long now = lg_mono_ms();
    int action = na->req.action;
    int was_ok = na->ims.cfg_ok;
    uint8_t cfg[MDSVC_IMS_CONFIG_LEN];
    uint32_t result = 1;
    int state = -1;

    if (action == MDSVC_IMS_QUERY_STATE) {
        if (mdsvc_ims_state_parse(f->payload, f->payload_len, &state) != 0) {
            mdsvc_ims_failed(&na->ims, now, action);
        } else {
            na_ims_reg(na, now, state == 1);
        }
    } else if (action == MDSVC_IMS_QUERY_CONFIG) {
        if (mdsvc_ims_config_parse(f->payload, f->payload_len, cfg) != 0) {
            mdsvc_ims_failed(&na->ims, now, action);
        } else {
            mdsvc_ims_config_result(&na->ims, now, cfg);
            na_logf(na->ims.cfg_ok && was_ok ? "debug" : "info",
                    "IMS config %02x%02x%02x%02x%02x%02x (%s)", cfg[0], cfg[1], cfg[2], cfg[3],
                    cfg[4], cfg[5], na->ims.cfg_ok ? "the one IMS registers with" : "IMS is off");
        }
    } else {
        (void)mipc_tlv_result(f->payload, f->payload_len, &result);
        if (result != 0u) {
            na_logf("warn", "IMS config write refused (result %u)", (unsigned)result);
            mdsvc_ims_failed(&na->ims, now, action);
        } else {
            mdsvc_ims_config_written(&na->ims, now);
            na_logf("info", "IMS config written (write %u)", na->ims.cfg_writes);
        }
    }
    na_req_end(na);
}

static void na_at_answer(struct na_ctx *na, const struct mipc_frame *f)
{
    unsigned long long now = lg_mono_ms();
    const uint8_t *v = NULL;
    size_t vlen = 0;
    char flat[96];
    int ok = 0;
    int service;

    if (mipc_tlv_get(f->payload, f->payload_len, NA_AT_RSP_TLV, &v, &vlen) != 0) {
        return; /* not a text frame: the terminator is still to come */
    }
    if (vlen + 1u > sizeof na->req.text - na->req.used) {
        vlen = sizeof na->req.text - na->req.used - 1u;
    }
    memcpy(na->req.text + na->req.used, v, vlen);
    na->req.used += vlen;
    na->req.text[na->req.used] = '\0';
    if (!na_at_finished(na->req.text, na->req.used, &ok)) {
        return;
    }
    na_flat(na->req.text, na->req.used, flat, sizeof flat);
    service = ok ? mdsvc_csms_service(na->req.text) : -1;
    if (na->req.csms_set) {
        na_req_end(na);
        if (service == MDSVC_CSMS_SERVICE) {
            na_logf("info", "SMS domain selected: IMS (AT+CSMS=1 answered %s)", flat);
            mdsvc_ims_csms_result(&na->ims, now, service);
        } else {
            na_logf("warn", "AT+CSMS=1 did not select IMS (%s)", flat);
            mdsvc_ims_failed(&na->ims, now, MDSVC_IMS_ENSURE_CSMS);
        }
        return;
    }
    na_req_end(na);
    if (service < 0) {
        na_logf("warn", "AT+CSMS? gave no service (%s)", flat);
        mdsvc_ims_failed(&na->ims, now, MDSVC_IMS_ENSURE_CSMS);
        return;
    }
    if (service == MDSVC_CSMS_SERVICE) {
        mdsvc_ims_csms_result(&na->ims, now, service);
        return;
    }
    na_logf("info", "SMS domain is service %d; selecting IMS", service);
    if (na_at_start(na, "AT+CSMS=1\r", 1, 5000) != 0) {
        mdsvc_ims_failed(&na->ims, now, MDSVC_IMS_ENSURE_CSMS);
    }
}

/* IND 0x4603: the store changed. The message is read for the log - who
 * sent it, masked, and when - and left in the store for `sms list`. */
static void na_handle_sms_ind(struct na_ctx *na, const struct mipc_frame *f)
{
    uint32_t flag = 0;
    unsigned index = 0;

    if (mdsvc_sms_store_ind_parse(f->payload, f->payload_len, &flag, &index) != 0) {
        na_logf("warn", "SMS store indication malformed (len=%zu)", f->payload_len);
        return;
    }
    na_logf("info", "SMS store indication flag=0x%x index=%u", (unsigned)flag, index);
    if (index != 0u) {
        na->sms_read_idx = (int)index;
    }
}

static void na_sms_answer(struct na_ctx *na, const struct mipc_frame *f)
{
    struct mdsvc_sms_record rec;
    struct sms_raw_part part;
    uint32_t result = 0;
    int count = 0;
    int index = na->req.index;
    int rc;
    char masked[16];

    (void)mdsvc_sms_read_parse(f->payload, f->payload_len, &result, &count, &rec);
    na_req_end(na);
    if (result != 0u) {
        na_logf("info", "SMS slot %d: the modem answered %u (count %d)", index, (unsigned)result,
                count);
        return;
    }
    if (rec.pdu_len == 0u) {
        na_logf("info", "SMS slot %d: empty", index);
        return;
    }
    rc = sms_pdu_parse_deliver(rec.pdu, rec.pdu_len, rec.index, rec.status, &part);
    if (rc == 1) {
        na_logf("info", "SMS slot %d: a status report", index);
        return;
    }
    if (rc != 0) {
        na_logf("warn", "SMS slot %d: %zu octets did not parse", index, rec.pdu_len);
        return;
    }
    sms_mask_number(part.from, masked, sizeof masked);
    na_logf("info", "SMS received from %s at %s (%s, %s%s)", masked, part.time, part.status,
            part.has_dcs && (part.dcs & 0x0C) == 0x08 ? "UCS2" : "GSM 7-bit",
            part.has_udh ? ", a concatenated part" : "");
}

static void na_clock_arm(struct na_ctx *na)
{
    struct itimerspec its;

    /* An absolute timer far in the future on the real-time clock: a set of
     * that clock cancels it, and the read then answers ECANCELED. The
     * kernel cancels absolute timers only. Should it ever expire, the read
     * succeeds and the caller arms it again. */
    memset(&its, 0, sizeof its);
    its.it_value.tv_sec = 0x7fffffff;
    (void)timerfd_settime(na->clock_tfd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL);
}

static void na_clock_init(struct na_ctx *na)
{
    /* The cancel-on-set flag belongs to the arm below, not to the create:
     * timerfd_create takes only NONBLOCK and CLOEXEC and refuses anything
     * else (measured on the box and on the host: EINVAL). */
    na->clock_tfd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    if (na->clock_tfd >= 0) {
        na_clock_arm(na);
    } else {
        na_logf("warn", "no clock-step timer: %s", strerror(errno));
    }
}

static void na_clock_answer(struct na_ctx *na, const struct mipc_frame *f)
{
    uint32_t result = 1;

    (void)mipc_tlv_result(f->payload, f->payload_len, &result);
    na_req_end(na);
    na_logf(result == 0u ? "info" : "warn", "modem clock handed over (result %u)",
            (unsigned)result);
}

/* scd's AP-to-modem path: the AP's UTC as six u32 (0x0041), once per clock
 * step. A clock the AP has not set itself is not handed over. */
static void na_clock_sync(struct na_ctx *na)
{
    struct tm tm;
    time_t now = time(NULL);
    unsigned long long mono = lg_mono_ms();
    uint8_t pay[64];
    int n;

    if (now < 1700000000) {
        return;
    }
    if (na->clock_sync_ms != 0u && mono - na->clock_sync_ms < 2000u) {
        return;
    }
    if (gmtime_r(&now, &tm) == NULL) {
        return;
    }
    n = mdsvc_time_set_payload(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                               tm.tm_min, tm.tm_sec, pay, sizeof pay);
    if (n <= 0 || na_req_start(na, NA_REQ_TIME, MDSVC_REQ_TIME_SET, pay, (size_t)n, 2000) != 0) {
        return;
    }
    na->clock_sync_ms = mono;
    na->clock_want = 0;
    na_logf("info", "modem clock <- %04d-%02d-%02d %02d:%02d:%02d UTC (%s)", tm.tm_year + 1900,
            tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, na->clock_why);
}

/* The due work, in its order: a clock step, a message the store announced,
 * then the IMS decision. Each sends at most one request. */
static void na_work(struct na_ctx *na)
{
    uint64_t ticks;
    int index;
    uint8_t pay[32];
    int n;

    if (na->clock_tfd >= 0) {
        if (read(na->clock_tfd, &ticks, sizeof ticks) < 0) {
            if (errno == ECANCELED) {
                na_clock_arm(na);
                na->clock_want = 1;
                na->clock_why = "the system clock was set";
            }
        } else {
            na_clock_arm(na); /* expired without a step: far off, again */
        }
    }
    if (na_req_active(na)) {
        return;
    }
    if (na->clock_want) {
        na_clock_sync(na);
        if (na_req_active(na)) {
            return;
        }
    }
    index = na->sms_read_idx;
    if (index > 0) {
        na->sms_read_idx = 0;
        n = mdsvc_sms_read_payload(index, pay, sizeof pay);
        if (n > 0 && na_req_start(na, NA_REQ_SMS_READ, MDSVC_REQ_SMS_READ, pay, (size_t)n,
                                  3000) == 0) {
            na->req.index = index;
            return;
        }
    }
    na_ims_work(na);
}

static void na_req_expire(struct na_ctx *na)
{
    unsigned long long now = lg_mono_ms();

    if (!na_req_active(na) || now - na->req.sent_ms < na->req.timeout_ms) {
        return;
    }
    na_logf("debug", "request %d (action %d) got no answer in %u ms", na->req.kind,
            na->req.action, na->req.timeout_ms);
    if (na->req.kind == NA_REQ_IMS) {
        mdsvc_ims_failed(&na->ims, now, na->req.action);
    }
    na_req_end(na);
}

static void na_addr_text(const uint8_t *addr, int v6, char *out, size_t outsz)
{
    if (inet_ntop(v6 ? AF_INET6 : AF_INET, addr, out, (socklen_t)outsz) == NULL) {
        snprintf(out, outsz, "?");
    }
}

/* One source rule ("from <addr> lookup 1000") and the table's default route.
 * The rule is recorded on the interface so IFDOWN takes back exactly what
 * IFUP put in. */
static void na_iface_rule(struct na_iface *ifi, const char *ifname, int v6,
                          const char *addr)
{
    char tbl[16];
    const char *fam = v6 ? "-6" : "-4";
    int slot;

    snprintf(tbl, sizeof tbl, "%d", NETAGENT_TABLE_IMS);
    {
        /* The same selector may be left over from a transaction that ended
         * without an IFDOWN: add only after a del, or the second one piles
         * up. */
        const char *const d[] = { "/sbin/ip", fam, "rule", "del", "from", addr,
                                  "table", tbl, NULL };
        const char *const a[] = { "/sbin/ip", fam, "rule", "add", "from", addr,
                                  "table", tbl, NULL };
        const char *const r[] = { "/sbin/ip", fam, "route", "replace", "default",
                                  "dev", ifname, "table", tbl, NULL };
        na_ip(d);
        na_ip(a);
        na_ip(r);
    }

    /* The global address keeps one slot however often it changes. */
    if (v6) {
        if (ifi->rule_slot_v6 < 0 && ifi->nrules < NA_MAX_RULES) {
            ifi->rule_slot_v6 = ifi->nrules++;
        }
        slot = ifi->rule_slot_v6;
    } else {
        slot = ifi->nrules < NA_MAX_RULES ? ifi->nrules++ : -1;
    }
    if (slot >= 0) {
        snprintf(ifi->rule_addr[slot], sizeof ifi->rule_addr[slot], "%s", addr);
        ifi->rule_v6[slot] = (uint8_t)(v6 ? 1 : 0);
    }
}

static void na_release_ports(struct na_port *ports, uint32_t if_id, int all)
{
    for (int i = 0; i < NA_MAX_PORTS; i++) {
        if (ports[i].used && (all || ports[i].if_id == if_id)) {
            if (ports[i].fd >= 0) {
                close(ports[i].fd);
            }
            memset(&ports[i], 0, sizeof ports[i]);
            ports[i].fd = -1;
        }
    }
}

static void na_send_confirm(struct na_ctx *na, uint8_t sim_type, uint32_t if_id,
                            uint32_t cmd, const uint8_t *ip32)
{
    uint8_t pay[64];
    uint16_t txid;
    int n = netagent_encode_confirm(if_id, cmd, ip32, pay, sizeof pay);

    if (n <= 0) {
        return;
    }
    /* A request gets a counted txid (mipc_msg_init gives msgids below 0x4000
     * the next one; 0xffff belongs to indications) and MD1 echoes it in the
     * 0x0314 answer. */
    txid = na->chan->next_txid++;
    if (txid == 0u || txid == MIPC_TXID_ASYNC) {
        na->chan->next_txid = 1;
        txid = na->chan->next_txid++;
    }
    if (mipc_chan_send_typed(na->chan, NETAGENT_REQ_CONFIRM, txid, sim_type, pay,
                             (size_t)n) != 0) {
        na_logf("warn", "confirm cmd=%u if=%u: send failed", (unsigned)cmd,
                (unsigned)if_id);
        return;
    }
    na_logf("debug", "-> confirm txid=%u cmd=%u if=%u%s", (unsigned)txid,
            (unsigned)cmd, (unsigned)if_id, ip32 != NULL ? " +addr" : "");
}

static void na_configure_iface(struct na_iface *ifi,
                               const char *ifname, const struct netagent_eif_ev *ev)
{
    char proc[128];
    const char *const up[] = { "/sbin/ip", "link", "set", "dev", ifname, "up", NULL };

    snprintf(proc, sizeof proc, "/proc/sys/net/ipv6/conf/%s/disable_ipv6", ifname);
    na_write_proc(proc, "0\n");
    /* accept_ra=2: keep taking RAs on an interface that forwards. */
    snprintf(proc, sizeof proc, "/proc/sys/net/ipv6/conf/%s/accept_ra", ifname);
    na_write_proc(proc, "2\n");
    snprintf(proc, sizeof proc, "/proc/sys/net/ipv6/conf/%s/autoconf", ifname);
    na_write_proc(proc, "1\n");
    na_ip(up);

    if (ev->has_v4) {
        char v4[40];
        char cidr[48];
        const char *const a4[] = { "/sbin/ip", "-4", "addr", "replace", cidr,
                                   "dev", ifname, NULL };
        na_addr_text(ev->v4, 0, v4, sizeof v4);
        snprintf(cidr, sizeof cidr, "%s/32", v4);
        na_ip(a4);
        na_iface_rule(ifi, ifname, 0, v4);
        /* A gateway in the block gets the table's default route; without one
         * the route is the device itself. */
        {
            static const uint8_t zero[4] = { 0, 0, 0, 0 };
            if (memcmp(ev->v4_gw, zero, 4) != 0) {
                char gw[40];
                char tbl[16];
                na_addr_text(ev->v4_gw, 0, gw, sizeof gw);
                snprintf(tbl, sizeof tbl, "%d", NETAGENT_TABLE_IMS);
                {
                    const char *const r[] = { "/sbin/ip", "-4", "route", "replace",
                                              "default", "via", gw, "dev", ifname,
                                              "onlink", "table", tbl, NULL };
                    na_ip(r);
                }
            }
        }
    }
    if (ev->has_v6) {
        char v6[64];
        char cidr[80];
        const char *const a6[] = { "/sbin/ip", "-6", "addr", "replace", cidr,
                                   "dev", ifname, NULL };
        na_addr_text(ev->v6, 1, v6, sizeof v6);
        snprintf(cidr, sizeof cidr, "%s/64", v6);
        na_ip(a6);
        na_iface_rule(ifi, ifname, 1, v6);
    } else if (ev->v6_count > 0) {
        /* SLAAC forms the address; the table gets its route now and the rule
         * when the address is known. */
        const char *const r[] = { "/sbin/ip", "-6", "route", "replace", "default",
                                  "dev", ifname, "table", "1000", NULL };
        na_ip(r);
    }
}

/* Take back what IFUP and the address poll put in, then the interface's own
 * addresses and link. ifi may be a zeroed record for a transaction this
 * process never saw come up: then only the flushes run. */
static void na_clear_iface(const struct na_iface *ifi, const char *ifname)
{
    char tbl[16];

    snprintf(tbl, sizeof tbl, "%d", NETAGENT_TABLE_IMS);
    for (int i = 0; i < NA_MAX_RULES; i++) {
        if (ifi->rule_addr[i][0] != '\0') {
            const char *const d[] = { "/sbin/ip", ifi->rule_v6[i] ? "-6" : "-4",
                                      "rule", "del", "from", ifi->rule_addr[i],
                                      "table", tbl, NULL };
            na_ip(d);
        }
    }
    {
        const char *const f6[] = { "/sbin/ip", "-6", "route", "flush", "dev", ifname,
                                   "table", tbl, NULL };
        const char *const f4[] = { "/sbin/ip", "-4", "route", "flush", "dev", ifname,
                                   "table", tbl, NULL };
        const char *const fl[] = { "/sbin/ip", "addr", "flush", "dev", ifname, NULL };
        const char *const dn[] = { "/sbin/ip", "link", "set", "dev", ifname, "down", NULL };
        na_ip(f6);
        na_ip(f4);
        na_ip(fl);
        na_ip(dn);
    }
}

static struct na_iface *na_track_iface(struct na_ctx *na, const struct netagent_eif_ev *ev,
                                       uint8_t sim_type)
{
    uint32_t cid = netagent_ccmni_id(ev->if_id, ev->if_index);
    int free_slot = -1;

    for (int i = 0; i < NA_MAX_IFACES; i++) {
        struct na_iface *ifi = &na->ifaces[i];

        if (ifi->active && ifi->ccmni_id == cid) {
            if (ifi->trans_if_id != ev->if_id) {
                /* A new transaction on the same netdev: its state starts over. */
                memset(ifi, 0, sizeof *ifi);
                ifi->active = 1;
                ifi->ccmni_id = cid;
                ifi->rule_slot_v6 = -1;
            }
            ifi->trans_if_id = ev->if_id;
            ifi->sim_type = sim_type;
            return ifi;
        }
        if (!ifi->active && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        return NULL;
    }
    memset(&na->ifaces[free_slot], 0, sizeof na->ifaces[free_slot]);
    na->ifaces[free_slot].active = 1;
    na->ifaces[free_slot].trans_if_id = ev->if_id;
    na->ifaces[free_slot].ccmni_id = cid;
    na->ifaces[free_slot].sim_type = sim_type;
    na->ifaces[free_slot].rule_slot_v6 = -1;
    return &na->ifaces[free_slot];
}

static struct na_iface *na_find_iface(struct na_ctx *na, uint32_t trans_if_id)
{
    for (int i = 0; i < NA_MAX_IFACES; i++) {
        if (na->ifaces[i].active && na->ifaces[i].trans_if_id == trans_if_id) {
            return &na->ifaces[i];
        }
    }
    return NULL;
}

static int na_find_global_v6(const char *ifname, uint8_t out_v6[16])
{
    struct ifaddrs *list = NULL;
    struct ifaddrs *ifa;
    int found = 0;

    if (getifaddrs(&list) != 0) {
        return 0;
    }
    for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
        const struct sockaddr_in6 *sa6;

        if (ifa->ifa_addr == NULL || ifa->ifa_name == NULL ||
            ifa->ifa_addr->sa_family != AF_INET6 || strcmp(ifa->ifa_name, ifname) != 0) {
            continue;
        }
        sa6 = (const struct sockaddr_in6 *)ifa->ifa_addr;
        if (!IN6_IS_ADDR_LINKLOCAL(&sa6->sin6_addr) &&
            !IN6_IS_ADDR_LOOPBACK(&sa6->sin6_addr) &&
            !IN6_IS_ADDR_UNSPECIFIED(&sa6->sin6_addr)) {
            memcpy(out_v6, &sa6->sin6_addr, 16);
            found = 1;
            break;
        }
    }
    freeifaddrs(list);
    return found;
}

static void na_handle_eif(struct na_ctx *na, const struct mipc_frame *f)
{
    struct netagent_eif_ev ev;
    char ifname[24];
    char v4[40] = "-";
    char gw[40] = "-";
    char v6[64] = "-";
    uint8_t sim_type = f->hdr.type;
    int ours;

    if (netagent_parse_eif_ind(f->payload, f->payload_len, &ev) != 0) {
        na_logf("warn", "EIF: malformed (len=%zu)", f->payload_len);
        return;
    }
    na_ifname(ev.if_id, ev.if_index, ifname);
    if (ev.has_v4) {
        na_addr_text(ev.v4, 0, v4, sizeof v4);
        na_addr_text(ev.v4_gw, 0, gw, sizeof gw);
    }
    if (ev.has_v6) {
        na_addr_text(ev.v6, 1, v6, sizeof v6);
    }
    na_logf("info",
            "EIF if=%u (%s) ev=%u v4_count=%u v6_count=%u addr_type=%d mtu=%u cause=%u v4=%s gw=%s v6=%s",
            (unsigned)ev.if_id, ifname, (unsigned)ev.event, (unsigned)ev.v4_count,
            (unsigned)ev.v6_count, ev.addr_type, (unsigned)ev.mtu,
            (unsigned)ev.cause, v4, gw, v6);

    na_load_bearer(na);
    /* V5's bearer and the dial chain's window are not this process's to
     * write: there it only confirms. */
    ours = na_if_exists(ifname) && !na_is_configured_bearer(na, ifname) && na_dial_idle();
    if (ev.event == NETAGENT_EIF_IFUP) {
        if (ours) {
            struct na_iface *ifi = na_track_iface(na, &ev, sim_type);

            if (ifi != NULL) {
                na_configure_iface(ifi, ifname, &ev);
            }
        }
        /* V5's own bearer is up by the dial: the modem is told the truth. */
        na_send_confirm(na, sim_type, ev.if_id, NETAGENT_CFM_IFUP, NULL);
    } else if (ev.event == NETAGENT_EIF_IFDOWN) {
        if (ours) {
            struct na_iface *ifi = na_find_iface(na, ev.if_id);
            struct na_iface blank;

            if (ifi == NULL) {
                memset(&blank, 0, sizeof blank);
                ifi = &blank;
            }
            na_clear_iface(ifi, ifname);
            memset(ifi, 0, sizeof *ifi);
            na_release_ports(na->ports, ev.if_id, 0);
        }
        na_send_confirm(na, sim_type, ev.if_id, NETAGENT_CFM_IFDOWN, NULL);
    } else if (ev.event == NETAGENT_EIF_MTU) {
        if (ours && ev.mtu >= 1280 && ev.mtu <= 9000) {
            char mstr[16];
            const char *const ms[] = { "/sbin/ip", "link", "set", "dev", ifname,
                                       "mtu", mstr, NULL };
            snprintf(mstr, sizeof mstr, "%u", (unsigned)ev.mtu);
            na_ip(ms);
        }
    } else if (ev.event == NETAGENT_EIF_IFCHG) {
        na_logf("debug", "EIF ifchange if=%u: nothing to confirm (the vendor drops it)",
                (unsigned)ev.if_id);
    } else {
        na_logf("debug", "EIF ev=%u if=%u: unsupported", (unsigned)ev.event,
                (unsigned)ev.if_id);
    }
}

/* The address SLAAC forms is not in the indication; MD1 learns it from the
 * IPUPDATE confirmation (updateIpv6GlobalAddress). */
static void na_poll_global_v6(struct na_ctx *na)
{
    for (int i = 0; i < NA_MAX_IFACES; i++) {
        struct na_iface *ifi = &na->ifaces[i];
        char ifname[24];
        uint8_t v6[16];
        uint8_t ip32[32];
        char v6str[64];

        if (!ifi->active) {
            continue;
        }
        snprintf(ifname, sizeof ifname, "ccmni%u", (unsigned)ifi->ccmni_id);
        if (!na_find_global_v6(ifname, v6) ||
            (ifi->v6_reported && memcmp(ifi->v6, v6, 16) == 0)) {
            continue;
        }
        na_addr_text(v6, 1, v6str, sizeof v6str);
        memcpy(ifi->v6, v6, 16);
        ifi->v6_reported = 1;
        na_iface_rule(ifi, ifname, 1, v6str);
        na_logf("info", "global v6 on %s (%s) -> IPUPDATE if=%u", ifname, v6str,
                (unsigned)ifi->trans_if_id);
        netagent_build_ip32(v6, 16, 0xffffffffu, ip32);
        na_send_confirm(na, ifi->sim_type, ifi->trans_if_id, NETAGENT_CFM_IPUPDATE, ip32);
    }
}

static void na_handle_port_cmd(struct na_ctx *na, const struct mipc_frame *f)
{
    struct netagent_port_req req;
    uint8_t rsp[64];
    int rlen;
    uint8_t ok = 0;

    if (netagent_parse_port_cmd(f->payload, f->payload_len, &req) != 0) {
        return;
    }
    if (req.action == 0) {
        na_release_ports(na->ports, req.if_id, 0);
        ok = 1;
    } else {
        int slot = -1;

        for (int i = 0; i < NA_MAX_PORTS; i++) {
            if (!na->ports[i].used) {
                slot = i;
                break;
            }
        }
        if (slot >= 0) {
            int af = req.is_v6 ? AF_INET6 : AF_INET;
            int stype = (req.proto == 6) ? SOCK_STREAM : SOCK_DGRAM;
            int fd = socket(af, stype | SOCK_CLOEXEC, 0);

            if (fd >= 0) {
                int one = 1;
                int brc = -1;

                (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
                if (req.is_v6) {
                    struct sockaddr_in6 sa6;

                    memset(&sa6, 0, sizeof sa6);
                    sa6.sin6_family = AF_INET6;
                    sa6.sin6_port = htons(req.port);
                    memcpy(&sa6.sin6_addr, req.addr, 16);
                    brc = bind(fd, (struct sockaddr *)&sa6, sizeof sa6);
                } else {
                    struct sockaddr_in sa4;

                    memset(&sa4, 0, sizeof sa4);
                    sa4.sin_family = AF_INET;
                    sa4.sin_port = htons(req.port);
                    memcpy(&sa4.sin_addr, req.addr, 4);
                    brc = bind(fd, (struct sockaddr *)&sa4, sizeof sa4);
                }
                if (brc == 0) {
                    na->ports[slot].used = 1;
                    na->ports[slot].fd = fd;
                    na->ports[slot].if_id = req.if_id;
                    na->ports[slot].proto = req.proto;
                    na->ports[slot].port = req.port;
                    ok = 1;
                } else {
                    close(fd);
                }
            }
        }
    }
    rlen = netagent_encode_port_rsp(req.if_id, req.action, ok, rsp, sizeof rsp);
    if (rlen > 0) {
        (void)mipc_chan_send_rsp(na->chan, &f->hdr, rsp, (size_t)rlen);
    }
    na_logf("info", "port cmd if=%u action=%u proto=%u port=%u v6=%d -> %s",
            (unsigned)req.if_id, (unsigned)req.action, (unsigned)req.proto,
            (unsigned)req.port, req.is_v6, ok ? "reserved" : "refused");
}

/* An AT unsolicited line (IND 0x4001): TLV 0x0100 carries the text. */
static void na_handle_urc(const struct mipc_frame *f)
{
    const uint8_t *v;
    size_t vlen;
    char text[512];
    size_t n;

    if (mipc_tlv_get(f->payload, f->payload_len, MIPC_TLV_URC_TEXT, &v, &vlen) != 0) {
        return;
    }
    n = vlen < sizeof text - 1 ? vlen : sizeof text - 1;
    memcpy(text, v, n);
    text[n] = '\0';
    na_logf("info", "URC: %s", text);
}

static void na_handle_confirm_answer(const struct mipc_frame *f)
{
    uint32_t result = 0;

    if (netagent_confirm_result(f->payload, f->payload_len, &result) != 0) {
        na_logf("debug", "<- confirm answer txid=0x%04x without a result",
                (unsigned)f->hdr.txid);
        return;
    }
    na_logf(result == 0 ? "debug" : "warn", "<- confirm answer txid=0x%04x result=%u",
            (unsigned)f->hdr.txid, (unsigned)result);
}

static void na_handle_ims_pdn(struct na_ctx *na, const struct mipc_frame *f)
{
    struct netagent_ims_pdn_ind ev;
    char ifname[24];
    int ours;

    if (netagent_parse_ims_pdn_ind(f->payload, f->payload_len, &ev) != 0) {
        na_logf("warn", "IMS_PDN: malformed (len=%zu)", f->payload_len);
        return;
    }
    na_ifname(ev.if_id, -1, ifname);
    na_logf("info", "IMS_PDN pdn_state=%u apn_type=%u if=%u (%s)",
            (unsigned)ev.pdn_state, (unsigned)ev.apn_type, (unsigned)ev.if_id, ifname);
    /* pdn_state 1 with apn_type 2 is the IMS PDN active, and the vendor
     * netagent's answer to it is to take the AP-side ccmni down again and
     * confirm the interface down (onImsPdnIndCallback enqueues command
     * 0x66, which handleEvent dispatches as configureNetworkInterface with
     * its "down" argument, logging "It doesn't need to setup ccmni for
     * ims"): MD1 runs its IMS stack itself, and the AP is not to hold the
     * interface. The EIF IFUP that precedes it configured the ccmni. */
    if (ev.pdn_state == 1u && ev.apn_type == 2u) {
        na_load_bearer(na);
        ours = na_if_exists(ifname) && !na_is_configured_bearer(na, ifname) && na_dial_idle();
        if (ours) {
            struct na_iface *ifi = na_find_iface(na, ev.if_id);
            struct na_iface blank;

            if (ifi == NULL) {
                memset(&blank, 0, sizeof blank);
                ifi = &blank;
            }
            na_clear_iface(ifi, ifname);
            memset(ifi, 0, sizeof *ifi);
            na_release_ports(na->ports, ev.if_id, 0);
        }
        na_send_confirm(na, f->hdr.type, ev.if_id, NETAGENT_CFM_IFDOWN, NULL);
    }
}

/* One subscription, with the modem's answer in the log. A port outlives its
 * owners: the registration the modem may still hold for the last process on
 * this port is cleared first, so this one is the subscriber. */
static int na_subscribe_one(struct na_ctx *na, int is_cmd, uint8_t sim_type,
                            uint16_t msgid)
{
    uint32_t result = 0;
    int rc;

    if (is_cmd) {
        (void)mipc_chan_unregister_cmd(na->chan, msgid, 2000);
        rc = mipc_chan_register_cmd_rc(na->chan, msgid, 2000, &result);
    } else {
        (void)mipc_chan_unregister_ind(na->chan, sim_type, msgid, 2000);
        rc = mipc_chan_register_ind_rc(na->chan, sim_type, msgid, 2000, &result);
    }
    if (rc < 0) {
        na_logf("warn", "%s 0x%04x (type 0x%02x): no answer", is_cmd ? "CMD" : "IND",
                (unsigned)msgid, (unsigned)sim_type);
    } else if (rc > 0) {
        na_logf("warn", "%s 0x%04x (type 0x%02x): refused, result=%u",
                is_cmd ? "CMD" : "IND", (unsigned)msgid, (unsigned)sim_type,
                (unsigned)result);
    } else {
        na_logf("info", "%s 0x%04x (type 0x%02x): subscribed", is_cmd ? "CMD" : "IND",
                (unsigned)msgid, (unsigned)sim_type);
    }
    return rc;
}

/* Only the EIF indication is load-bearing: without it no interface of MD1's
 * is ever confirmed. A refused port reservation is logged and lived with. */
static int na_subscribe(struct na_ctx *na)
{
    int rc = 0;

    if (na_subscribe_one(na, 0, 0x10, NETAGENT_IND_EIF) != 0) {
        rc = -1;
    }
    (void)na_subscribe_one(na, 0, 0x20, NETAGENT_IND_EIF);
    (void)na_subscribe_one(na, 0, 0x10, NETAGENT_IND_MD_STATE);
    (void)na_subscribe_one(na, 0, 0x20, NETAGENT_IND_MD_STATE);
    (void)na_subscribe_one(na, 0, 0x10, NETAGENT_IND_IMS_PDN);
    (void)na_subscribe_one(na, 0, 0x10, NETAGENT_IND_IMS_STATE);
    (void)na_subscribe_one(na, 0, 0x10, NETAGENT_IND_NW_REG);
    (void)na_subscribe_one(na, 0, 0x10, MDSVC_IND_SMS_STORE);
    (void)na_subscribe_one(na, 1, 0, NETAGENT_CMD_EIP_PORT);
    if (na_trace) {
        (void)na_subscribe_one(na, 0, 0x10, MIPC_IND_AT_URC);
    }
    return rc;
}

/* One frame, by what it is. The answers to this process's own requests are
 * recognised last, so no indication is ever taken for one. */
static void na_dispatch(struct na_ctx *na, const struct mipc_frame *f)
{
    uint16_t id = f->hdr.msgid;
    int state = -1;

    if (id == NETAGENT_RSP_CONFIRM) {
        na_handle_confirm_answer(f);
    } else if (id == NETAGENT_IND_EIF) {
        na_handle_eif(na, f);
    } else if (id == NETAGENT_IND_IMS_PDN) {
        na_handle_ims_pdn(na, f);
    } else if (id == MDSVC_IND_IMS_STATE) {
        if (mdsvc_ims_state_parse(f->payload, f->payload_len, &state) == 0) {
            na_ims_reg(na, lg_mono_ms(), state == 1);
        }
    } else if (id == NETAGENT_CMD_EIP_PORT) {
        na_handle_port_cmd(na, f);
    } else if (id == MDSVC_IND_SMS_STORE) {
        na_handle_sms_ind(na, f);
    } else if (id == MIPC_IND_AT_URC) {
        na_handle_urc(f);
    } else if (id == NETAGENT_IND_MD_STATE || id == NETAGENT_IND_NW_REG) {
        /* Neither changes an interface. The modem's state moving is the
         * sign its IMS configuration may have gone with a restart: read it
         * again rather than wait for the next reading. */
        if (id == NETAGENT_IND_MD_STATE) {
            na->ims.cfg_known = 0;
            na->ims.due_ms = lg_mono_ms();
        }
    } else if (na_req_active(na) && id == na->req.rsp_msgid) {
        if (na->req.kind == NA_REQ_IMS) {
            na_ims_answer(na, f);
        } else if (na->req.kind == NA_REQ_AT) {
            na_at_answer(na, f);
        } else if (na->req.kind == NA_REQ_SMS_READ) {
            na_sms_answer(na, f);
        } else {
            na_clock_answer(na, f);
        }
    } else {
        na_logf("debug", "rx msgid=0x%04x txid=0x%04x len=%zu (not handled)",
                (unsigned)f->hdr.msgid, (unsigned)f->hdr.txid, f->payload_len);
    }
}

int netagent_run(lg_sink_t *sink, const char *wan_map, const char *marker)
{
    struct na_ctx na;
    struct mipc_chan chan;
    struct sigaction sa;
    const char *trace_env = getenv("LG_MIPC_TRACE");

    g_sink = sink;
    g_wan_map = wan_map;
    g_dial_marker = marker;
    na_trace = trace_env != NULL && trace_env[0] == '1' && trace_env[1] == '\0';
    memset(&na, 0, sizeof na);
    na.chan = &chan;
    na.clock_tfd = -1;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &sa, NULL);

    for (int i = 0; i < NA_MAX_PORTS; i++) {
        na.ports[i].fd = -1;
    }
    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (mipc_chan_open(&chan, "netagent") != 0) {
        fprintf(stderr, "lg6151m-modemd[netagent]: cannot open the netagent MIPC port\n");
        return 3;
    }
    na_load_bearer(&na);
    mdsvc_ims_init(&na.ims, lg_mono_ms());
    na_clock_init(&na);
    na.clock_want = 1;
    na.clock_why = "the netagent started";
    printf("lg6151m-modemd[netagent]: opened %s (port %u), bearer %s%s\n", chan.name, chan.index,
           na.bearer_orig[0] != '\0' ? na.bearer_orig : "unmapped",
           na_trace ? ", trace on" : "");
    fflush(stdout);
    if (na_subscribe(&na) != 0) {
        if (na.clock_tfd >= 0) {
            close(na.clock_tfd);
            na.clock_tfd = -1;
        }
        mipc_chan_close(&chan);
        return 3;
    }

    while (!na_stop) {
        struct mipc_frame f;
        int rc;

        na_work(&na);
        rc = mipc_chan_poll(&chan, na_req_active(&na) ? 100 : 500, &f);
        na_req_expire(&na);
        if (rc < 0) {
            na_logf("warn", "poll error, exiting");
            break;
        }
        na_poll_global_v6(&na);
        if (rc == 0) {
            continue;
        }
        na_frame_trace("rx", &f);
        na_dispatch(&na, &f);
    }

    na_release_ports(na.ports, 0, 1);
    for (int i = 0; i < NA_MAX_IFACES; i++) {
        if (na.ifaces[i].active) {
            char ifname[24];
            snprintf(ifname, sizeof ifname, "ccmni%u", (unsigned)na.ifaces[i].ccmni_id);
            na_clear_iface(&na.ifaces[i], ifname);
        }
    }
    if (na.clock_tfd >= 0) {
        close(na.clock_tfd);
    }
    mipc_chan_close(&chan);
    na_logf("info", "stopped");
    return 0;
}
