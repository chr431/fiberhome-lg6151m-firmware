/* lg6151m-modemd - modem document CLI and reattach commands. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "modemd_internal.h"

#include "lg_json.h"
#include "lg_util.h"
#include "modemdoc.h"
#include "modem_fsm.h"
#include "modemd_query.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int modemd_doc_open_chan(struct mipc_chan *chan)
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

    if (modemd_at_query(chan, "AT+ERAT?", text, sizeof text) != 0) {
        return -1;
    }
    return erat_readback(text, act, setting);
}

static int erat_set(struct mipc_chan *chan, int erat, int *readback)
{
    char cmd[32];
    char text[256];

    snprintf(cmd, sizeof cmd, "AT+ERAT=%d", erat);
    if (modemd_at_query(chan, cmd, text, sizeof text) != 0 || strstr(text, "OK") == NULL) {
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
        if (modemd_at_query(chan, "AT+EMMCHLCK=0", text, sizeof text) != 0 ||
            strstr(text, "OK") == NULL) {
            return -1;
        }
        return 0;
    }
    for (int i = 0; i < d->ncells; i++) {
        snprintf(cmd, sizeof cmd, "AT+EMMCHLCK=1,%d,0,%u,%u,0", d->cells[i].rat,
                 d->cells[i].arfcn, d->cells[i].pci);
        if (modemd_at_query(chan, cmd, text, sizeof text) != 0 || strstr(text, "OK") == NULL) {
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

    if (modemd_at_query(chan, "AT+EMMCHLCK?", text, sizeof text) != 0) {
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

int modemd_doc_cmd(int argc, char **argv)
{
    const char *sub = argc > 2 ? argv[2] : NULL;
    const char *path = argc > 3 ? argv[3] : NULL;
    int no_reattach = 0;
    struct modem_doc d;
    struct mipc_chan chan;
    char text[MODEM_DOC_MAX];
    size_t len = 0;
    int act = -1, setting = -1, endc = -1, locked = -1;
    int have_doc = 0;
    int fd, rc = 0;
    int ai;

    for (ai = 4; ai < argc; ai++) {
        if (strcmp(argv[ai], "--no-reattach") == 0) {
            no_reattach = 1;
        }
    }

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
    if (modemd_doc_open_chan(&chan) != 0) {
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
        if (reattach && !no_reattach) {
            /* Detached: a CFUN cycle costs the bearer ~30 s, and the control
             * plane's answer must not wait for the modem to re-attach. */
            pid_t pid = fork();
            if (pid < 0) {
                fprintf(stderr, "lg6151m-modemd: fork reattach failed: %s\n", strerror(errno));
            } else if (pid == 0) {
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

static int cfun_is_mode(const char *text, int want)
{
    const char *p = strstr(text, "+CFUN:");
    int v = -1;

    if (!p)
        return 0;
    p += 6;
    while (*p == ' ' || *p == '\t')
        p++;
    if (sscanf(p, "%d", &v) == 1 && v == want)
        return 1;
    return 0;
}

int modemd_reattach_cmd(void)
{
    struct mipc_chan chan;
    char text[256];
    int i;
    int attempt;
    int already_off = 0;
    int cfun_ok = 0;
    int reg_ok = 0;

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (modemd_doc_open_chan(&chan) != 0) {
        return 3;
    }
    text[0] = '\0';
    if (modemd_at_query(&chan, "AT+CFUN?", text, sizeof text) == 0 && cfun_is_mode(text, 0)) {
        already_off = 1;
    }
    if (!already_off) {
        if (modemd_at_query(&chan, "AT+CFUN=0", text, sizeof text) != 0) {
            fprintf(stderr, "lg6151m-modemd: reattach warn: AT+CFUN=0 failed\n");
        }
        for (i = 0; i < 12; i++) {
            usleep(500000);
            text[0] = '\0';
            if (modemd_at_query(&chan, "AT+CFUN?", text, sizeof text) == 0 && cfun_is_mode(text, 0))
                break;
        }
    }
    for (attempt = 1; attempt <= 3; attempt++) {
        text[0] = '\0';
        if (modemd_at_query(&chan, "AT+CFUN=1", text, sizeof text) != 0) {
            fprintf(stderr, "lg6151m-modemd: reattach warn: AT+CFUN=1 query failed (attempt %d/3)\n",
                    attempt);
        }
        for (i = 0; i < 10; i++) {
            usleep(500000);
            text[0] = '\0';
            if (modemd_at_query(&chan, "AT+CFUN?", text, sizeof text) == 0 && cfun_is_mode(text, 1)) {
                cfun_ok = 1;
                break;
            }
        }
        if (cfun_ok) {
            fprintf(stderr, "lg6151m-modemd: reattach CFUN=1 confirmed (attempt %d)\n", attempt);
            break;
        }
        fprintf(stderr, "lg6151m-modemd: reattach warn: CFUN? not 1 yet (attempt %d/3)\n", attempt);
    }
    if (!cfun_ok) {
        fprintf(stderr, "lg6151m-modemd: reattach failed: CFUN did not reach 1\n");
        mipc_chan_close(&chan);
        return 4;
    }
    for (i = 0; i < 30; i++) {
        int st;
        usleep(500000);
        text[0] = '\0';
        if (modemd_at_query(&chan, "AT+C5GREG?", text, sizeof text) == 0) {
            st = modem_parse_reg(text);
            if (st == 1 || st == 5) {
                reg_ok = 1;
                break;
            }
        }
        text[0] = '\0';
        if (modemd_at_query(&chan, "AT+CEREG?", text, sizeof text) == 0) {
            st = modem_parse_reg(text);
            if (st == 1 || st == 5) {
                reg_ok = 1;
                break;
            }
        }
    }
    fprintf(stderr, "lg6151m-modemd: reattach registration %s\n", reg_ok ? "confirmed" : "pending");
    mipc_chan_close(&chan);
    /* Prefer the redial helper (ubus down/up) so stale PDP addresses are cleared
     * cleanly before re-bringing the bearer; fall back to modem-up if absent. */
    execl("/usr/sbin/lg6151m-modem-redial", "lg6151m-modem-redial", (char *)NULL);
    execl("/usr/sbin/lg6151m-modem-up", "lg6151m-modem-up", (char *)NULL);
    return 127;
}
