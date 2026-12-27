/* lg6151m-modemd read-only MIPC query decoders. Original code, MIT. */
#include "modemd_query.h"

#include "mipc.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG_CELL_COUNT 0x010a
#define TAG_CELL_ARRAY 0x810b
#define TAG_CELL_ARRAY_ALT 0x010b
#define TAG_BAND_INFO 0x0109

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

unsigned modem_infer_band_from_arfcn(uint32_t arfcn, int *is_lte_out)
{
    if (is_lte_out != NULL) {
        *is_lte_out = 0;
    }
    if (arfcn == 0) {
        return 0;
    }
    if (arfcn >= 100000u) {
        /* 3GPP TS 38.104 NR-ARFCN DL ranges (common bands ordered so
         * narrower/primary bands win over overlapping ranges). */
        if (arfcn >= 123400u && arfcn <= 130400u) return 71;
        if (arfcn >= 151600u && arfcn <= 160600u) return 28;
        if (arfcn >= 158200u && arfcn <= 164200u) return 20;
        if (arfcn >= 173800u && arfcn <= 178800u) return 5;
        if (arfcn >= 185000u && arfcn <= 192000u) return 8;
        if (arfcn >= 361000u && arfcn <= 376000u) return 3;
        if (arfcn >= 386000u && arfcn <= 398000u) return 2;
        if (arfcn >= 422000u && arfcn <= 434000u) return 1;
        if (arfcn >= 422000u && arfcn <= 440000u) return 66;
        if (arfcn >= 460000u && arfcn <= 480000u) return 40;
        if (arfcn >= 499200u && arfcn <= 537999u) return 41;
        if (arfcn >= 514000u && arfcn <= 524000u) return 38;
        if (arfcn >= 524000u && arfcn <= 538000u) return 7;
        if (arfcn >= 620000u && arfcn <= 653333u) return 78;
        if (arfcn >= 620000u && arfcn <= 680000u) return 77;
        if (arfcn >= 693334u && arfcn <= 733333u) return 79;
        return 0;
    }
    /* 3GPP TS 36.101 LTE EARFCN DL ranges. */
    if (is_lte_out != NULL) {
        *is_lte_out = 1;
    }
    if (arfcn <= 599u) return 1;
    if (arfcn >= 1200u && arfcn <= 1949u) return 3;
    if (arfcn >= 2400u && arfcn <= 2649u) return 5;
    if (arfcn >= 2750u && arfcn <= 3449u) return 7;
    if (arfcn >= 3450u && arfcn <= 3799u) return 8;
    if (arfcn >= 6150u && arfcn <= 6449u) return 20;
    if (arfcn >= 9210u && arfcn <= 9659u) return 28;
    if (arfcn >= 36200u && arfcn <= 36349u) return 34;
    if (arfcn >= 37750u && arfcn <= 38249u) return 38;
    if (arfcn >= 38250u && arfcn <= 38649u) return 39;
    if (arfcn >= 38650u && arfcn <= 39649u) return 40;
    if (arfcn >= 39650u && arfcn <= 41589u) return 41;
    if (is_lte_out != NULL) {
        *is_lte_out = 0;
    }
    return 0;
}

void modem_format_cell_band(const struct modem_cell *c, char *buf, size_t sz)
{
    if (buf == NULL || sz == 0) {
        return;
    }
    if (c == NULL || c->band == 0) {
        (void)snprintf(buf, sz, "-");
        return;
    }
    (void)snprintf(buf, sz, "%c%u", c->is_lte ? 'B' : 'N', c->band);
}

int modem_cells_decode(const uint8_t *payload, size_t len, struct modem_cell *out, int maxout)
{
    const uint8_t *arr = NULL;
    size_t arr_len = 0;
    size_t off = 0;
    uint32_t count = 0;
    uint32_t serving_band = 0;
    uint32_t serving_arfcn = 0;
    uint16_t tag;
    const uint8_t *val;
    size_t vlen;
    int k = 0;
    int rc;

    if (payload == NULL || out == NULL || maxout <= 0) {
        return -1;
    }
    while ((rc = mipc_tlv_iter(payload, len, &off, &tag, &val, &vlen)) == 1) {
        if (tag == TAG_CELL_COUNT && vlen == 4) {
            count = rd32(val);
        } else if (tag == TAG_CELL_ARRAY || tag == TAG_CELL_ARRAY_ALT) {
            arr = val;
            arr_len = vlen;
        }
    }
    if (arr == NULL) {
        return -1;
    }
    if (count == 0 || count > 32) {
        count = (uint32_t)(arr_len / MODEM_CELL_REC);
    }
    for (uint32_t i = 0; i < count && k < maxout; i++) {
        const uint8_t *r = arr + (size_t)i * MODEM_CELL_REC;
        struct modem_cell *c;

        if ((size_t)(r - payload) + MODEM_CELL_REC > len) {
            break;
        }
        c = &out[k++];
        memset(c, 0, sizeof *c);
        c->serving = r[0] == 1;
        memcpy(c->plmn, r + 1, 7);
        c->plmn[7] = 0;
        c->cid = rd32(r + 8);
        c->ta = rd32(r + 0x0c);
        c->pci = rd32(r + 0x10);
        c->arfcn = rd32(r + 0x14);
        c->tac = rd32(r + 0x18);
        c->rsrp = (int)rd32(r + 0x1c) - 156;
        /* 3GPP TS 38.133 / live AT+CESQ verified: 0x20 is SS-RSRQ (-43 dB base), 0x24 is SS-SINR (-23 dB base). */
        c->rsrq = (int)(rd32(r + 0x20) / 2) - 43;
        c->sinr = (int)(rd32(r + 0x24) / 2) - 23;
        c->band = rd32(r + 0x38);
        if (c->serving && c->band > 0 && serving_band == 0) {
            serving_band = c->band;
            serving_arfcn = c->arfcn;
        }
    }
    for (int i = 0; i < k; i++) {
        struct modem_cell *c = &out[i];
        if (c->band == 0 && c->arfcn > 0) {
            if (serving_band > 0 && c->arfcn == serving_arfcn) {
                c->band = serving_band;
                c->is_lte = (c->arfcn < 100000u && c->band < 65u);
            } else {
                int is_lte = 0;
                c->band = modem_infer_band_from_arfcn(c->arfcn, &is_lte);
                c->is_lte = is_lte;
            }
        } else if (c->band > 0) {
            c->is_lte = (c->arfcn > 0 && c->arfcn < 100000u && c->band < 65u);
        }
    }
    return k;
}

int modem_band_decode(const uint8_t *payload, size_t len, struct modem_band *out)
{
    const uint8_t *v;
    size_t vlen;

    if (payload == NULL || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof *out);
    if (mipc_tlv_get(payload, len, TAG_BAND_INFO, &v, &vlen) != 0 || vlen < 0x18) {
        return -1;
    }
    out->valid = 1;
    out->cqi = v[5];
    out->band = (unsigned)(v[8] | (v[9] << 8));
    out->arfcn = rd32(v + 0x0c);
    /* The bandwidth is ASCII inside the value ("100M"); copy the first match. */
    for (size_t i = 0; i + 1 < vlen && i < 40; i++) {
        size_t j = i;
        while (j < vlen && v[j] >= '0' && v[j] <= '9' && j - i < 3) {
            j++;
        }
        if (j > i && j < vlen && v[j] == 'M') {
            size_t n = j - i;
            if (n > sizeof out->bw - 2) {
                n = sizeof out->bw - 2;
            }
            memcpy(out->bw, v + i, n);
            out->bw[n] = 'M';
            out->bw[n + 1] = 0;
            break;
        }
        i = j;
    }
    return 0;
}

void modem_band_query(uint8_t out[8], unsigned rat)
{
    out[0] = 0x00;
    out[1] = 0x01;
    out[2] = 0x01;
    out[3] = 0x00;
    out[4] = (uint8_t)(rat == 2 ? 2 : 1);
    out[5] = 0x00;
    out[6] = 0x00;
    out[7] = 0x00;
}

/* The stat of one registration report: the number after the first comma
 * ("<n>,<stat>"), or the first number when the answer carries the stat alone
 * (an unsolicited "+CREG: 2"). -1 when the report is absent or has no stat. */
static int parse_reg_stat(const char *text, const char *report)
{
    const char *p;
    const char *comma;
    const char *q;

    p = strstr(text, report);
    if (p == NULL) {
        return -1;
    }
    p += strlen(report);
    while (*p == ' ') {
        p++;
    }
    comma = strchr(p, ',');
    q = comma != NULL ? comma + 1 : p;
    if (*q >= '0' && *q <= '9') {
        return *q - '0';
    }
    return -1;
}

int modem_parse_reg(const char *text)
{
    static const char *const reports[MODEM_REG_RATS] = { "+C5GREG:", "+CEREG:", "+CREG:" };
    int i;
    int stat;

    if (text == NULL) {
        return -1;
    }
    for (i = 0; i < MODEM_REG_RATS; i++) {
        stat = parse_reg_stat(text, reports[i]);
        if (stat >= 0) {
            return stat;
        }
    }
    return -1;
}

int modem_reg_from_rats(const int *stats, int n)
{
    int searching = 0;
    int denied = 0;
    int answered = 0;
    int i;

    for (i = 0; stats != NULL && i < n; i++) {
        if (stats[i] == MODEM_REG_HOME || stats[i] == MODEM_REG_ROAMING) {
            return stats[i];
        }
        if (stats[i] == MODEM_REG_NONE) {
            answered = 1;
        } else if (stats[i] == MODEM_REG_SEARCHING) {
            answered = 1;
            searching = 1;
        } else if (stats[i] == MODEM_REG_DENIED) {
            answered = 1;
            denied = 1;
        }
    }
    if (searching) {
        return MODEM_REG_SEARCHING;
    }
    if (denied) {
        return MODEM_REG_DENIED;
    }
    return answered ? MODEM_REG_NONE : MODEM_REG_UNKNOWN;
}

int modem_parse_creg(const char *text)
{
    if (text == NULL) {
        return -1;
    }
    return parse_reg_stat(text, "+CREG:");
}

int modem_parse_csq(const char *text)
{
    const char *p;

    if (text == NULL) {
        return -1;
    }
    p = strstr(text, "+CSQ:");
    if (p == NULL) {
        return -1;
    }
    p += 5;
    while (*p == ' ') {
        p++;
    }
    if (*p < '0' || *p > '9') {
        return -1;
    }
    {
        char *end = NULL;
        long v;

        errno = 0;
        v = strtol(p, &end, 10);
        if (errno != 0 || end == p || v < 0 || v > INT_MAX) {
            return -1;
        }
        return (int)v;
    }
}

const char *modem_sim_name(int sim)
{
    switch (sim) {
    case MODEM_SIM_READY: return "ready";
    case MODEM_SIM_ABSENT: return "absent";
    case MODEM_SIM_LOCKED: return "locked";
    case MODEM_SIM_BUSY: return "busy";
    case MODEM_SIM_UNKNOWN:
    default: return "unknown";
    }
}

int modem_parse_cpin(const char *text)
{
    const char *p;

    if (text == NULL) {
        return MODEM_SIM_UNKNOWN;
    }
    /* The measured card-out answer on this modem: "+CME ERROR: 10" (SIM not
     * inserted). Some firmware words it instead. Both are positive absence. */
    if (strstr(text, "+CME ERROR: 10") != NULL ||
        strstr(text, "SIM not inserted") != NULL ||
        strstr(text, "NOT INSERTED") != NULL) {
        return MODEM_SIM_ABSENT;
    }
    /* 3GPP TS 27.007: "+CME ERROR: 14" means SIM busy (commonly seen while
     * in CFUN=0 flight mode or right after an MD reset). */
    if (strstr(text, "+CME ERROR: 14") != NULL ||
        strstr(text, "SIM busy") != NULL ||
        strstr(text, "SIM BUSY") != NULL) {
        return MODEM_SIM_BUSY;
    }
    p = strstr(text, "+CPIN:");
    if (p == NULL) {
        return MODEM_SIM_UNKNOWN;
    }
    p += 6;
    while (*p == ' ') {
        p++;
    }
    if (strncmp(p, "READY", 5) == 0) {
        return MODEM_SIM_READY;
    }
    /* A card held behind a PIN/PUK is present but cannot carry a data plane
     * until it is unlocked. That is a lock, not an absence; the panel reds on
     * both, but the fact keeps the difference. */
    if (strncmp(p, "SIM PIN", 7) == 0 || strncmp(p, "SIM PUK", 7) == 0 ||
        strncmp(p, "PH-SIM PIN", 10) == 0 || strncmp(p, "PH-SIM PUK", 10) == 0 ||
        strncmp(p, "PH-NET PIN", 10) == 0 || strncmp(p, "PH-NET PUK", 10) == 0 ||
        strncmp(p, "PH-FSIM PIN", 11) == 0 || strncmp(p, "PH-FSIM PUK", 11) == 0) {
        return MODEM_SIM_LOCKED;
    }
    /* "+CPIN: NOT READY" is the modem still initialising, not a verdict. */
    return MODEM_SIM_UNKNOWN;
}

/* /proc/net/route: a header line, then one row per route with tab-separated
 * fields (Iface, Destination, Gateway, Flags, RefCnt, Use, Metric, Mask, ...).
 * The default route's Destination and Mask are both the literal 00000000.
 * Compared by field, never by substring: an iface named "wwan0" must not
 * match "wwan01".
 *
 * "The default path" is what the kernel would pick, not what exists. A
 * default route is the path only when no other interface carries one with a
 * lower metric: under ethernet_preferred the arbiter keeps the bearer's
 * default at a standby metric beside the wire's, and judging "a default
 * exists on wwan0" made the plane watch a path nobody used. The 24 h soak on
 * alpha.38 filed 19 false downs that way - an idle standby only listens, so
 * its tx counter never moved - and each one turned `overall` red
 * (docs/investigations/soak24-alpha38.md). An equal metric is a real share of
 * the path (the kernel balances between them), so it counts. */
int modem_default_route_is(const char *text, const char *ifname)
{
    const char *p = text;
    size_t want;
    int first = 1;
    long mine = -1;
    long other = -1;

    if (text == NULL || ifname == NULL || ifname[0] == '\0') {
        return 0;
    }
    want = strlen(ifname);
    while (*p != '\0') {
        const char *eol = strchr(p, '\n');
        size_t len = eol != NULL ? (size_t)(eol - p) : strlen(p);

        if (!first && len > 0) {
            /* Fields: Iface(0) Destination(1) Gateway(2) Flags(3) RefCnt(4)
             * Use(5) Metric(6) Mask(7), tab-separated. */
            const char *fld[8];
            size_t flen[8];
            int nf = 0;
            const char *q = p;

            while (nf < 8 && q < p + len) {
                const char *t = memchr(q, '\t', (size_t)(p + len - q));

                fld[nf] = q;
                flen[nf] = t != NULL ? (size_t)(t - q) : (size_t)(p + len - q);
                nf++;
                if (t == NULL) {
                    break;
                }
                q = t + 1;
            }
            if (nf == 8 && flen[1] == 8 && flen[7] == 8 &&
                memcmp(fld[1], "00000000", 8) == 0 && memcmp(fld[7], "00000000", 8) == 0) {
                char mbuf[24];
                long m = 0;

                if (flen[6] > 0 && flen[6] < sizeof(mbuf)) {
                    memcpy(mbuf, fld[6], flen[6]);
                    mbuf[flen[6]] = '\0';
                    char *end = NULL;
                    errno = 0;
                    m = strtol(mbuf, &end, 10);
                    if (errno != 0 || end == mbuf || *end != '\0' || m < 0) {
                        m = 0;
                    }
                }
                if (flen[0] == want && memcmp(fld[0], ifname, want) == 0) {
                    if (mine < 0 || m < mine) {
                        mine = m;
                    }
                } else if (other < 0 || m < other) {
                    other = m;
                }
            }
        }
        first = 0;
        if (eol == NULL) {
            break;
        }
        p = eol + 1;
    }
    if (mine < 0) {
        return 0; /* no default route on this interface */
    }
    return other < 0 || mine <= other;
}

static int cgpaddr_delim(char c)
{
    return c == '\0' || c == '"' || c == ',' || c == ' ' || c == '\t' ||
           c == '\r' || c == '\n';
}

int modem_cgpaddr_has_ip(const char *text, const char *ip)
{
    size_t iplen;
    const char *p;

    if (text == NULL || ip == NULL || ip[0] == '\0') {
        return 0;
    }
    iplen = strlen(ip);
    p = text;
    while ((p = strstr(p, ip)) != NULL) {
        int left_ok = (p == text) || cgpaddr_delim(p[-1]);
        int right_ok = cgpaddr_delim(p[iplen]);

        if (left_ok && right_ok) {
            return 1;
        }
        p += 1;
    }
    return 0;
}

