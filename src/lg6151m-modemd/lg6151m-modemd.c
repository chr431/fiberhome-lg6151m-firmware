/* lg6151m-modemd - V6 modem control-plane daemon.
 *
 * Original code, MIT. Scope: CCCI/ccmni discovery, MIPC port session, modem
 * state machine, platform state facts and structured log lines.
 *
 * Deliberately absent: credentials, SMS, and the vendor data-call CLI. Those
 * stay out of V5 code until the M5 gap list in
 * docs/investigations/p5-modem.md is closed. An APN reaches the dial from the
 * device-local modem.conf (or the empty auto dial); no APN literal lives here.
 *
 * Modes:
 *   lg6151m-modemd --once [--json]     probe once, print, exit
 *   lg6151m-modemd                     run the discovery/state loop
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "mdsvc.h"
#include "mipc.h"
#include "mipc_datacall.h"
#include "modemdoc.h"
#include "modemd_query.h"
#include "modem_fsm.h"
#include "netagent.h"
#include "netagent_run.h"
#include "sms.h"
#include "sms_pdu.h"
#include "lg_sink.h"
#include "lg_util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_INTERVAL_MS 5000
#define AT_MSGID 0x0003
#define AT_TLV 0x8100
/* The modem answers on tag 0x0100 (observed on hardware: 00 01 05 00 4f 4b 0d 0a
 * for "OK\r\n"); 0x8100 is accepted as well because older notes used it. */
#define AT_RSP_TLV 0x0100

struct config {
    const char *state_dir;
    const char *state_sock;
    const char *log_sock;
    const char *wan_map_arg;
    char wan_map[256];
    const char *marker_arg;
    char marker[256];
    lg_sink_t sink;
    int interval_ms;
    int once;
    int json;
    int probe_at;
    int at_port;
    int port_index;      /* -1 = registry name / probe order */
    const char *port_name;
    const char *query;   /* cells | band | at, or NULL */
    const char *at_command;
    int list_ports;
    int raw_msgid;       /* --query raw diagnostic msgid */
    const char *raw_payload; /* --raw-payload HEX */
    int wait_ms;         /* --wait-ms: how long to keep reading frames */
    int mipc_type;       /* --type HEX: header type byte for --query raw */
    int txid;            /* --txid N: explicit transaction id, -1 = default */
    const char *reg_name; /* --register NAME: run the 0x0305/0x0301 handshake */
    int data_call;       /* --data-call: dial an APN over MIPC */
    const char *apn;     /* --apn */
    int ip_type;         /* --ip-type 1=v4 2=v6 3=v4v6 */
    int vendor_shape;    /* --vendor-shape: replicate the vendor 0x8106/0x8107 */
    int dial;            /* --dial: print one compact dial.* plan for the script */
    int keep;            /* --keep: the resident fact producer (ADR-0018) */
    int no_redial;       /* --no-redial: bench switch off the supervised redial */
    const char *redial_cmd;
    unsigned redial_max;
    unsigned redial_window_s;
};

struct modem_snapshot {
    char boot[64];
    int boot_readable;
    int md1;
    int md3;
    unsigned ports[MIPC_MAX_PORTS];
    size_t port_count;
    int chan_open;
    unsigned chan_index;
    char chan_name[32];
    int chan_errno;      /* last open() errno: EBUSY means another holder */
    struct mipc_holder holders[16];
    size_t holder_count;
    unsigned cycles;     /* collect() calls so far */
    int reg_status;
    int act;             /* COPS AcT: 7 LTE, 11 NR, 12 NG-RAN; -1 unknown */
    int rssi;
    char ccmni[64];
    int ccmni_count;
    int data_if_up;
    unsigned long long bearer_rx; /* wwan counters, the delta pair the plane watches */
    unsigned long long bearer_tx;
    int bearer_rx_ok;
    int bearer_tx_ok;
    int sim;             /* enum modem_sim: AT+CPIN? says ready/absent/locked */
    enum modem_state state;
};

static volatile sig_atomic_t stop_requested;

static void on_term(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void iso8601(char *out, size_t outsz)
{
    time_t now = time(NULL);
    struct tm tm;

    if (gmtime_r(&now, &tm) == NULL) {
        out[0] = '\0';
        return;
    }
    (void)strftime(out, outsz, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void usage(void)
{
    printf("usage: lg6151m-modemd [--once] [--json] [--interval-ms N]\n"
           "                [--state-dir DIR] [--state-socket PATH] [--log-socket PATH]\n"
           "                [--wan-map PATH] [--port NAME | --port-index N]\n"
           "                [--probe-at] [--at-port N] [--version]\n"
           "\n"
           "  --once        probe once, print one status block, exit\n"
           "  --json        with --once: one JSON object instead of key=value\n"
           "  --keep        the resident fact producer: loop, refresh registration\n"
           "                each pass, publish modem.* facts; no MIPC while the\n"
           "                marker is absent (--marker)\n"
           "  --no-redial   with --keep: never re-run the bring-up chain. The\n"
           "                supervised redial otherwise reacts to a registration\n"
           "                that returned after a loss, or to a registered modem\n"
           "                whose bearer never got an address (--redial-cmd PATH,\n"
           "                --redial-max N per hour, default 6)\n"
           "  --probe-at    read the registration reports, COPS, CSQ and CPIN\n"
           "                on the AT channel (read-only; measured on the device\n"
           "                2026-11-23). It waits for a free port and does not\n"
           "                end while the keep loop holds the only free one\n"
           "  --ports       list CMIPC nodes with registry names and free/busy state\n"
           "                (probe open/close only, no MIPC frame is sent)\n"
           "  --query KIND  send one read-only MIPC request when md1 is 4 and a\n"
           "                CMIPC port is free: cells | band | at\n"
           "  --at-cmd TEXT AT line used by --query at (identity queries are refused)\n"
           "  --query data-call --apn NAME [--ip-type N] dials one MIPC data call\n"
           "                (1=v4, 2=v6, 3=v4v6) and dumps the response TLVs.\n"
           "                With --dial an empty NAME is the auto dial: the modem\n"
           "                picks the APN and the answer names it (dial.apn)\n"
           "  --query raw --msgid HEX [--raw-payload HEX] [--wait-ms N] sends one\n"
           "                diagnostic request and dumps every frame that arrives\n"
           "                for N ms (default 5000; no state change)\n"
           "\n"
           "commands (the control plane's, ADR-0032):\n"
           "  doc check FILE        validate the cellular document (no modem write)\n"
           "  doc apply FILE        apply it, read every value back, print one JSON line\n"
           "  doc show [FILE]       the live RAT/SA-NSA/cell-lock state as JSON\n"
           "  reattach              AT+CFUN=0, 8 s, AT+CFUN=1 (the mode change's re-select)\n"
           "  sms list              list stored SMS messages as JSON (MIPC 0x0607, PDU mode)\n"
           "  sms send NUM TEXT     send one SMS: AT+CMGS with the PDU (one message: 160 GSM\n"
           "                        7-bit or 70 UCS2 characters), AT+EMGS when the modem\n"
           "                        refuses it\n"
           "  sms delete IDX [...]  delete one or more SMS storage slots (MIPC 0x0609)\n"
           "  netagent              MD1's interfaces, the IMS bring-up and the SMS store\n"
           "                        indication on ttyCMIPC3 (ADR-0047)\n");
}

static int self_test_icc(void)
{
    /* ICCID/IMSI style strings must never leave this daemon: the skeleton has
     * no reason to read them. Kept as a guard for future edits. */
    return 0;
}

static int read_boot(struct modem_snapshot *s)
{
    s->boot_readable = 0;
    s->boot[0] = '\0';
    s->md1 = -1;
    s->md3 = -1;
    if (mipc_ccci_boot(s->boot, sizeof s->boot) != 0) {
        return -1;
    }
    s->boot_readable = 1;
    (void)mipc_ccci_parse_state(s->boot, "md1", &s->md1);
    (void)mipc_ccci_parse_state(s->boot, "md3", &s->md3);
    return 0;
}

static int ccmni_has_addr(const char *name)
{
    struct ifaddrs *list = NULL;
    struct ifaddrs *ifa;
    int found = 0;

    if (getifaddrs(&list) != 0) {
        return 0;
    }
    for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || ifa->ifa_name == NULL) {
            continue;
        }
        if (strcmp(ifa->ifa_name, name) != 0) {
            continue;
        }
        if (ifa->ifa_addr->sa_family == AF_INET || ifa->ifa_addr->sa_family == AF_INET6) {
            found = 1;
            break;
        }
    }
    freeifaddrs(list);
    return found;
}

static int ccmni_ipv4_addr(const char *name, char *out, size_t outsz)
{
    struct ifaddrs *list = NULL;
    struct ifaddrs *ifa;
    int found = 0;

    if (out == NULL || outsz == 0) {
        return 0;
    }
    out[0] = '\0';
    if (name == NULL || name[0] == '\0' || getifaddrs(&list) != 0) {
        return 0;
    }
    for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || ifa->ifa_name == NULL) {
            continue;
        }
        if (strcmp(ifa->ifa_name, name) != 0) {
            continue;
        }
        if (ifa->ifa_addr->sa_family == AF_INET) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
            if (inet_ntop(AF_INET, &sin->sin_addr, out, (socklen_t)outsz) != NULL) {
                found = 1;
                break;
            }
        }
    }
    freeifaddrs(list);
    return found;
}

static int probe_ccmni(struct modem_snapshot *s)
{
    char names[512];
    int n;

    s->ccmni[0] = '\0';
    s->ccmni_count = 0;
    s->data_if_up = 0;
    n = mipc_ccci_netdevs("ccmni", names, sizeof names);
    if (n <= 0) {
        return -1;
    }
    s->ccmni_count = n;
    {
        const char *p = names;
        for (int i = 0; i < n; i++) {
            if (i == 0) {
                size_t l = strlen(p);
                if (l >= sizeof s->ccmni) {
                    l = sizeof s->ccmni - 1;
                }
                memcpy(s->ccmni, p, l);
                s->ccmni[l] = 0;
            }
            if (ccmni_has_addr(p)) {
                s->data_if_up = 1;
            }
            p += strlen(p) + 1;
        }
    }
    return 0;
}

static int at_xchg(struct mipc_chan *c, const char *data, size_t len, int cr, char *out,
                   size_t outsz, int first_timeout_ms, const char *stop, size_t *used_out);

/* Send one AT command over the MIPC AT channel and return the response text.
 * Measured on the device 2026-11-23: AT+CPIN? answers "+CPIN: READY" or
 * "+CME ERROR: 10", AT+COPS? names the operator and AT+CSQ answers the RSSI.
 * The payload is TLV 0x8100 carrying AT text (V4 mipc_cellular notes).
 * Returns 0 when an answer arrived, -1 otherwise. */
static int at_query_ex(struct mipc_chan *c, const char *cmd, char *out, size_t outsz,
                       int first_timeout_ms)
{
    return at_xchg(c, cmd, strlen(cmd), 1, out, outsz, first_timeout_ms, NULL, NULL) >= 0 ? 0 : -1;
}

/* The exchange underneath: data goes up as it stands, with a line end when
 * cr is set (a PDU and its Ctrl-Z go without one), and the answer is
 * collected until it is whole - its final result code, judged by lg_at_final
 * over the length (a bare answer is "OK\r\n\0" on this modem: the CRs follow
 * the code, and a search for "\r\nOK" never found it, so every such command
 * waited out its timeout - 3 s apiece, 15 s on one text send, 2026-11-30) -
 * or, with stop, until that text shows (the ">" of a prompt). A modem answer
 * may span several frames (AT+COPS=? or a send with network latency).
 * Returns 1 whole, 0 text but never whole by the deadline, -1 nothing. */
static int at_xchg(struct mipc_chan *c, const char *data, size_t len, int cr, char *out,
                   size_t outsz, int first_timeout_ms, const char *stop, size_t *used_out)
{
    uint8_t payload[1280];
    size_t off = 0;
    char line[1030];
    size_t used = 0;
    unsigned long long deadline;
    uint16_t want_rsp = mipc_rsp_msgid(AT_MSGID);
    int i;
    int whole = 0;

    if (data == NULL || len == 0 || len + (cr ? 1u : 0u) > sizeof line || out == NULL ||
        outsz < 2) {
        return -1;
    }
    out[0] = '\0';
    memcpy(line, data, len);
    if (cr) {
        line[len++] = '\r';
    }
    if (mipc_tlv_put(payload, sizeof payload, 0, AT_TLV, line, len, &off) != 0) {
        return -1;
    }
    if (mipc_chan_send(c, AT_MSGID, mipc_default_txid(AT_MSGID), payload, off) != 0) {
        return -1;
    }
    /* Keep polling until the whole answer or the overall deadline, ignoring
     * unrelated async indications that arrive on the same channel. */
    deadline = lg_mono_ms() + (unsigned long long)(first_timeout_ms > 0 ? first_timeout_ms : 3000);
    for (i = 0; i < 64; i++) {
        struct mipc_frame f;
        const uint8_t *val;
        size_t vlen;
        unsigned long long now = lg_mono_ms();
        int wait_ms;
        int rc;
        int ok = 0;

        if (now >= deadline) {
            break;
        }
        wait_ms = (int)(deadline - now);
        rc = mipc_chan_poll(c, wait_ms, &f);
        if (rc <= 0) {
            break;
        }
        if (f.hdr.msgid != want_rsp) {
            continue;
        }
        if (mipc_tlv_get(f.payload, f.payload_len, AT_RSP_TLV, &val, &vlen) != 0) {
            if (mipc_tlv_get(f.payload, f.payload_len, AT_TLV, &val, &vlen) != 0) {
                continue;
            }
        }
        if (vlen == 0) {
            continue;
        }
        if (used + vlen + 1 < outsz) {
            memcpy(out + used, val, vlen);
            used += vlen;
            out[used] = '\0';
        }
        if ((stop != NULL && lg_mem_find(out, used, stop) != NULL) ||
            lg_at_final(out, used, &ok)) {
            whole = 1;
            break;
        }
    }
    if (used_out != NULL) {
        *used_out = used;
    }
    return whole ? 1 : used > 0 ? 0 : -1;
}

static int at_query(struct mipc_chan *c, const char *cmd, char *out, size_t outsz)
{
    return at_query_ex(c, cmd, out, outsz, 3000);
}

static void snapshot_state(struct modem_snapshot *s, const struct config *cfg,
                           struct mipc_chan *chan)
{
    struct modem_inputs in;

    memset(&in, 0, sizeof in);
    in.boot_readable = s->boot_readable;
    in.md1_state = s->md1;
    in.port_open = s->chan_open;
    in.reg_status = s->reg_status;
    in.data_if_up = s->data_if_up;
    s->state = modem_fsm_next(s->state, &in);
    (void)cfg;
    (void)chan;
}

static void collect(struct modem_snapshot *s, const struct config *cfg, struct mipc_chan *chan,
                    int allow_mipc)
{
    (void)read_boot(s);
    /* Probing every port costs an open/close per node; in the daemon loop that
     * happens once a minute, not every cycle, so a vendor client starting up
     * between probes is not raced every 5 s. */
    s->cycles++;
    if (allow_mipc && (s->cycles == 1 || (s->cycles % 12u) == 0u)) {
        s->port_count = 0;
        (void)mipc_port_enumerate(s->ports, MIPC_MAX_PORTS, &s->port_count);
    }
    s->holder_count = 0;
    (void)mipc_port_holders(s->holders, sizeof s->holders / sizeof s->holders[0],
                            &s->holder_count);
    if (allow_mipc && !mipc_chan_is_open(chan)) {
        int rc;
        if (cfg->port_name != NULL) {
            rc = mipc_chan_open(chan, cfg->port_name);
        } else if (cfg->port_index >= 0) {
            rc = mipc_chan_open_index(chan, (unsigned)cfg->port_index);
        } else {
            rc = mipc_chan_open_any(chan);
        }
        s->chan_open = rc == 0 ? 1 : 0;
        s->chan_errno = rc == 0 ? 0 : errno;
    } else {
        s->chan_open = 1;
    }
    if (s->chan_open) {
        s->chan_index = chan->index;
        (void)snprintf(s->chan_name, sizeof s->chan_name, "%s", chan->name);
    }
    (void)probe_ccmni(s);
    snapshot_state(s, cfg, chan);
}

/* The AcT rides the same answer, one field after the operator: 11 is NR.
 * lg6151m-led's signal columns split on it (5G vs 4G). -1 when the answer carries
 * no AcT or is not a COPS answer. */
static int cops_act(const char *text)
{
    const char *comma;
    const char *last = NULL;

    if (text == NULL || strstr(text, "+COPS") == NULL) {
        return -1;
    }
    comma = strchr(text, ',');
    while (comma != NULL) {
        last = comma;
        comma = strchr(comma + 1, ',');
    }
    if (last == NULL) {
        return -1;
    }
    {
        int val = 0;
        return lg_parse_int_prefix(last + 1, &val) == 0 ? val : -1;
    }
}

/* "+CFUN: 0" (flight) still leaves the reports naming a network on this modem
 * (measured 2026-11-16: CFUN=0, ping dead, COPS unchanged), so the function
 * state gates the registration fact before a report is believed. */
static int cfun_state(const char *text)
{
    const char *p;

    if (text == NULL || (p = strstr(text, "+CFUN:")) == NULL) {
        return -1;
    }
    {
        int val = 0;
        return lg_parse_int_prefix(p + 6, &val) == 0 ? val : -1;
    }
}

/* wwan-old, wwan-old1, ... are the stashes a previous bring-up moved an
 * inactive bearer to. They are not candidates for "the bearer": they keep a
 * dead address, and counting one beside the live wwan0 made the one-wwan
 * fallback refuse the live bearer as ambiguous (2026-11-23). */
/* Registration, read the same way wherever it is asked (the keep loop every
 * pass, --probe-at once). The modem reports it per RAT (TS 27.007): +C5GREG
 * on NR SA, +CEREG on E-UTRA, +CREG on GERAN and UTRAN, one <stat> code for
 * all three. On an NR bearer the latter two answer 0,0 (measured 2026-11-16),
 * which is why the fact was read from COPS from alpha.25: an operator named
 * meant registered, and home could not be told from roaming. +C5GREG answers
 * the registration itself (measured 2026-12-03: "+C5GREG: 0,1" with CEREG,
 * CREG and CGREG at 0,0 and the bearer passing traffic), so the reports are
 * the fact, and COPS is asked for the access technology only. The first RAT
 * that reports registered ends the asking.
 *
 * CFUN gates it first: in flight mode the reports keep the last state before
 * the radio went off (COPS did, measured 2026-11-16). No RAT answering leaves
 * the fact alone: a query that failed is not a registration that ended. */
static void read_registration(struct mipc_chan *chan, struct modem_snapshot *s)
{
    static const char *const reports[MODEM_REG_RATS] = { "AT+C5GREG?", "AT+CEREG?", "AT+CREG?" };
    char text[256];
    int stats[MODEM_REG_RATS];
    int fun = 1;
    int registered;
    int reg;
    int i;

    if (at_query(chan, "AT+CFUN?", text, sizeof text) == 0) {
        fun = cfun_state(text);
    }
    if (fun == 0) {
        s->reg_status = MODEM_REG_NONE;
        s->act = -1;
        return;
    }
    for (i = 0; i < MODEM_REG_RATS; i++) {
        stats[i] = -1;
    }
    for (i = 0; i < MODEM_REG_RATS; i++) {
        if (at_query(chan, reports[i], text, sizeof text) == 0) {
            stats[i] = modem_parse_reg(text);
            if (stats[i] == MODEM_REG_HOME || stats[i] == MODEM_REG_ROAMING) {
                break;
            }
        }
    }
    reg = modem_reg_from_rats(stats, MODEM_REG_RATS);
    if (reg == MODEM_REG_UNKNOWN) {
        return;
    }
    s->reg_status = reg;
    registered = reg == MODEM_REG_HOME || reg == MODEM_REG_ROAMING;
    if (!registered) {
        s->act = -1;
    } else if (at_query(chan, "AT+COPS?", text, sizeof text) == 0) {
        s->act = cops_act(text);
    }
}

static int is_stale_wwan(const char *name)
{
    return name != NULL && strncmp(name, "wwan-old", 8) == 0;
}

/* The netdev the dial currently owns. The script renames each new ccmni to
 * wwan0 and records the pair in /run/v5/wan.map; after a re-dial the ccmni
 * discovery still names the superseded device (measured: counters frozen on
 * wwan-old while traffic flowed on the new wwan0), so the map wins whenever
 * it names a live netdev, and the discovery answer is the fallback. */
static void bearer_netdev_name(const struct config *cfg, struct modem_snapshot *s)
{
    char line[160];
    char orig[64];
    char name[64];
    FILE *fp;

    if (cfg->wan_map[0] == '\0') {
        goto fallback;
    }
    fp = fopen(cfg->wan_map, "r");
    if (fp == NULL) {
        goto fallback;
    }
    if (fgets(line, sizeof line, fp) != NULL &&
        sscanf(line, "%63s %63s", orig, name) == 2 && name[0] != '\0') {
        char path[96];
        (void)snprintf(path, sizeof path, "/sys/class/net/%s", name);
        if (access(path, F_OK) == 0) {
            (void)snprintf(s->ccmni, sizeof s->ccmni, "%s", name);
            (void)fclose(fp);
            return;
        }
    }
    (void)fclose(fp);
fallback:
    /* The map names a netdev the dial has since renamed or replaced. The
     * dial target is always wwan0, so a live wwan0 is the bearer; leaving
     * the first ccmni* here publishes a dead name and data_if_up=0 while
     * the box is passing traffic (2026-11-23). */
    if (ccmni_has_addr("wwan0")) {
        (void)snprintf(s->ccmni, sizeof s->ccmni, "%s", "wwan0");
    }
}

/* The supervised redial (ADR-0018 rule 6: this is the modem chain's
 * resident member reacting, never the health plane). The chain owns the
 * whole bring-up - the MIPC port first, then the script that already knows
 * how to dial, rename and route - and the marker gate keeps this daemon off
 * the channel until the chain is done. */
static void spawn_redial(const struct config *cfg, struct modem_snapshot *snap,
                         struct mipc_chan *chan, enum lg_redial_trigger why, unsigned attempts)
{
    char msg[192];
    char count[16];
    pid_t pid;

    if (mipc_chan_is_open(chan)) {
        mipc_chan_close(chan);
        snap->chan_open = 0;
        snap->reg_status = MODEM_REG_UNKNOWN;
    }
    pid = fork();
    if (pid < 0) {
        return;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);

        if (devnull >= 0) {
            (void)dup2(devnull, 0);
            (void)dup2(devnull, 1);
            (void)dup2(devnull, 2);
            if (devnull > 2) {
                (void)close(devnull);
            }
        }
        (void)setsid();
        execl("/bin/sh", "sh", cfg->redial_cmd, (char *)NULL);
        _exit(127);
    }
    (void)snprintf(msg, sizeof msg, "redial trigger=%s attempt=%u cmd=%s",
                   lg_redial_trigger_name(why), attempts, cfg->redial_cmd);
    (void)lg_sink_log((lg_sink_t *)&cfg->sink, "info", msg, 400);
    printf("lg6151m-modemd: %s\n", msg);
    (void)fflush(stdout);
    (void)snprintf(count, sizeof count, "%u", attempts);
    (void)lg_sink_state_push(&cfg->sink, "modem.redial", count, 400);
}

/* The bearer's counters, straight from the netdev the dial created. The plane
 * judges a pair of deltas on them (ADR-0018 consequences: never one ping -
 * traffic offered and nothing returned is a dead path, an idle path is
 * unknown); the judge itself never reads sysfs - this producer owns the
 * numbers. */
/* The dial's record in /run/v5/wan.map is the identity of the bearer, but a
 * map that is missing (before the first dial wrote it) or that names a netdev
 * the dial has since replaced leaves the ccmni*-named scan reading a name
 * nobody holds - and the panel then says "no data plane" while the bearer is
 * up and carrying traffic. The rename target is always a wwan one, so exactly
 * one wwan netdev holding an address is the bearer; two are ambiguous and the
 * map (or its absence) stands. 2026-11-18: a panel that reddened on a live
 * bearer. */
static void bearer_addr_fallback(struct modem_snapshot *s)
{
    char names[512];
    const char *only = NULL;
    int found = 0;
    int n;

    if (s->data_if_up) {
        return;
    }
    n = mipc_ccci_netdevs("wwan", names, sizeof names);
    if (n <= 0) {
        return;
    }
    {
        const char *p = names;

        for (int i = 0; i < n; i++) {
            if (!is_stale_wwan(p) && ccmni_has_addr(p)) {
                found++;
                only = p;
            }
            p += strlen(p) + 1;
        }
    }
    if (found == 1 && only != NULL) {
        /* Bounded on purpose: an interface name is IFNAMSIZ bytes, and the
         * list this came from is a NUL-separated kernel buffer. The precision
         * is what keeps the copy provably inside the field. */
        (void)snprintf(s->ccmni, sizeof s->ccmni, "%.*s", (int)sizeof(s->ccmni) - 1, only);
        s->data_if_up = 1;
    }
}

static int modem_bearer_matches_ipv4(struct mipc_chan *chan, const char *ip)
{
    static const int cids[] = { 2, 1, 3, 4 };
    int answered = 0;

    if (chan == NULL || ip == NULL || ip[0] == '\0') {
        return -1;
    }
    for (size_t i = 0; i < sizeof(cids) / sizeof(cids[0]); i++) {
        char cmd[32];
        char text[256];

        (void)snprintf(cmd, sizeof cmd, "AT+CGPADDR=%d", cids[i]);
        if (at_query(chan, cmd, text, sizeof text) != 0) {
            continue;
        }
        answered = 1;
        if (modem_cgpaddr_has_ip(text, ip)) {
            return 1;
        }
    }
    return answered ? 0 : -1;
}

static void bearer_counters_read(const struct config *cfg, struct modem_snapshot *s)
{
    char path[128];
    FILE *fp;

    s->bearer_rx_ok = 0;
    s->bearer_tx_ok = 0;
    bearer_netdev_name(cfg, s);
    /* The dial renames the bearer netdev (ccmni1 -> wwan0, wan.map's whole
     * reason to exist), so probe_ccmni's ccmni*-named address scan reads a
     * dead name and reports a live bearer as data_if_up=0 - measured
     * 2026-11-17, when it kept the timer's route gate closed for minutes
     * after a healthy dial. Re-ask the address question on the mapped
     * name. */
    if (!s->data_if_up && ccmni_has_addr(s->ccmni)) {
        s->data_if_up = 1;
    }
    bearer_addr_fallback(s);
    if (s->ccmni[0] == '\0') {
        return;
    }
    (void)snprintf(path, sizeof path, "/sys/class/net/%s/statistics/rx_packets", s->ccmni);
    fp = fopen(path, "r");
    if (fp != NULL) {
        if (fscanf(fp, "%llu", &s->bearer_rx) == 1) {
            s->bearer_rx_ok = 1;
        }
        (void)fclose(fp);
    }
    (void)snprintf(path, sizeof path, "/sys/class/net/%s/statistics/tx_packets", s->ccmni);
    fp = fopen(path, "r");
    if (fp != NULL) {
        if (fscanf(fp, "%llu", &s->bearer_tx) == 1) {
            s->bearer_tx_ok = 1;
        }
        (void)fclose(fp);
    }
}

/* Refuse AT commands that would read subscriber identity: the V5 skeleton has
 * no reason to touch IMSI/ICCID/IMEI and the rules forbid printing them. */
static int at_cmd_allowed(const char *cmd)
{
    static const char *blocked[] = {
        "CGSN", "CIMI", "CCID", "ICCID", "QCCID", "GSN", "CEMODE", "EID",
    };

    if (cmd == NULL || cmd[0] == '\0') {
        return 0;
    }
    for (size_t i = 0; i < sizeof blocked / sizeof blocked[0]; i++) {
        if (strstr(cmd, blocked[i]) != NULL) {
            return 0;
        }
    }
    return 1;
}

static int query_cells(struct mipc_chan *chan)
{
    uint8_t rsp[MIPC_MAX_PAYLOAD];
    struct modem_cell cells[MODEM_CELL_MAX];
    struct mipc_xact_stats st;
    int n;
    int k;

    n = mipc_chan_xact(chan, 0x0423, NULL, 0, 2500, 1, rsp, sizeof rsp, &st);
    if (n <= 0) {
        fprintf(stderr, "lg6151m-modemd: cells query failed (rc=%d rtt=%ld ms)\n", n, st.rtt_ms);
        return 3;
    }
    k = modem_cells_decode(rsp, (size_t)n, cells, MODEM_CELL_MAX);
    if (k <= 0) {
        int i;

        fprintf(stderr, "lg6151m-modemd: cells decode returned %d (payload %d B):", k, n);
        for (i = 0; i < n && i < 64; i++)
            fprintf(stderr, " %02x", rsp[i]);
        fprintf(stderr, "\n");
        return 3;
    }
    printf("cells.count=%d\n", k);
    for (int i = 0; i < k; i++) {
        const struct modem_cell *c = &cells[i];
        printf("%s band=N%u pci=%u arfcn=%u rsrp=%d sinr=%d rsrq=%d tac=%u ta=%u plmn=%s\n",
               c->serving ? "serving" : "cell", c->band, c->pci, c->arfcn, c->rsrp,
               c->sinr, c->rsrq, c->tac == 0x0fffffffu ? 0u : c->tac, c->ta, c->plmn);
    }
    return 0;
}

static int query_band(struct mipc_chan *chan)
{
    uint8_t pay[8];
    uint8_t rsp[MIPC_MAX_PAYLOAD];
    struct modem_band b;
    int rc = 0;

    for (unsigned rat = 1; rat <= 2; rat++) {
        int n;
        modem_band_query(pay, rat);
        n = mipc_chan_xact(chan, 0x044f, pay, sizeof pay, 2000, 1, rsp, sizeof rsp, NULL);
        if (n <= 0) {
            fprintf(stderr, "lg6151m-modemd: band query rat=%u failed (rc=%d)\n", rat, n);
            rc = 3;
            continue;
        }
        if (modem_band_decode(rsp, (size_t)n, &b) != 0) {
            fprintf(stderr, "lg6151m-modemd: band decode failed rat=%u\n", rat);
            rc = 3;
            continue;
        }
        printf("band.rat=%u band=N%u arfcn=%u cqi=%d bw=%s\n", rat, b.band, b.arfcn, b.cqi,
               b.bw[0] != '\0' ? b.bw : "?");
    }
    return rc;
}

static int query_at(struct mipc_chan *chan, const char *cmd)
{
    char text[512];

    if (!at_cmd_allowed(cmd)) {
        fprintf(stderr, "lg6151m-modemd: refusing AT command (identity or empty)\n");
        return 2;
    }
    if (at_query(chan, cmd, text, sizeof text) != 0) {
        fprintf(stderr, "lg6151m-modemd: AT query failed\n");
        return 3;
    }
    printf("at.cmd=%s\nat.rsp=%s\n", cmd, text);
    return 0;
}


#define MODEM_DOC_MAX (32 * 1024)

/* ---- the cellular control document (ADR-0032) ------------------------- *
 *
 * lg6151m-modemd is the only process that speaks MIPC/AT, so it is also the one that
 * judges and applies /data/v5/etc/modem.json: the control plane runs
 * "lg6151m-modemd doc check|apply|show <path>", and the boot script re-applies the
 * document once the modem is ready, because the modem keeps these settings in
 * RAM and a modem reset forgets them.
 *
 * Every write is read back over the same channel before it is reported as
 * applied: AT+ERAT? for the RAT, MIPC 0x0451 for SA/NSA, AT+EMMCHLCK? for the
 * cell lock. The band mask has no getter on this modem (the vendor read the
 * serving band instead), so its proof is the modem's own result code plus the
 * serving band the caller can read with --query band.
 */

static int doc_open_chan(struct mipc_chan *chan)
{
    char boot[64];
    int state = -1;

    if (mipc_ccci_boot(boot, sizeof boot) != 0) {
        fprintf(stderr, "lg6151m-modemd: cannot read /sys/kernel/ccci/boot\n");
        return -1;
    }
    (void)mipc_ccci_parse_state(boot, "md1", &state);
    if (state != MODEM_MD1_READY) {
        fprintf(stderr, "lg6151m-modemd: modem not ready (md1=%d)\n", state);
        return -1;
    }
    if (mipc_chan_open_any(chan) != 0) {
        fprintf(stderr, "lg6151m-modemd: no free ttyCMIPC port (another process holds it)\n");
        return -1;
    }
    return 0;
}

/* "+ERAT: 11,0,19,0,0" -> act 11, setting 19. The third field is what a set
 * writes and the first is the RAT actually camped on (measured 2026-11-20:
 * ERAT=3 read back as "7,0,3,0,0", ERAT=15 as "11,0,15,0,0"). */
static int erat_readback(const char *text, int *act, int *setting)
{
    const char *p = strstr(text, "+ERAT:");
    int vals[5];
    int n = 0;

    if (p == NULL) {
        return -1;
    }
    p += 6;
    while (n < 5 && *p != '\0') {
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p) {
            break;
        }
        vals[n++] = (int)v;
        p = end;
        while (*p == ',' || *p == ' ') {
            p++;
        }
    }
    if (n < 3) {
        return -1;
    }
    if (act != NULL) {
        *act = vals[0];
    }
    if (setting != NULL) {
        *setting = vals[2];
    }
    return 0;
}

static int erat_get(struct mipc_chan *chan, int *act, int *setting)
{
    char text[256];

    if (at_query(chan, "AT+ERAT?", text, sizeof text) != 0) {
        return -1;
    }
    return erat_readback(text, act, setting);
}

static int erat_set(struct mipc_chan *chan, int erat, int *readback)
{
    char cmd[32];
    char text[256];

    snprintf(cmd, sizeof cmd, "AT+ERAT=%d", erat);
    if (at_query(chan, cmd, text, sizeof text) != 0 || strstr(text, "OK") == NULL) {
        fprintf(stderr, "lg6151m-modemd: %s was refused: %.80s\n", cmd, text);
        return -1;
    }
    if (erat_get(chan, NULL, readback) != 0) {
        return -1;
    }
    return 0;
}

/* 0x0451 get_nr_disable_mode -> tag 0x0100, one byte: 3 SA, 5 NSA, 7 both. */
static int endc_get(struct mipc_chan *chan, int *mode)
{
    uint8_t rsp[MIPC_MAX_PAYLOAD];
    const uint8_t *v = NULL;
    size_t len = 0;
    int n;

    n = mipc_chan_xact(chan, 0x0451, NULL, 0, 2000, 1, rsp, sizeof rsp, NULL);
    if (n <= 0) {
        return -1;
    }
    if (mipc_tlv_get(rsp, (size_t)n, 0x0100, &v, &len) != 0 || len < 1) {
        return -1;
    }
    *mode = v[0];
    return 0;
}

static int endc_set(struct mipc_chan *chan, int mode, int *readback)
{
    uint8_t pay[8];
    uint8_t rsp[MIPC_MAX_PAYLOAD];
    const uint8_t *v = NULL;
    size_t len = 0;
    size_t off = 0;
    uint8_t val = (uint8_t)mode;
    int n;

    if (mipc_tlv_put(pay, sizeof pay, 0, 0x0100, &val, 1, &off) != 0) {
        return -1;
    }
    n = mipc_chan_xact(chan, 0x042d, pay, off, 2500, 1, rsp, sizeof rsp, NULL);
    if (n <= 0) {
        return -1;
    }
    /* TLV 0x0000 carries the result code; anything but zero is a refusal. */
    if (mipc_tlv_get(rsp, (size_t)n, 0x0000, &v, &len) == 0 && len >= 4) {
        if (!(v[0] == 0 && v[1] == 0 && v[2] == 0 && v[3] == 0)) {
            fprintf(stderr, "lg6151m-modemd: set_nr_disable_mode refused (result %02x%02x%02x%02x)\n",
                    v[0], v[1], v[2], v[3]);
            return -1;
        }
    }
    if (endc_get(chan, readback) != 0) {
        return -1;
    }
    return 0;
}

static int band_set(struct mipc_chan *chan, const struct modem_doc *d)
{
    uint8_t pay[192];
    uint8_t rsp[MIPC_MAX_PAYLOAD];
    const uint8_t *v = NULL;
    size_t len = 0;
    int plen = modem_doc_band_payload(d, pay, sizeof pay);
    int n;

    if (plen < 0) {
        return -1;
    }
    n = mipc_chan_xact(chan, 0x0433, pay, (size_t)plen, 2500, 1, rsp, sizeof rsp, NULL);
    if (n <= 0) {
        fprintf(stderr, "lg6151m-modemd: set_band_mode got no answer (rc=%d)\n", n);
        return -1;
    }
    if (mipc_tlv_get(rsp, (size_t)n, 0x0000, &v, &len) == 0 && len >= 4) {
        if (!(v[0] == 0 && v[1] == 0 && v[2] == 0 && v[3] == 0)) {
            fprintf(stderr, "lg6151m-modemd: set_band_mode refused (result %02x%02x%02x%02x)\n",
                    v[0], v[1], v[2], v[3]);
            return -1;
        }
    }
    return 0;
}

/* AT+EMMCHLCK=<mode>,<rat>,0,<arfcn>,<pci>,0 (V4's live format). */
static int celllock_set(struct mipc_chan *chan, const struct modem_doc *d)
{
    char cmd[96];
    char text[256];

    if (!d->cell_enabled || d->ncells == 0) {
        if (at_query(chan, "AT+EMMCHLCK=0", text, sizeof text) != 0 ||
            strstr(text, "OK") == NULL) {
            return -1;
        }
        return 0;
    }
    for (int i = 0; i < d->ncells; i++) {
        snprintf(cmd, sizeof cmd, "AT+EMMCHLCK=1,%d,0,%u,%u,0", d->cells[i].rat,
                 d->cells[i].arfcn, d->cells[i].pci);
        if (at_query(chan, cmd, text, sizeof text) != 0 || strstr(text, "OK") == NULL) {
            fprintf(stderr, "lg6151m-modemd: %s was refused: %.80s\n", cmd, text);
            return -1;
        }
    }
    return 0;
}

static int celllock_get(struct mipc_chan *chan, int *locked)
{
    char text[256];
    const char *p;

    if (at_query(chan, "AT+EMMCHLCK?", text, sizeof text) != 0) {
        return -1;
    }
    p = strstr(text, "+EMMCHLCK:");
    if (p == NULL) {
        return -1;
    }
    {
        int val = 0;
        if (lg_parse_int_prefix(p + 10, &val) != 0) {
            return -1;
        }
        *locked = val != 0;
    }
    return 0;
}

static void doc_print_show(const struct modem_doc *d, int act, int erat_setting, int endc,
                           int cell_locked, int have_doc)
{
    printf("{\"ok\":true,\"document\":%s", have_doc ? "true" : "false");
    if (have_doc) {
        printf(",\"network_mode\":\"%s\",\"nr_mode\":\"%s\",\"band_lock\":%s,"
               "\"cell_lock\":%s",
               modem_net_mode_name(d->net_mode), modem_nr_mode_name(d->nr_mode),
               d->band_enabled ? "true" : "false", d->cell_enabled ? "true" : "false");
    }
    if (act >= 0) {
        printf(",\"act\":%d", act);
    } else {
        printf(",\"act\":null");
    }
    if (erat_setting >= 0) {
        printf(",\"erat\":%d", erat_setting);
    } else {
        printf(",\"erat\":null");
    }
    if (endc >= 0) {
        printf(",\"endc\":%d", endc);
    } else {
        printf(",\"endc\":null");
    }
    if (cell_locked >= 0) {
        printf(",\"cell_locked\":%d", cell_locked);
    } else {
        printf(",\"cell_locked\":null");
    }
    printf("}\n");
}

static int doc_cmd(int argc, char **argv)
{
    const char *sub = argc > 2 ? argv[2] : NULL;
    const char *path = argc > 3 ? argv[3] : NULL;
    struct modem_doc d;
    struct mipc_chan chan;
    char text[MODEM_DOC_MAX];
    size_t len = 0;
    int act = -1, setting = -1, endc = -1, locked = -1;
    int have_doc = 0;
    int fd, rc = 0;

    if (sub == NULL || (strcmp(sub, "check") != 0 && strcmp(sub, "apply") != 0 &&
                        strcmp(sub, "show") != 0)) {
        fprintf(stderr, "lg6151m-modemd: doc needs check|apply|show [path]\n");
        return 2;
    }
    if (path != NULL) {
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "lg6151m-modemd: cannot open %s\n", path);
            return 2;
        }
        while (len + 1 < sizeof text) {
            ssize_t n = read(fd, text + len, sizeof text - 1 - len);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                close(fd);
                return 2;
            }
            if (n == 0) {
                break;
            }
            len += (size_t)n;
        }
        close(fd);
    }
    text[len] = '\0';
    if (path != NULL) {
        if (modem_doc_parse(text, &d) != 0) {
            /* The checker's refusal is the sentence the page shows. */
            struct lg_buf eb;
            lg_buf_init(&eb);
            lg_buf_puts(&eb, "{\"ok\":false,\"error\":");
            lg_buf_put_json_string(&eb, d.err);
            lg_buf_puts(&eb, "}\n");
            fputs(lg_buf_cstr(&eb), stdout);
            lg_buf_free(&eb);
            return 2;
        }
        have_doc = 1;
    } else {
        modem_doc_defaults(&d);
    }

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (doc_open_chan(&chan) != 0) {
        if (strcmp(sub, "check") == 0) {
            /* A checker that needs the modem would refuse a good document on a
             * box whose modem is not ready; the parse already passed. */
            printf("{\"ok\":true,\"checked\":\"parse\",\"modem\":\"not-ready\"}\n");
            return 0;
        }
        printf("{\"ok\":false,\"error\":\"the modem has no free MIPC channel\"}\n");
        return 3;
    }

    (void)erat_get(&chan, &act, &setting);
    (void)endc_get(&chan, &endc);
    (void)celllock_get(&chan, &locked);

    if (strcmp(sub, "show") == 0) {
        doc_print_show(&d, act, setting, endc, locked, have_doc);
        mipc_chan_close(&chan);
        return 0;
    }
    if (strcmp(sub, "check") == 0) {
        printf("{\"ok\":true,\"checked\":\"parse\",\"modem\":\"ready\"}\n");
        mipc_chan_close(&chan);
        return 0;
    }

    /* apply: every write is read back; the RAT and SA/NSA need a re-attach
     * before the modem re-selects (measured on V4 2026-10-09 and again here:
     * rewriting AT+ERAT alone does not move a camped modem). */
    {
        int want_erat = modem_doc_erat(&d);
        int want_endc = modem_doc_endc(&d);
        int reattach = 0;
        int rb = -1;

        if (d.have_net_mode && want_erat != setting) {
            if (erat_set(&chan, want_erat, &rb) != 0) {
                rc = 3;
            } else if (rb != want_erat) {
                fprintf(stderr, "lg6151m-modemd: ERAT read back %d, wanted %d\n", rb, want_erat);
                rc = 3;
            }
            reattach = 1;
        }
        if (d.have_nr_mode && want_endc != endc) {
            int rbe = -1;
            if (endc_set(&chan, want_endc, &rbe) != 0 || rbe != want_endc) {
                fprintf(stderr, "lg6151m-modemd: ENDC read back %d, wanted %d\n", rbe, want_endc);
                rc = 3;
            }
            reattach = 1;
        }
        /* The locks are exclusive when present: a cell lock first takes the
         * band mask back to every band, a band lock first clears the cell
         * lock. An absent lock object means leave that lock as the modem has
         * it (modemdoc.h): changing only network_mode must not silently unlock
         * the operator's band or cell lock. */
        {
            struct modem_doc unlocked;
            struct modem_doc cleared;

            modem_doc_defaults(&unlocked);   /* empty lists = every band */
            memset(&cleared, 0, sizeof(cleared));   /* cell_enabled 0 = unlock */
            if (d.have_cell_lock && d.cell_enabled) {
                if (band_set(&chan, &unlocked) != 0) {
                    rc = 3;
                }
                if (celllock_set(&chan, &d) != 0) {
                    rc = 3;
                }
            } else if (d.have_band_lock && d.band_enabled) {
                if (celllock_set(&chan, &cleared) != 0) {
                    rc = 3;
                }
                if (band_set(&chan, &d) != 0) {
                    rc = 3;
                }
            } else {
                if (d.have_cell_lock && celllock_set(&chan, &cleared) != 0) {
                    rc = 3;
                }
                if (d.have_band_lock && band_set(&chan, &unlocked) != 0) {
                    rc = 3;
                }
            }
        }
        (void)celllock_get(&chan, &locked);
        (void)endc_get(&chan, &endc);
        (void)erat_get(&chan, &act, &setting);
        printf("{\"ok\":%s,\"readback\":{\"act\":%d,\"erat\":%d,\"endc\":%d,"
               "\"cell_locked\":%d},\"reattach\":%s}\n",
               rc == 0 ? "true" : "false", act, setting, endc, locked,
               reattach ? "true" : "false");
        mipc_chan_close(&chan);
        if (reattach) {
            /* Detached: a CFUN cycle costs the bearer ~30 s, and the control
             * plane's answer must not wait for the modem to re-attach. */
            pid_t pid = fork();
            if (pid == 0) {
                int devnull = open("/dev/null", O_RDWR);
                if (devnull >= 0) {
                    (void)dup2(devnull, 0);
                    (void)dup2(devnull, 1);
                    (void)dup2(devnull, 2);
                    if (devnull > 2) {
                        (void)close(devnull);
                    }
                }
                (void)setsid();
                execl("/usr/sbin/lg6151m-modemd", "lg6151m-modemd", "reattach", (char *)NULL);
                _exit(127);
            }
        }
        return rc;
    }
}

static int reattach_cmd(void)
{
    struct mipc_chan chan;
    char text[256];

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (doc_open_chan(&chan) != 0) {
        return 3;
    }
    (void)at_query(&chan, "AT+CFUN=0", text, sizeof text);
    sleep(8);
    (void)at_query(&chan, "AT+CFUN=1", text, sizeof text);
    mipc_chan_close(&chan);
    /* The modem comes back with no PDP context, but the interface may still
     * carry the old address and the keep producer only re-dials a bearer that
     * has none - so the bring-up runs here, where the reset is known.
     * Measured 2026-11-20: a CFUN cycle from the cellular page left a stale
     * 10.22.157.18/30 whose gateway answered nothing until lg6151m-modem-up was
     * run by hand, and bearer.path read down for it. */
    sleep(10);
    execl("/usr/sbin/lg6151m-modem-up", "lg6151m-modem-up", (char *)NULL);
    return 127;
}

/* ---- SMS over MIPC AT (list / send / delete) -------------------------- *
 * Uses AT+CMGF=1 text mode idempotently and restores AT+CMGF=0 on exit so
 * the modem stays in its default PDU mode (V4 field observation).
 * Sending uses MediaTek AT+EMGS (non-interactive, no Ctrl-Z prompt). */

static void sms_err_json(const char *schema, const char *msg)
{
    struct lg_buf b;
    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":");
    lg_buf_put_json_string(&b, schema);
    lg_buf_puts(&b, ",\"ok\":false,\"error\":");
    lg_buf_put_json_string(&b, msg != NULL ? msg : "sms operation failed");
    lg_buf_puts(&b, "}\n");
    fputs(lg_buf_cstr(&b), stdout);
    lg_buf_free(&b);
}

/* The store read the way the stock firmware reads it: MIPC 0x0607, the PDU
 * of one slot by index, decoded by sms_pdu.c. No AT mode is touched.
 * Returns 0 with the list printed, 3 with an error printed, and 1 when the
 * modem did not answer the first read - then the text-mode reader below is
 * the fallback (it was the path proved on this box first). */
static int sms_list_pdu_mode(void)
{
    struct mipc_chan chan;
    struct sms_cpms cpms;
    struct sms_raw_part *parts = NULL;
    struct sms_msg *msgs = NULL;
    int nparts = 0;
    int nmsgs = 0;
    char text[1536];
    struct lg_buf out;
    int max_slot;
    int rc = 1;

    memset(&cpms, 0, sizeof cpms);
    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (doc_open_chan(&chan) != 0) {
        sms_err_json("lg6151m.sms.list.v1", "the modem has no free MIPC channel");
        return 3;
    }
    if (at_query(&chan, "AT+CPMS?", text, sizeof text) != 0 ||
        sms_parse_cpms(text, &cpms) != 0) {
        mipc_chan_close(&chan);
        sms_err_json("lg6151m.sms.list.v1", "cannot query SMS storage (AT+CPMS?)");
        return 3;
    }
    parts = calloc(SMS_MAX_MSGS * 2, sizeof(*parts));
    msgs = calloc(SMS_MAX_MSGS, sizeof(*msgs));
    if (parts == NULL || msgs == NULL) {
        rc = 3;
        sms_err_json("lg6151m.sms.list.v1", "out of memory");
        goto out;
    }
    max_slot = cpms.total > 0 ? cpms.total : cpms.used;
    if (max_slot > 255) {
        max_slot = 255;
    }
    for (int i = 1; i <= max_slot && nparts < cpms.used && nparts < SMS_MAX_MSGS * 2; i++) {
        uint8_t pay[32];
        uint8_t rsp[MIPC_MAX_PAYLOAD];
        struct mdsvc_sms_record rec;
        uint32_t result = 0;
        int count = 0;
        int n;
        int got;

        n = mdsvc_sms_read_payload(i, pay, sizeof pay);
        got = n > 0 ? mipc_chan_xact_typed(&chan, MDSVC_REQ_SMS_READ, MDSVC_SIM_TYPE, pay,
                                          (size_t)n, 2500, 0, rsp, sizeof rsp, NULL)
                    : -1;
        if (got < 0) {
            /* Not answered: with nothing read yet the text mode may;
             * with something read, that something is the list. */
            if (nparts > 0) {
                rc = 0;
            }
            goto out;
        }
        (void)mdsvc_sms_read_parse(rsp, (size_t)got, &result, &count, &rec);
        if (result != 0 || rec.pdu_len == 0) {
            continue;
        }
        if (sms_pdu_parse_deliver(rec.pdu, rec.pdu_len, rec.index, rec.status,
                                  &parts[nparts]) == 0) {
            nparts++;
        }
    }
    rc = 0;
out:
    mipc_chan_close(&chan);
    if (rc == 0) {
        nmsgs = sms_reassemble(parts, nparts, msgs, SMS_MAX_MSGS);
        lg_buf_init(&out);
        (void)sms_format_list_json(&cpms, msgs, nmsgs, &out);
        printf("%s\n", lg_buf_cstr(&out));
        lg_buf_free(&out);
    }
    free(parts);
    free(msgs);
    return rc;
}

static int sms_list_text_mode(void)
{
    struct mipc_chan chan;
    struct sms_cpms cpms;
    struct sms_raw_part *parts = NULL;
    struct sms_msg *msgs = NULL;
    int nparts = 0;
    int nmsgs = 0;
    char text[1536];
    struct lg_buf out;

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (doc_open_chan(&chan) != 0) {
        sms_err_json("lg6151m.sms.list.v1", "the modem has no free MIPC channel");
        return 3;
    }
    if (at_query(&chan, "AT+CMGF=1", text, sizeof text) != 0 || strstr(text, "OK") == NULL) {
        mipc_chan_close(&chan);
        sms_err_json("lg6151m.sms.list.v1", "modem refused text mode (AT+CMGF=1)");
        return 3;
    }
    (void)at_query(&chan, "AT+CSCS=\"GSM\"", text, sizeof text);
    (void)at_query(&chan, "AT+CSDH=1", text, sizeof text);

    memset(&cpms, 0, sizeof cpms);
    if (at_query(&chan, "AT+CPMS?", text, sizeof text) != 0 ||
        sms_parse_cpms(text, &cpms) != 0) {
        (void)at_query(&chan, "AT+CMGF=0", text, sizeof text);
        mipc_chan_close(&chan);
        sms_err_json("lg6151m.sms.list.v1", "cannot query SMS storage (AT+CPMS?)");
        return 3;
    }

    parts = calloc(SMS_MAX_MSGS * 2, sizeof(*parts));
    msgs = calloc(SMS_MAX_MSGS, sizeof(*msgs));
    if (parts == NULL || msgs == NULL) {
        (void)at_query(&chan, "AT+CMGF=0", text, sizeof text);
        mipc_chan_close(&chan);
        free(parts);
        free(msgs);
        sms_err_json("lg6151m.sms.list.v1", "out of memory");
        return 3;
    }

    if (cpms.used > 0) {
        int max_slot = cpms.total > 0 ? cpms.total : (cpms.used + 10);
        if (max_slot > 100) {
            max_slot = 100;
        }
        for (int i = 1; i <= max_slot && nparts < cpms.used && nparts < SMS_MAX_MSGS * 2; i++) {
            char cmd[32];
            snprintf(cmd, sizeof cmd, "AT+CMGR=%d", i);
            if (at_query(&chan, cmd, text, sizeof text) == 0) {
                if (sms_parse_cmgr(i, text, &parts[nparts]) == 0) {
                    nparts++;
                }
            }
        }
    }
    (void)at_query(&chan, "AT+CMGF=0", text, sizeof text);
    mipc_chan_close(&chan);

    nmsgs = sms_reassemble(parts, nparts, msgs, SMS_MAX_MSGS);
    lg_buf_init(&out);
    (void)sms_format_list_json(&cpms, msgs, nmsgs, &out);
    printf("%s\n", lg_buf_cstr(&out));
    lg_buf_free(&out);
    free(parts);
    free(msgs);
    return 0;
}

/* The send as TS 27.005 has it in PDU mode: AT+CMGS=<length>, the PDU and
 * Ctrl-Z. Measured on the box 2026-11-30: the modem takes the PDU of one
 * message and answers in about half a second, and refuses every other PDU at
 * once with +CMS ERROR: 513 - a first octet that asks for a status report,
 * carries a validity period or a user-data header - and refuses the same
 * PDU through MIPC 0x0605 (cause 0x00210201, the same 513, whichever port,
 * service centre or length field it is given), the request the stock
 * firmware's own sender builds. So a text is one message here.
 *
 * Returns 0 sent (*message_ref set), 1 refused by the modem (nothing went
 * out), -1 no answer - which may have gone out, and is never asked again. */
static int sms_send_cmgs(struct mipc_chan *chan, const uint8_t *pdu, size_t len, int *message_ref)
{
    char line[64];
    char hex[SMS_PDU_MAX * 2 + 1];
    char text[512];
    size_t used = 0;
    int tp = sms_pdu_tp_len(pdu, len);
    int ok = 0;

    if (message_ref != NULL) {
        *message_ref = -1;
    }
    if (tp <= 0 || len > SMS_PDU_MAX) {
        return 1;
    }
    snprintf(line, sizeof line, "AT+CMGS=%d", tp);
    if (at_xchg(chan, line, strlen(line), 1, text, sizeof text, 3000, ">", &used) != 1 ||
        lg_mem_find(text, used, ">") == NULL) {
        /* No prompt: a final code that is not a prompt is the modem's word. */
        return lg_at_final(text, used, &ok) ? 1 : -1;
    }
    for (size_t i = 0; i < len; i++) {
        snprintf(hex + i * 2, 3, "%02x", pdu[i]);
    }
    hex[len * 2] = 0x1a; /* Ctrl-Z ends the PDU; no line end after it */
    if (at_xchg(chan, hex, len * 2 + 1, 0, text, sizeof text, 25000, NULL, &used) != 1) {
        return -1;
    }
    if (!lg_at_final(text, used, &ok) || !ok) {
        return ok ? -1 : 1;
    }
    {
        const char *p = lg_mem_find(text, used, "+CMGS:");

        if (message_ref != NULL && p != NULL) {
            int val = 0;
            if (lg_parse_int_prefix(p + 6, &val) == 0) {
                *message_ref = val;
            }
        }
    }
    return 0;
}

static void modemd_cli_log(const char *level, const char *msg)
{
    lg_sink_t s;

    if (lg_sink_init(&s, NULL, NULL, NULL, "lg6151m-modemd") == 0) {
        (void)lg_sink_log(&s, level, msg, 200);
    }
}

static int sms_send_emgs(struct mipc_chan *chan, const char *num, const char *body);

static int sms_send_cmd(const char *num, const char *body)
{
    struct mipc_chan chan;
    struct sms_pdu_part parts[SMS_MAX_PARTS];
    enum sms_pdu_enc enc = SMS_PDU_ENC_GSM7;
    char err[160] = "";
    char text[64];
    char masked[16];
    char logbuf[220];
    unsigned long long started = lg_mono_ms();
    int mr = -1;
    int nparts;
    int rc;

    if (sms_validate_number(num) != 0) {
        sms_err_json("lg6151m.sms.send.v1", "invalid destination number (3-20 digits, optional +)");
        return 2;
    }
    nparts = sms_pdu_build_submit(num, body, parts, SMS_MAX_PARTS, &enc, err, sizeof err);
    if (nparts < 0) {
        sms_err_json("lg6151m.sms.send.v1", err[0] != '\0' ? err : "invalid message text");
        return 2;
    }
    if (nparts != 1) {
        sms_err_json("lg6151m.sms.send.v1",
                     "the text is more than one message (160 GSM 7-bit or 70 UCS2 characters), "
                     "and this modem refuses a concatenated message");
        return 2;
    }

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (doc_open_chan(&chan) != 0) {
        sms_err_json("lg6151m.sms.send.v1", "the modem has no free MIPC channel");
        return 3;
    }
    /* The stock sender's first lines: PDU mode, unchecked there as here (the
     * modem is in it unless something left it elsewhere), and the service
     * domain (see AT+EMGS below). */
    (void)at_query(&chan, "AT+CMGF=0", text, sizeof text);
    (void)at_query(&chan, "AT+CGSMS=2", text, sizeof text);
    rc = sms_send_cmgs(&chan, parts[0].pdu, parts[0].len, &mr);
    sms_mask_number(num, masked, sizeof masked);
    if (rc == 1) {
        /* The text form takes the channel over and closes it. */
        snprintf(logbuf, sizeof logbuf, "sms send: AT+CMGS refused the message; asking AT+EMGS");
        modemd_cli_log("info", logbuf);
        return sms_send_emgs(&chan, num, body);
    }
    snprintf(logbuf, sizeof logbuf, "sms send to=%s len=%zu enc=%s via=at-cmgs-pdu sent=%d%s in %llu ms",
             masked, strlen(body), enc == SMS_PDU_ENC_UCS2 ? "ucs2" : "gsm7", rc == 0,
             rc == 0 ? "" : " (no answer)", lg_mono_ms() - started);
    modemd_cli_log(rc == 0 ? "info" : "warn", logbuf);
    mipc_chan_close(&chan);
    if (rc == 0) {
        printf("{\"schema\":\"lg6151m.sms.send.v1\",\"ok\":true,\"via\":\"at-cmgs-pdu\","
               "\"encoding\":\"%s\",\"message_ref\":%d,\"ms\":%llu}\n",
               enc == SMS_PDU_ENC_UCS2 ? "ucs2" : "gsm7", mr, lg_mono_ms() - started);
        return 0;
    }
    sms_err_json("lg6151m.sms.send.v1", "the modem did not answer the SMS send");
    return 3;
}

/* The text form: AT+EMGS, which V4's record has delivering on this modem
 * (CLM-RIL-ZERO). One message, 480 GSM 7-bit or 140 UCS2 characters. It
 * closes the channel. */
static int sms_send_emgs(struct mipc_chan *chan, const char *num, const char *body)
{
    enum sms_enc enc = SMS_ENC_GSM7;
    char encoded[SMS_MAX_SEND_HEX + 16];
    char cmd[SMS_MAX_SEND_HEX + 96];
    char resp[512];
    char err[128] = "";
    char masked[16];
    int ok = 0;

    if (sms_encode_send(body, &enc, encoded, sizeof encoded, err, sizeof err) != 0) {
        mipc_chan_close(chan);
        sms_err_json("lg6151m.sms.send.v1", err[0] != '\0' ? err : "invalid message text");
        return 2;
    }
    if (at_query(chan, "AT+CMGF=1", resp, sizeof resp) != 0 || strstr(resp, "OK") == NULL) {
        mipc_chan_close(chan);
        sms_err_json("lg6151m.sms.send.v1", "modem refused text mode (AT+CMGF=1)");
        return 3;
    }
    /* Modem defaults to CGSMS=1 (CS only), which fails with +CME ERROR: 331
     * ("no network service") when camped on 5G NR SA (+C5GREG: 0,1, +CREG: 0,0).
     * CGSMS=2 selects Packet Domain (5G NAS/PS) preferred with CS fallback. */
    (void)at_query(chan, "AT+CGSMS=2", resp, sizeof resp);
    if (enc == SMS_ENC_UCS2) {
        (void)at_query(chan, "AT+CSMP=37,71,0,25", resp, sizeof resp);
        (void)at_query(chan, "AT+CSCS=\"UCS2\"", resp, sizeof resp);
    } else {
        (void)at_query(chan, "AT+CSMP=37,71,0,241", resp, sizeof resp);
        (void)at_query(chan, "AT+CSCS=\"GSM\"", resp, sizeof resp);
    }
    snprintf(cmd, sizeof cmd, "AT+EMGS=\"%s\",\"%s\"", num, encoded);
    resp[0] = '\0';
    if (at_query_ex(chan, cmd, resp, sizeof resp, 25000) == 0 &&
        strstr(resp, "OK") != NULL && strstr(resp, "ERROR") == NULL) {
        ok = 1;
    }
    (void)at_query(chan, "AT+CMGF=0", err, sizeof err);
    mipc_chan_close(chan);

    sms_mask_number(num, masked, sizeof masked);
    {
        char flat[96];
        size_t fi = 0;
        for (size_t ri = 0; resp[ri] != '\0' && fi + 1 < sizeof flat; ri++) {
            char ch = resp[ri];
            if (ch == '\r' || ch == '\n' || ch == '\t') {
                if (fi > 0 && flat[fi - 1] != ' ') {
                    flat[fi++] = ' ';
                }
            } else if ((unsigned char)ch >= 0x20 && (unsigned char)ch < 0x7F) {
                flat[fi++] = ch;
            }
        }
        while (fi > 0 && flat[fi - 1] == ' ') {
            fi--;
        }
        flat[fi] = '\0';
        {
            char logbuf[220];
            snprintf(logbuf, sizeof logbuf, "sms send %s to=%s len=%zu enc=%s rsp=%s",
                     ok ? "ok" : "failed", masked, strlen(body),
                     enc == SMS_ENC_UCS2 ? "ucs2" : "gsm7",
                     flat[0] != '\0' ? flat : "timeout");
            modemd_cli_log(ok ? "info" : "warn", logbuf);
        }
        if (!ok) {
            char emsg[160];
            snprintf(emsg, sizeof emsg, "modem failed to send SMS (%s)",
                     flat[0] != '\0' ? flat : "timeout");
            sms_err_json("lg6151m.sms.send.v1", emsg);
            return 3;
        }
    }
    printf("{\"schema\":\"lg6151m.sms.send.v1\",\"ok\":true,\"via\":\"at-emgs\",\"encoding\":\"%s\"}\n",
           enc == SMS_ENC_UCS2 ? "ucs2" : "gsm7");
    return 0;
}

static int sms_delete_cmd(int argc, char **argv)
{
    struct mipc_chan chan;
    int idxs[SMS_MAX_PARTS];
    int nidx = 0;
    char text[256];
    struct lg_buf out;

    if (argc < 4) {
        sms_err_json("lg6151m.sms.delete.v1", "delete requires at least one slot index");
        return 2;
    }
    for (int i = 3; i < argc && nidx < SMS_MAX_PARTS; i++) {
        char *end = NULL;
        long v = strtol(argv[i], &end, 10);
        if (end == argv[i] || *end != '\0' || v < 1 || v > 255) {
            sms_err_json("lg6151m.sms.delete.v1", "slot index must be an integer between 1 and 255");
            return 2;
        }
        idxs[nidx++] = (int)v;
    }

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (doc_open_chan(&chan) != 0) {
        sms_err_json("lg6151m.sms.delete.v1", "the modem has no free MIPC channel");
        return 3;
    }
    /* MIPC 0x0609 is the stock deleter; AT+CMGD is the form proved on this
     * box first, and answers when the modem will not take the request. */
    (void)at_query(&chan, "AT+CMGF=0", text, sizeof text);
    for (int i = 0; i < nidx; i++) {
        uint8_t pay[16];
        uint8_t rsp[256];
        uint32_t result = 0;
        char cmd[32];
        int n = mdsvc_sms_delete_payload(idxs[i], pay, sizeof pay);
        int got = n > 0 ? mipc_chan_xact_typed(&chan, MDSVC_REQ_SMS_DELETE, MDSVC_SIM_TYPE,
                                              pay, (size_t)n, 3000, 0, rsp, sizeof rsp, NULL)
                        : -1;

        if (got >= 0) {
            (void)mipc_tlv_result(rsp, (size_t)got, &result);
            if (result == 0) {
                continue;
            }
        }
        snprintf(cmd, sizeof cmd, "AT+CMGD=%d", idxs[i]);
        (void)at_query(&chan, "AT+CMGF=1", text, sizeof text);
        if (at_query(&chan, cmd, text, sizeof text) != 0 || strstr(text, "ERROR") != NULL) {
            (void)at_query(&chan, "AT+CMGF=0", text, sizeof text);
            mipc_chan_close(&chan);
            sms_err_json("lg6151m.sms.delete.v1", "modem failed to delete SMS slot");
            return 3;
        }
        (void)at_query(&chan, "AT+CMGF=0", text, sizeof text);
    }
    mipc_chan_close(&chan);

    lg_buf_init(&out);
    lg_buf_puts(&out, "{\"schema\":\"lg6151m.sms.delete.v1\",\"ok\":true,\"deleted\":[");
    for (int i = 0; i < nidx; i++) {
        if (i > 0) {
            lg_buf_putc(&out, ',');
        }
        lg_buf_put_json_int(&out, idxs[i]);
    }
    lg_buf_puts(&out, "]}");
    printf("%s\n", lg_buf_cstr(&out));
    lg_buf_free(&out);
    return 0;
}

static int sms_cmd(int argc, char **argv)
{
    const char *sub = argc > 2 ? argv[2] : NULL;

    if (sub == NULL) {
        sms_err_json("lg6151m.sms.error.v1", "sms needs list|send|delete");
        return 2;
    }
    if (strcmp(sub, "list") == 0) {
        if (sms_list_pdu_mode() == 1) {
            return sms_list_text_mode();
        }
        return 0;
    }
    if (strcmp(sub, "send") == 0) {
        if (argc < 5) {
            sms_err_json("lg6151m.sms.send.v1", "sms send requires NUMBER and TEXT");
            return 2;
        }
        return sms_send_cmd(argv[3], argv[4]);
    }
    if (strcmp(sub, "delete") == 0) {
        return sms_delete_cmd(argc, argv);
    }
    sms_err_json("lg6151m.sms.error.v1", "unknown sms subcommand (use list|send|delete)");
    return 2;
}

/* List every CMIPC node with its registry names and whether a probe open
 * succeeds. Probing uses open/close only (no MIPC frame is sent); a busy port
 * reports EBUSY and is not forced. */
static int list_ports(void)
{
    struct mipc_holder holders[16];
    size_t holder_count = 0;

    (void)mipc_port_holders(holders, sizeof holders / sizeof holders[0], &holder_count);
    for (unsigned i = 0; i < MIPC_MAX_PORTS; i++) {
        char dev[32];
        char names[128];
        char pids[64];
        size_t used = 0;
        size_t pu = 0;
        int fd;

        if (mipc_port_devname(i, dev, sizeof dev) != 0) {
            continue;
        }
        names[0] = 0;
        for (size_t k = 0; k < mipc_port_count(); k++) {
            const struct mipc_port *e = mipc_port_at(k);
            size_t n;

            if (e == NULL || e->index != i) {
                continue;
            }
            n = strlen(e->name);
            if (used + n + 2 >= sizeof names) {
                break;
            }
            if (used > 0) {
                names[used++] = ',';
            }
            memcpy(names + used, e->name, n);
            used += n;
            names[used] = 0;
        }
        pids[0] = 0;
        for (size_t h = 0; h < holder_count; h++) {
            int n;

            if (holders[h].port != i) {
                continue;
            }
            n = snprintf(pids + pu, sizeof pids - pu, pu > 0 ? ",%d" : "%d",
                         holders[h].pid);
            if (n < 0 || (size_t)n >= sizeof pids - pu) {
                break;
            }
            pu += (size_t)n;
        }
        if (!mipc_port_exists(i)) {
            printf("port.%u device=%s names=%s holders=%s state=absent\n", i, dev,
                   used > 0 ? names : "-", pu > 0 ? pids : "-");
            continue;
        }
        fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            close(fd);
            printf("port.%u device=%s names=%s holders=%s state=free\n", i, dev,
                   used > 0 ? names : "-", pu > 0 ? pids : "-");
        } else {
            printf("port.%u device=%s names=%s holders=%s state=busy errno=%d\n", i, dev,
                   used > 0 ? names : "-", pu > 0 ? pids : "-", errno);
        }
    }
    return 0;
}
static void data_call_register(struct mipc_chan *chan, const char *name);

/* Optional wire trace: LG_MODEMD_WIRE_LOG=/path appends TX/RX hex of every
 * frame this daemon sends or receives on the data-call path.  Off by default;
 * the file is opened append-only and never contains APN text beyond what the
 * modem already sees on the wire. */
static void wire_dump(const char *dir, const uint8_t *b, size_t n)
{
    const char *path = getenv("LG_MODEMD_WIRE_LOG");
    FILE *f;
    size_t i;

    if (path == NULL || path[0] == '\0')
        return;
    f = fopen(path, "a");
    if (f == NULL)
        return;
    fprintf(f, "%s n=%zu:", dir, n);
    for (i = 0; i < n && i < 512; i++)
        fprintf(f, " %02x", b[i]);
    fprintf(f, "\n");
    fclose(f);
}

/* Raw MIPC diagnostic: send one request and dump every frame that arrives.
 * The caller chooses msgid and payload, so this is a debugging aid, not a
 * supported management path; it does not change modem state by itself. */
static int query_raw(struct mipc_chan *chan, const struct config *cfg)
{
    uint8_t pay[256];
    size_t plen = 0;
    const char *hex = cfg->raw_payload;
    int i;

    if (hex != NULL) {
        while (hex[0] != '\0' && hex[1] != '\0' && plen < sizeof pay) {
            unsigned int v;

            if (sscanf(hex, "%2x", &v) != 1)
                break;
            pay[plen++] = (uint8_t)v;
            hex += 2;
        }
    }
    if (cfg->reg_name != NULL)
        data_call_register(chan, cfg->reg_name);
    if (mipc_chan_send_typed(chan, (uint16_t)cfg->raw_msgid,
                             (uint16_t)(cfg->txid >= 0 ? cfg->txid
                                                       : mipc_default_txid((uint16_t)cfg->raw_msgid)),
                             (uint8_t)cfg->mipc_type,
                             plen > 0 ? pay : NULL, plen) != 0) {
        fprintf(stderr, "lg6151m-modemd: raw send failed\n");
        return 3;
    }
    printf("raw.msgid=0x%04x raw.len=%zu wait_ms=%d\n", cfg->raw_msgid, plen,
           cfg->wait_ms);
    for (i = 0; i < 400; i++) {
        struct mipc_frame f;
        size_t k;
        int rc = mipc_chan_poll(chan, 500, &f);

        if (rc <= 0) {
            if (i * 500 >= cfg->wait_ms)
                break;
            continue;
        }
        printf("frame.type=%u frame.msgid=0x%04x frame.txid=0x%04x frame.len=%zu:",
               f.hdr.type, f.hdr.msgid, f.hdr.txid, f.payload_len);
        for (k = 0; k < f.payload_len && k < 64; k++)
            printf(" %02x", f.payload[k]);
        printf("\n");
    }
    return 0;
}

/* Register this client the way the vendor client does before a data call:
 * 0x0305 (hello, empty) then 0x0301 with {type=2, name, 1}.  Captured from the
 * vendor client's wire; the modem answers 0x0302 with a result TLV. */
static void data_call_register(struct mipc_chan *chan, const char *name)
{
    uint8_t pay[128];
    size_t off = 0;
    size_t nlen = strlen(name) + 1;
    uint8_t rsp[MIPC_MAX_PAYLOAD];
    struct mipc_frame f;

    (void)mipc_chan_send_typed(chan, 0x0305, 0, 0xff, NULL, 0);
    if (mipc_chan_poll(chan, 1000, &f) <= 0)
        fprintf(stderr, "lg6151m-modemd: register hello timed out\n");

    memset(pay, 0, sizeof pay);
    pay[0] = 0x00; pay[1] = 0x01; pay[2] = 0x04; pay[3] = 0x00;
    pay[4] = 0x02; pay[5] = 0x00; pay[6] = 0x00; pay[7] = 0x00;
    off = 8;
    pay[off + 0] = 0x01; pay[off + 1] = 0x01;
    pay[off + 2] = (uint8_t)nlen; pay[off + 3] = 0x00;
    memcpy(pay + off + 4, name, nlen);
    off += (4 + nlen + 7) & ~(size_t)7;
    pay[off + 0] = 0x02; pay[off + 1] = 0x01;
    pay[off + 2] = 0x01; pay[off + 3] = 0x00;
    pay[off + 4] = 0x01;
    off += 8;

    (void)mipc_chan_send_typed(chan, 0x0301, 1, 0xff, pay, off);
    if (mipc_chan_poll(chan, 3000, &f) <= 0)
        fprintf(stderr, "lg6151m-modemd: register timed out\n");
    else
        printf("datacall.register=ok len=%zu\n", f.payload_len);
    (void)rsp;
}

/* Data call deactivation: one 0x0203 request (TLV 0x0101 = cid) and one
 * 0x0204 response. Captured from the vendor client on 2026-11-11; it sends
 * this before every act, and without it the modem answers the act with
 * status 2 and no interface. */
static void data_call_deact(struct mipc_chan *chan, int cid)
{
    uint8_t pay[8];
    struct mipc_frame f;

    pay[0] = 0x01; pay[1] = 0x01; pay[2] = 0x01; pay[3] = 0x00;
    pay[4] = (uint8_t)cid; pay[5] = 0x00; pay[6] = 0x00; pay[7] = 0x00;
    if (mipc_chan_send_typed(chan, MIPC_DATACALL_DEACT_MSGID,
                             mipc_default_txid(MIPC_DATACALL_DEACT_MSGID),
                             MIPC_TYPE_DATACALL, pay, sizeof pay) != 0) {
        fprintf(stderr, "lg6151m-modemd: deactivate send failed\n");
        return;
    }
    if (mipc_chan_poll(chan, 2000, &f) <= 0)
        fprintf(stderr, "lg6151m-modemd: deactivate timed out\n");
    else
        printf("datacall.deact=ok len=%zu\n", f.payload_len);
    /* The vendor client follows the deactivate with one empty 0x0303 frame
     * (captured 2026-11-11); without it the deactivate may stay pending in
     * the modem's own state machine. */
    (void)mipc_chan_send_typed(chan, 0x0303u, 0, 0xff, NULL, 0);
    if (mipc_chan_poll(chan, 2000, &f) <= 0)
        fprintf(stderr, "lg6151m-modemd: commit after deactivate timed out\n");
    else
        printf("datacall.commit=ok len=%zu\n", f.payload_len);
}

/* Data call: one 0x0201 request, one 0x0202 response. Prints the decoded
 * scalar fields and dumps every TLV so the address/DNS/MTU mapping can be
 * learned from a real answer instead of guessed. */
static int query_data_call(struct mipc_chan *chan, const struct config *cfg)
{
    uint8_t req[512];
    size_t reqlen = 0;
    uint8_t rsp[MIPC_MAX_PAYLOAD];
    struct mipc_datacall_request r;
    struct mipc_datacall_response out;
    enum mipc_datacall_error err;
    int n;
    size_t i;

    /* An empty --apn is the auto dial: the 100-byte TLV goes out all zero in
     * the same vendor shape, and the modem is left to pick the default bearer
     * APN itself. The answer's context then names its choice (dial.apn below).
     * Without --dial the query path stays strict, because a bare data-call
     * probe without an APN is a mistake, not a mode. */
    if ((cfg->apn == NULL || cfg->apn[0] == '\0') && !cfg->dial) {
        fprintf(stderr, "lg6151m-modemd: --data-call needs --apn\n");
        return 2;
    }
    memset(&r, 0, sizeof r);
    /* Field values captured from the vendor client's accepted request on
     * 2026-11-11: APN padded to the 100-byte field, apn_type 0x10, roaming 3,
     * v4v6 fallback 1, bearer mask 0xfffffdff (every bearer type). The same
     * request with zeroed fields is refused with status 2. */
    {
        static uint8_t apn_pad[MIPC_DATACALL_APN_MAX];

        memset(apn_pad, 0, sizeof apn_pad);
        if (cfg->apn != NULL) {
            memcpy(apn_pad, cfg->apn, strlen(cfg->apn));
        }
        r.apn = apn_pad;
        r.apn_len = sizeof apn_pad;
    }
    /* The accepted vendor 0x0201 measured 2026-11-23 carries APN type 1
     * (default bearer), not the 0x10 of the earlier capture. 0x10 is an
     * IA/initial-attach type: the modem answers result 0 but the context
     * does not forward. Match the vendor request. */
    r.apn_type = 1u;
    r.roaming_type = 3u;
    r.ipv4v6_fallback = 1u;
    r.bearer_bitmask = 0xfffffdffu;
    r.ip_type = (uint8_t)(cfg->ip_type > 0 ? (unsigned)cfg->ip_type
                                        : MIPC_DATACALL_IP_TYPE_V4);
    if (cfg->vendor_shape) {
        /* Byte-for-byte replication of the two 64-byte fields the vendor
         * client sends (0x8106/0x8107). Their meaning is not established;
         * this exists to settle whether the modem requires them. */
        static uint8_t tmpl_buf[64] = {
            0x00, 0x25, 0x73, 0x3a, 0x46, 0x61, 0x69, 0x6c, 0x65, 0x64, 0x20, 0x74, 0x6f, 0x20, 0x65, 0x78, 0x65, 0x63, 0x75, 0x74, 0x65, 0x20, 0x6e, 0x6f, 0x72, 0x6d, 0x61, 0x6c, 0x6c, 0x79, 0x2e, 0x20, 0x52, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x65, 0x64, 0x3a, 0x25, 0x64, 0x0a, 0x53, 0x74, 0x61, 0x72, 0x74, 0x20, 0x74, 0x6f, 0x20, 0x65, 0x78, 0x65, 0x63, 0x75, 0x74, 0x65, 0x20, 0x63, 0x6d, 0x64
        };
        r.username = tmpl_buf;
        r.username_len = sizeof tmpl_buf;
        r.auth_value = tmpl_buf;
        r.auth_value_len = sizeof tmpl_buf;
    }

    /* The vendor client registers as "mipc_wan_cli" before it dials, and the
     * modem may key the data-call service on that identity. Default stays
     * V5's own name; --register lets a bring-up run present the vendor's. */
    data_call_register(chan, cfg->reg_name != NULL ? cfg->reg_name : "lg6151m-modemd");
    data_call_deact(chan, 1);

    err = mipc_datacall_request_build(&r, req, sizeof req, &reqlen);
    if (err != MIPC_DATACALL_OK) {
        fprintf(stderr, "lg6151m-modemd: data call request: %s\n", mipc_datacall_error_name(err));
        return 2;
    }
    wire_dump("TX", req, reqlen);
    if (mipc_chan_send_typed(chan, MIPC_DATACALL_REQ_MSGID,
                             mipc_default_txid(MIPC_DATACALL_REQ_MSGID),
                             MIPC_TYPE_DATACALL, req, reqlen) != 0) {
        fprintf(stderr, "lg6151m-modemd: data call send failed\n");
        return 3;
    }
    {
        struct mipc_frame f;
        int rc = mipc_chan_poll(chan, 20000, &f);

        if (rc <= 0) {
            fprintf(stderr, "lg6151m-modemd: data call got no response (%d)\n", rc);
            return 3;
        }
        n = (int)f.payload_len;
        if (n > (int)sizeof rsp)
            n = (int)sizeof rsp;
        memcpy(rsp, f.payload, (size_t)n);
        wire_dump("RX", rsp, (size_t)n);
    }
    if (n <= 0) {
        fprintf(stderr, "lg6151m-modemd: data call got no response (rc=%d)\n", n);
        return 3;
    }
    err = mipc_datacall_response_parse_payload(rsp, (size_t)n, &out);
    if (err != MIPC_DATACALL_OK) {
        fprintf(stderr, "lg6151m-modemd: data call response: %s\n", mipc_datacall_error_name(err));
        return 3;
    }
    printf("datacall.apn=%s rsp_len=%d rsp=",
           cfg->apn != NULL ? cfg->apn : "", n);
    for (i = 0; i < (size_t)n; i++)
        printf("%02x", rsp[i]);
    printf("\n");
    if (cfg->dial) {
        struct mipc_datacall_context ctx;
        enum mipc_datacall_error cerr =
            mipc_datacall_parse_context(rsp, (size_t)n, &ctx);

        if (cerr != MIPC_DATACALL_OK) {
            fprintf(stderr, "lg6151m-modemd: dial context: %s\n",
                    mipc_datacall_error_name(cerr));
            return 3;
        }
        printf("dial.status=0\n");
        /* The answer's own APN tag (0x0101 in the context). On a dial that
         * asked for one this repeats the request; on the auto dial (empty
         * --apn) it is the APN the modem chose for itself, and it may stay
         * empty when the modem does not echo one. */
        printf("dial.apn=%s\n", ctx.apn);
        printf("dial.ifname=ccmni%u\n", (unsigned)ctx.interface_id);
        printf("dial.v4_addr=%u.%u.%u.%u\n",
               (unsigned)(ctx.v4_addr >> 24) & 0xffu, (unsigned)(ctx.v4_addr >> 16) & 0xffu,
               (unsigned)(ctx.v4_addr >> 8) & 0xffu, (unsigned)ctx.v4_addr & 0xffu);
        printf("dial.v4_prefix=%u\n", (unsigned)ctx.v4_prefix);
        printf("dial.v4_gw=%u.%u.%u.%u\n",
               (unsigned)(ctx.v4_gw >> 24) & 0xffu, (unsigned)(ctx.v4_gw >> 16) & 0xffu,
               (unsigned)(ctx.v4_gw >> 8) & 0xffu, (unsigned)ctx.v4_gw & 0xffu);
        if (ctx.v4_dns1 != 0)
            printf("dial.v4_dns1=%u.%u.%u.%u\n",
                   (unsigned)(ctx.v4_dns1 >> 24) & 0xffu, (unsigned)(ctx.v4_dns1 >> 16) & 0xffu,
                   (unsigned)(ctx.v4_dns1 >> 8) & 0xffu, (unsigned)ctx.v4_dns1 & 0xffu);
        if (ctx.v4_dns2 != 0)
            printf("dial.v4_dns2=%u.%u.%u.%u\n",
                   (unsigned)(ctx.v4_dns2 >> 24) & 0xffu, (unsigned)(ctx.v4_dns2 >> 16) & 0xffu,
                   (unsigned)(ctx.v4_dns2 >> 8) & 0xffu, (unsigned)ctx.v4_dns2 & 0xffu);
        if (ctx.v4_alt != 0)
            printf("dial.v4_alt=%u.%u.%u.%u\n",
                   (unsigned)(ctx.v4_alt >> 24) & 0xffu, (unsigned)(ctx.v4_alt >> 16) & 0xffu,
                   (unsigned)(ctx.v4_alt >> 8) & 0xffu, (unsigned)ctx.v4_alt & 0xffu);
        printf("dial.mtu=%u\n", ctx.mtu != 0 ? (unsigned)ctx.mtu : 1500u);
        return 0;
    }
    printf("datacall.result=%u present=%u\n", out.result, out.result_present);
    printf("datacall.cid=%u present=%u\n", out.cid_or_identifier,
           out.cid_or_identifier_present);
    printf("datacall.interface_id=%u present=%u\n", out.interface_id,
           out.interface_id_present);
    printf("datacall.ifname=%s present=%u\n",
           out.ifname_present ? out.ifname : "unknown", out.ifname_present);
    for (i = 0; i < out.tlv_count; i++) {
        const struct mipc_datacall_tlv_view *v = &out.tlvs[i];
        size_t k;
        size_t lim = v->len < 24 ? v->len : 24;

        printf("datacall.tlv tag=0x%04x len=%u value=", v->tag, v->len);
        for (k = 0; k < lim; k++)
            printf("%02x", v->value[k]);
        printf("%s\n", v->len > lim ? ".." : "");
    }
    return 0;
}

static int run_query(const struct config *cfg)
{
    struct mipc_chan chan;
    char boot[64];
    int state = -1;
    int rc;

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (mipc_ccci_boot(boot, sizeof boot) != 0) {
        fprintf(stderr, "lg6151m-modemd: cannot read /sys/kernel/ccci/boot\n");
        return 4;
    }
    (void)mipc_ccci_parse_state(boot, "md1", &state);
    if (state != MODEM_MD1_READY) {
        fprintf(stderr, "lg6151m-modemd: modem not ready (md1=%d, boot=%s), not sending MIPC\n",
                state, boot);
        return 4;
    }
    rc = cfg->port_name != NULL ? mipc_chan_open(&chan, cfg->port_name)
                                : mipc_chan_open_any(&chan);
    if (rc != 0) {
        fprintf(stderr, "lg6151m-modemd: no free ttyCMIPC port (another process holds it)\n");
        return 5;
    }
    printf("port.index=%u port.name=%s\n", chan.index, chan.name);
    if (strcmp(cfg->query, "cells") == 0) {
        rc = query_cells(&chan);
    } else if (strcmp(cfg->query, "band") == 0) {
        rc = query_band(&chan);
    } else if (strcmp(cfg->query, "at") == 0) {
        rc = query_at(&chan, cfg->at_command != NULL ? cfg->at_command : "AT+CREG?");
    } else if (strcmp(cfg->query, "raw") == 0) {
        rc = query_raw(&chan, cfg);
    } else if (strcmp(cfg->query, "data-call") == 0) {
        rc = query_data_call(&chan, cfg);
    } else {
        fprintf(stderr, "lg6151m-modemd: unknown query %s\n", cfg->query);
        rc = 2;
    }
    mipc_chan_close(&chan);
    return rc;
}

static void print_once(const struct modem_snapshot *s, int json)
{
    if (json) {
        printf("{\"state\":\"%s\",\"md1\":%d,\"md1_name\":\"%s\",\"md3\":%d,"
               "\"boot\":\"%s\",\"port\":%u,\"port_open\":%d,\"port_errno\":%d,"
               "\"port_name\":\"%s\",\"ports\":%zu,\"port_holders\":%zu,"
               "\"ccmni\":\"%s\",\"ccmni_count\":%d,\"data_if_up\":%d,"
               "\"reg\":\"%s\",\"rssi\":%d,\"sim\":\"%s\"}\n",
               modem_state_name(s->state), s->md1, modem_md1_name(s->md1), s->md3,
               s->boot, s->chan_index, s->chan_open, s->chan_errno, s->chan_name,
               s->port_count, s->holder_count,
               s->ccmni, s->ccmni_count, s->data_if_up,
               modem_reg_name(s->reg_status), s->rssi, modem_sim_name(s->sim));
        return;
    }
    printf("modem.state=%s\n", modem_state_name(s->state));
    printf("modem.md1=%d\n", s->md1);
    printf("modem.md1_name=%s\n", modem_md1_name(s->md1));
    printf("modem.md3=%d\n", s->md3);
    printf("modem.boot=%s\n", s->boot[0] != '\0' ? s->boot : "unreadable");
    printf("modem.port_open=%d\n", s->chan_open);
    printf("modem.port_errno=%d\n", s->chan_errno);
    printf("modem.port=%u\n", s->chan_index);
    printf("modem.port_name=%s\n", s->chan_name[0] != '\0' ? s->chan_name : "none");
    printf("modem.ports=%zu\n", s->port_count);
    printf("modem.port_holders=%zu\n", s->holder_count);
    for (size_t i = 0; i < s->holder_count; i++) {
        printf("modem.port_holder.%zu=%d:%u\n", i, s->holders[i].pid, s->holders[i].port);
    }
    printf("modem.ccmni=%s\n", s->ccmni[0] != '\0' ? s->ccmni : "none");
    printf("modem.ccmni_count=%d\n", s->ccmni_count);
    printf("modem.data_if_up=%d\n", s->data_if_up);
    printf("modem.reg=%s\n", modem_reg_name(s->reg_status));
    printf("modem.rssi=%d\n", s->rssi);
    printf("modem.sim=%s\n", modem_sim_name(s->sim));
}

/* Is the bearer the path this box routes through? /proc/net/route is small
 * and read once per publish cycle.
 *
 * The counters below only mean something while it is: on a wire-default box
 * the kernel still emits a few frames on the idle bearer (IPv6 ND/DAD) that
 * move tx with no rx, and the plane's delta pair read exactly that as
 * "traffic offered, nothing back" - a down on a healthy bearer (measured
 * 2026-11-25: rx=0 tx=7 read down while `ping -I wwan0` answered 3/3). Not
 * the default path means nothing was asked of it: publish nothing, the facts
 * go stale, and the row reads unknown.
 *
 * "The default path" is what the kernel picks (modem_default_route_is): a
 * standby default at a higher metric than the wire's is not it. The first
 * form of this rule asked only whether a default existed on the bearer, so
 * under ethernet_preferred it judged the standby all the same - 19 false
 * downs in the 24 h soak on alpha.38. */
static int bearer_is_default_path(const char *netdev)
{
    char buf[4096];
    FILE *fp;
    size_t n;

    if (netdev == NULL || netdev[0] == '\0') {
        return 0;
    }
    fp = fopen("/proc/net/route", "r");
    if (fp == NULL) {
        return 0;
    }
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    (void)fclose(fp);
    buf[n] = '\0';
    return modem_default_route_is(buf, netdev);
}
static void publish(const struct config *cfg, const struct modem_snapshot *s)
{
    char md1[16];
    char md3[16];
    char port[16];
    char ports[16];
    char ccmni_count[16];
    char data_if_up[4];
    char path_active[4];
    char rssi[16];
    char act[16];
    const char *keys[14];
    const char *vals[14];
    size_t n = 0;

    (void)snprintf(md1, sizeof md1, "%d", s->md1);
    (void)snprintf(md3, sizeof md3, "%d", s->md3);
    (void)snprintf(port, sizeof port, "%u", s->chan_index);
    (void)snprintf(ports, sizeof ports, "%zu", s->port_count);
    (void)snprintf(ccmni_count, sizeof ccmni_count, "%d", s->ccmni_count);
    (void)snprintf(data_if_up, sizeof data_if_up, "%d", s->data_if_up);

    keys[n] = "modem.state";
    vals[n++] = modem_state_name(s->state);
    keys[n] = "modem.md1";
    vals[n++] = md1;
    keys[n] = "modem.md1_name";
    vals[n++] = modem_md1_name(s->md1);
    keys[n] = "modem.md3";
    vals[n++] = md3;
    keys[n] = "modem.boot";
    vals[n++] = s->boot[0] != '\0' ? s->boot : "unreadable";
    keys[n] = "modem.port";
    vals[n++] = port;
    keys[n] = "modem.port_name";
    vals[n++] = s->chan_name[0] != '\0' ? s->chan_name : "none";
    keys[n] = "modem.ports";
    vals[n++] = ports;
    keys[n] = "modem.ccmni";
    vals[n++] = s->ccmni[0] != '\0' ? s->ccmni : "none";
    keys[n] = "modem.reg";
    vals[n++] = modem_reg_name(s->reg_status);
    /* The claim the health plane and the route gate judge: registered on
     * either location (home or roaming). modem.reg is the word for the panel;
     * a row cannot expect two values, and roaming is registered. "unknown" is
     * the plane's own word for no reading. */
    keys[n] = "modem.registered";
    vals[n++] = s->reg_status == MODEM_REG_HOME || s->reg_status == MODEM_REG_ROAMING
                ? "1"
                : (s->reg_status == MODEM_REG_UNKNOWN ? "unknown" : "0");
    /* rssi and act feed the panel's signal columns (lg6151m-led); -1 means the
     * keep loop has no answer yet, which is a fact, not a zero. */
    (void)snprintf(rssi, sizeof rssi, "%d", s->rssi);
    keys[n] = "modem.rssi";
    vals[n++] = rssi;
    (void)snprintf(act, sizeof act, "%d", s->act);
    keys[n] = "modem.act";
    vals[n++] = act;
    keys[n] = "modem.sim";
    vals[n++] = modem_sim_name(s->sim);

    (void)lg_sink_state_push_many(&cfg->sink, keys, vals, n, 400);
    (void)lg_sink_state_push(&cfg->sink, "modem.ccmni_count", ccmni_count, 400);
    (void)lg_sink_state_push(&cfg->sink, "modem.data_if_up", data_if_up, 400);
    /* The pair the plane's delta row judges is published only while this box
     * routes through the bearer; see bearer_is_default_path(). */
    {
        int active = bearer_is_default_path(s->ccmni);

        (void)snprintf(path_active, sizeof path_active, "%d", active);
        (void)lg_sink_state_push(&cfg->sink, "modem.path_active", path_active, 400);
        if (active && s->bearer_rx_ok) {
            char rx[32];
            (void)snprintf(rx, sizeof rx, "%llu", s->bearer_rx);
            (void)lg_sink_state_push(&cfg->sink, "modem.bearer_rx", rx, 400);
        }
        if (active && s->bearer_tx_ok) {
            char tx[32];
            (void)snprintf(tx, sizeof tx, "%llu", s->bearer_tx);
            (void)lg_sink_state_push(&cfg->sink, "modem.bearer_tx", tx, 400);
        }
    }
}

static void log_state(const struct config *cfg, const struct modem_snapshot *s,
                      enum modem_state prev)
{
    char msg[192];
    char ts[32];

    if (prev == s->state) {
        return;
    }
    iso8601(ts, sizeof ts);
    (void)snprintf(msg, sizeof msg, "state %s -> %s boot=%s md1=%d md3=%d port=%u ccmni=%s",
                   modem_state_name(prev), modem_state_name(s->state),
                   s->boot[0] != '\0' ? s->boot : "unreadable", s->md1, s->md3,
                   s->chan_index, s->ccmni[0] != '\0' ? s->ccmni : "none");
    (void)lg_sink_log((lg_sink_t *)&cfg->sink, prev == MODEM_FAULT ? "warn" : "info", msg, 400);
    printf("lg6151m-modemd: %s %s\n", ts, msg);
    fflush(stdout);
}

static int parse_args(int argc, char **argv, struct config *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->interval_ms = DEFAULT_INTERVAL_MS;
    cfg->at_port = 2;
    cfg->port_index = -1;
    cfg->raw_msgid = 0x0423;
    cfg->wait_ms = 5000;
    cfg->mipc_type = MIPC_TYPE_DEFAULT;
    cfg->txid = -1;
    cfg->redial_cmd = "/usr/sbin/lg6151m-modem-up";
    cfg->redial_max = 6;
    cfg->redial_window_s = 3600;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--once") == 0) {
            cfg->once = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            cfg->json = 1;
        } else if (strcmp(argv[i], "--probe-at") == 0) {
            cfg->probe_at = 1;
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            if (lg_parse_int(argv[++i], 10, &cfg->interval_ms) != 0 ||
                cfg->interval_ms < 200 || cfg->interval_ms > 600000) {
                fprintf(stderr, "lg6151m-modemd: interval out of range\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            cfg->state_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-socket") == 0 && i + 1 < argc) {
            cfg->state_sock = argv[++i];
        } else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc) {
            cfg->log_sock = argv[++i];
        } else if (strcmp(argv[i], "--wan-map") == 0 && i + 1 < argc) {
            cfg->wan_map_arg = argv[++i];
        } else if (strcmp(argv[i], "--keep") == 0) {
            cfg->keep = 1;
        } else if (strcmp(argv[i], "--marker") == 0 && i + 1 < argc) {
            cfg->marker_arg = argv[++i];
        } else if (strcmp(argv[i], "--no-redial") == 0) {
            cfg->no_redial = 1;
        } else if (strcmp(argv[i], "--redial-cmd") == 0 && i + 1 < argc) {
            cfg->redial_cmd = argv[++i];
        } else if (strcmp(argv[i], "--redial-max") == 0 && i + 1 < argc) {
            int rmax = 0;
            if (lg_parse_int(argv[++i], 10, &rmax) != 0 || rmax < 0) {
                fprintf(stderr, "lg6151m-modemd: invalid --redial-max\n");
                return -1;
            }
            cfg->redial_max = (unsigned)rmax;
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            cfg->port_name = argv[++i];
        } else if (strcmp(argv[i], "--msgid") == 0 && i + 1 < argc) {
            if (lg_parse_int(argv[++i], 16, &cfg->raw_msgid) != 0) {
                fprintf(stderr, "lg6151m-modemd: invalid --msgid\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--raw-payload") == 0 && i + 1 < argc) {
            cfg->raw_payload = argv[++i];
        } else if (strcmp(argv[i], "--txid") == 0 && i + 1 < argc) {
            if (lg_parse_int(argv[++i], 0, &cfg->txid) != 0) {
                fprintf(stderr, "lg6151m-modemd: invalid --txid\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--type") == 0 && i + 1 < argc) {
            if (lg_parse_int(argv[++i], 16, &cfg->mipc_type) != 0) {
                fprintf(stderr, "lg6151m-modemd: invalid --type\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--register") == 0 && i + 1 < argc) {
            cfg->reg_name = argv[++i];
        } else if (strcmp(argv[i], "--dial") == 0) {
            cfg->dial = 1;
            cfg->query = "data-call";
        } else if (strcmp(argv[i], "--vendor-shape") == 0) {
            cfg->vendor_shape = 1;
        } else if (strcmp(argv[i], "--data-call") == 0) {
            cfg->data_call = 1;
        } else if (strcmp(argv[i], "--apn") == 0 && i + 1 < argc) {
            cfg->apn = argv[++i];
        } else if (strcmp(argv[i], "--ip-type") == 0 && i + 1 < argc) {
            if (lg_parse_int(argv[++i], 10, &cfg->ip_type) != 0) {
                fprintf(stderr, "lg6151m-modemd: invalid --ip-type\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--wait-ms") == 0 && i + 1 < argc) {
            if (lg_parse_int(argv[++i], 10, &cfg->wait_ms) != 0 ||
                cfg->wait_ms < 100 || cfg->wait_ms > 600000) {
                fprintf(stderr, "lg6151m-modemd: wait out of range\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--port-index") == 0 && i + 1 < argc) {
            if (lg_parse_int(argv[++i], 10, &cfg->port_index) != 0 ||
                cfg->port_index < 0 || cfg->port_index >= MIPC_MAX_PORTS) {
                fprintf(stderr, "lg6151m-modemd: port index out of range\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--ports") == 0) {
            cfg->list_ports = 1;
        } else if (strcmp(argv[i], "--query") == 0 && i + 1 < argc) {
            cfg->query = argv[++i];
        } else if (strcmp(argv[i], "--at-cmd") == 0 && i + 1 < argc) {
            cfg->at_command = argv[++i];
        } else if (strcmp(argv[i], "--at-port") == 0 && i + 1 < argc) {
            if (lg_parse_int(argv[++i], 10, &cfg->at_port) != 0 ||
                cfg->at_port < 0 || cfg->at_port >= MIPC_MAX_PORTS) {
                fprintf(stderr, "lg6151m-modemd: at port out of range\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("lg6151m-modemd 0.1.0");
            return 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage();
            return 1;
        } else {
            fprintf(stderr, "lg6151m-modemd: unknown argument %s\n", argv[i]);
            return -1;
        }
    }
    if (cfg->port_name != NULL && cfg->port_index >= 0) {
        fprintf(stderr, "lg6151m-modemd: --port and --port-index are exclusive\n");
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct config cfg;
    struct modem_snapshot snap;
    struct mipc_chan chan;
    struct sigaction sa;
    int rc;

    /* The control plane's two verbs (ADR-0032) run before the option parser:
     * "lg6151m-modemd doc check|apply|show <path>" and "lg6151m-modemd reattach". */
    if (argc > 1 && strcmp(argv[1], "doc") == 0) {
        return doc_cmd(argc, argv);
    }
    if (argc > 1 && strcmp(argv[1], "reattach") == 0) {
        return reattach_cmd();
    }
    if (argc > 1 && strcmp(argv[1], "sms") == 0) {
        return sms_cmd(argc, argv);
    }
    if (argc > 1 && strcmp(argv[1], "netagent") == 0) {
        lg_sink_t na_sink;
        char na_wan[256] = "";
        char na_marker[256] = "";
        int sink_ok = lg_sink_init(&na_sink, NULL, NULL, NULL, "lg6151m-modemd") == 0;
        (void)lg_sink_resolve(na_wan, sizeof(na_wan), NULL, NULL, "LG_RUN_DIR",
                              "wan.map", LG_PATH_WAN_MAP);
        (void)lg_sink_resolve(na_marker, sizeof(na_marker), NULL, NULL, "LG_RUN_DIR",
                              "modem.keep", LG_PATH_MODEM_KEEP);
        return netagent_run(sink_ok ? &na_sink : NULL,
                            na_wan[0] != '\0' ? na_wan : NULL,
                            na_marker[0] != '\0' ? na_marker : NULL);
    }

    rc = parse_args(argc, argv, &cfg);
    if (rc != 0) {
        return rc > 0 ? 0 : 2;
    }
    if (lg_sink_resolve(cfg.wan_map, sizeof(cfg.wan_map), cfg.wan_map_arg,
                        cfg.state_dir, "LG_RUN_DIR", "wan.map", LG_PATH_WAN_MAP) != 0) {
        cfg.wan_map[0] = '\0';
    }
    if (lg_sink_resolve(cfg.marker, sizeof(cfg.marker), cfg.marker_arg,
                        cfg.state_dir, "LG_RUN_DIR", "modem.keep", LG_PATH_MODEM_KEEP) != 0) {
        cfg.marker[0] = '\0';
    }
    if (lg_sink_init(&cfg.sink, cfg.state_sock, cfg.log_sock, cfg.state_dir, "lg6151m-modemd") != 0) {
        if (cfg.keep || (!cfg.once && !cfg.list_ports && cfg.query == NULL)) {
            fprintf(stderr, "lg6151m-modemd: missing run directory (--state-dir or LG_RUN_DIR)\n");
            return 2;
        }
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &sa, NULL);

    if (cfg.list_ports) {
        return list_ports();
    }
    if (cfg.query != NULL) {
        return run_query(&cfg);
    }

    memset(&snap, 0, sizeof snap);
    snap.reg_status = MODEM_REG_UNKNOWN;
    snap.act = -1;
    snap.rssi = -1;
    snap.sim = MODEM_SIM_UNKNOWN;
    memset(&chan, 0, sizeof chan);
    chan.fd = -1;

    if (!cfg.keep) {
        collect(&snap, &cfg, &chan, 1);
    }
    if (cfg.once) {
        if (cfg.probe_at && snap.chan_open) {
            char text[256];
            read_registration(&chan, &snap);
            if (at_query(&chan, "AT+CSQ", text, sizeof text) == 0) {
                snap.rssi = modem_parse_csq(text);
            }
            if (at_query(&chan, "AT+CPIN?", text, sizeof text) == 0) {
                snap.sim = modem_parse_cpin(text);
            }
            snapshot_state(&snap, &cfg, &chan);
        }
        print_once(&snap, cfg.json);
        mipc_chan_close(&chan);
        (void)self_test_icc();
        return 0;
    }

    {
        enum modem_state prev = snap.state;
        struct lg_redial_budget redial;
        unsigned long long marker_mtime = 0;
        memset(&redial, 0, sizeof redial);
        if (cfg.keep) {
            /* the chain's child is reaped by init; no zombies to wait on */
            (void)signal(SIGCHLD, SIG_IGN);
        }
        while (!stop_requested) {
            int slept = 0;
            int allow_mipc = 1;

            while (slept < cfg.interval_ms && !stop_requested) {
                int step = cfg.interval_ms - slept;
                if (step > 200) {
                    step = 200;
                }
                /* the chain removing the marker is the stand-down signal:
                 * notice it within one step, not one pass, so its dial never
                 * meets this daemon's port */
                if (cfg.keep && mipc_chan_is_open(&chan) && cfg.marker[0] != '\0' &&
                    access(cfg.marker, F_OK) != 0) {
                    mipc_chan_close(&chan);
                    snap.chan_open = 0;
                }
                (void)usleep((useconds_t)step * 1000);
                slept += step;
            }
            if (stop_requested) {
                break;
            }
            if (cfg.keep) {
                /* No MIPC while the boot chain owns the channel: the marker
                 * is lg6151m-modem-up saying "the route is in, the channel is
                 * yours". A re-run removes it and the keep loop stands down
                 * until the new dial finishes. */
                allow_mipc = cfg.marker[0] != '\0' && access(cfg.marker, F_OK) == 0;
                if (!allow_mipc && mipc_chan_is_open(&chan)) {
                    mipc_chan_close(&chan);
                    snap.chan_open = 0;
                    snap.reg_status = MODEM_REG_UNKNOWN;
                    snap.act = -1;
                    snap.rssi = -1;
                }
            }
            /* A completed bring-up touches the marker. That is the one
             * signal that says "the chain just dialled", and the keep loop
             * must not answer a SIM_RETURN history with a second dial: on
             * 2026-11-23 that raced the bring-up and deactivated the fresh
             * data call before it could carry traffic. The marker is touched
             * even on a failed dial, so a 15 s quiet window is safe there too;
             * after it, the ordinary no-bearer settle resumes. */
            if (cfg.keep && cfg.marker[0] != '\0') {
                struct stat st;
                if (stat(cfg.marker, &st) == 0) {
                    unsigned long long mt =
                        (unsigned long long)st.st_mtim.tv_sec * 1000ULL +
                        (unsigned long long)st.st_mtim.tv_nsec / 1000000ULL;
                    if (mt != marker_mtime) {
                        marker_mtime = mt;
                        redial.busy_until_ms = lg_mono_ms() + 8000ULL;
                        redial.reg_was_real = 0;
                        redial.reg_lost = 0;
                        redial.reg_since_ms = 0;
                        redial.no_bearer_since_ms = 0;
                        redial.sim_was_absent = 0;
                        redial.sim_ready_since_ms = 0;
                    }
                }
            }
            prev = snap.state;
            collect(&snap, &cfg, &chan, allow_mipc);
            if (cfg.keep && allow_mipc && snap.chan_open) {
                /* Registration is the fact bearer.registration judges; it is
                 * refreshed every pass because the SIM gives no event
                 * (ADR-0018 rule 5). */
                read_registration(&chan, &snap);
                char text[256];
                if (at_query(&chan, "AT+CSQ", text, sizeof text) == 0) {
                    snap.rssi = modem_parse_csq(text);
                }
                /* SIM absence is the one hard fact that can outrank a stale
                 * bearer: pulling the card leaves wwan0's old address in
                 * place, so data_if_up stays 1 while no data plane exists.
                 * CPIN answers positively ("+CME ERROR: 10"); a query that
                 * fails leaves the previous reading rather than inventing an
                 * absence. */
                if (at_query(&chan, "AT+CPIN?", text, sizeof text) == 0) {
                    snap.sim = modem_parse_cpin(text);
                }
            }
            bearer_counters_read(&cfg, &snap);
            if (cfg.keep && allow_mipc && snap.md1 == MODEM_MD1_READY) {
                int reg_now = (snap.reg_status == MODEM_REG_HOME ||
                               snap.reg_status == MODEM_REG_ROAMING);
                int sim_ready = snap.sim == MODEM_SIM_READY ? 1
                              : (snap.sim == MODEM_SIM_UNKNOWN ? -1 : 0);
                int bearer_up = snap.ccmni[0] != '\0' && ccmni_has_addr(snap.ccmni);
                enum lg_redial_trigger why = LG_RT_NONE;
                enum lg_redial_decision d;

                if (snap.chan_open && sim_ready == 1 && reg_now && bearer_up) {
                    char cur_v4[INET_ADDRSTRLEN];

                    if (ccmni_ipv4_addr(snap.ccmni, cur_v4, sizeof cur_v4) &&
                        modem_bearer_matches_ipv4(&chan, cur_v4) == 0) {
                        bearer_up = 0;
                        snap.data_if_up = 0;
                    }
                }
                if (!cfg.no_redial) {
                    d = lg_redial_want(&redial, lg_mono_ms(), reg_now, sim_ready, bearer_up,
                                       cfg.redial_max,
                                       (unsigned long long)cfg.redial_window_s * 1000ULL, 2000ULL,
                                       10000ULL, 30000ULL, &why);
                    if (d == LG_REDIAL_DIAL) {
                        spawn_redial(&cfg, &snap, &chan, why, redial.attempts);
                    }
                }
            }
            snapshot_state(&snap, &cfg, &chan);
            log_state(&cfg, &snap, prev);
            publish(&cfg, &snap);
        }
    }
    mipc_chan_close(&chan);
    printf("lg6151m-modemd: stopped\n");
    return 0;
}
