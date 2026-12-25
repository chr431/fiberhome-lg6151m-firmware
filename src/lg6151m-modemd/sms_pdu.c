/* sms_pdu - SMS-SUBMIT encoding and SMS-DELIVER parsing in PDU mode.
 *
 * Original code, MIT. Pure functions, no I/O; sms_pdu.h owns the contract.
 * The octet layout is TS 23.040's; the alphabet is TS 23.038's default
 * alphabet with its extension table.
 */
#include "sms_pdu.h"

#include <stdio.h>
#include <string.h>

/* Septet to Unicode: the default alphabet. 0x1B is the escape to the
 * extension table; 0 is a code the table does not allocate. */
static const uint16_t gsm7_def[128] = {
    /* 0x00 */ '@', 0x00A3, '$', 0x00A5, 0x00E8, 0x00E9, 0x00F9, 0x00EC,
    /* 0x08 */ 0x00F2, 0x00C7, '\n', 0x00D8, 0x00F8, '\r', 0x00C5, 0x00E5,
    /* 0x10 */ 0x0394, '_', 0x03A6, 0x0393, 0x039B, 0x03A9, 0x03A0, 0x03A8,
    /* 0x18 */ 0x03A3, 0x0398, 0x039E, 0, 0x00C6, 0x00E6, 0x00DF, 0x00C9,
    /* 0x20 */ ' ', '!', '"', '#', 0x00A4, '%', '&', '\'',
    /* 0x28 */ '(', ')', '*', '+', ',', '-', '.', '/',
    /* 0x30 */ '0', '1', '2', '3', '4', '5', '6', '7',
    /* 0x38 */ '8', '9', ':', ';', '<', '=', '>', '?',
    /* 0x40 */ 0x00A1, 'A', 'B', 'C', 'D', 'E', 'F', 'G',
    /* 0x48 */ 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',
    /* 0x50 */ 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W',
    /* 0x58 */ 'X', 'Y', 'Z', 0x00C4, 0x00D6, 0x00D1, 0x00DC, 0x00A7,
    /* 0x60 */ 0x00BF, 'a', 'b', 'c', 'd', 'e', 'f', 'g',
    /* 0x68 */ 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o',
    /* 0x70 */ 'p', 'q', 'r', 's', 't', 'u', 'v', 'w',
    /* 0x78 */ 'x', 'y', 'z', 0x00E4, 0x00F6, 0x00F1, 0x00FC, 0x00E0
};

/* After the escape: the extension table. */
static const uint16_t gsm7_ext[128] = {
    ['\n'] = 0x000C, [0x14] = '^', [0x28] = '{', [0x29] = '}',
    [0x2F] = '\\', [0x3C] = '[', [0x3D] = '~', [0x3E] = ']',
    [0x40] = '|', [0x65] = 0x20AC
};

/* The longest text the builders accept, and the user-data octets of one
 * part with its header. */
#define SEPTET_MAX (SMS_MAX_PARTS * SMS_PDU_GSM7_SINGLE)
#define UNIT_MAX (SMS_MAX_PARTS * SMS_PDU_UCS2_SINGLE)
#define UD_MAX 140

static int find_in(const uint16_t *table, uint32_t cp)
{
    for (int i = 0; i < 128; i++) {
        if (table[i] != 0 && table[i] == cp) {
            return i;
        }
    }
    return -1;
}

/* Text to septets, and where each character starts, so a split never cuts
 * an escape pair. *plain says whether the alphabet carries every character
 * (the scan stops at the first it cannot: the text goes as UCS2 instead).
 * Returns the character count so far, or -1 on invalid UTF-8 or no room.
 * The count was once the verdict too - 1 meant "not in the alphabet" - and
 * a one-character text in it read as UCS2 (the box, 2026-11-30). */
static int text_to_septets(const char *text, uint8_t *sept, size_t *nsept,
                           size_t *starts, int *plain)
{
    const unsigned char *p = (const unsigned char *)text;
    size_t ns = 0;
    size_t nc = 0;

    *plain = 1;
    while (*p != '\0') {
        uint32_t cp = 0;
        int s;

        if (sms_utf8_next(&p, &cp) != 0 || ns + 2 > SEPTET_MAX) {
            return -1;
        }
        starts[nc++] = ns;
        s = find_in(gsm7_def, cp);
        if (s >= 0 && s != 0x1B) {
            sept[ns++] = (uint8_t)s;
            continue;
        }
        s = find_in(gsm7_ext, cp);
        if (s < 0) {
            *plain = 0;
            break;
        }
        sept[ns++] = 0x1B;
        sept[ns++] = (uint8_t)s;
    }
    starts[nc] = ns;
    *nsept = ns;
    return nc == 0 && *plain ? -1 : (int)nc;
}

/* Septets from..to into zeroed octets, least significant bit first, the
 * first at bit 0. */
static size_t septets_to_octets(const uint8_t *sept, size_t from, size_t to, uint8_t *out)
{
    size_t n = to - from;

    for (size_t i = 0; i < n; i++) {
        size_t bit = 7u * i;
        size_t shift = bit & 7u;
        uint8_t s = sept[from + i] & 0x7Fu;

        out[bit >> 3] |= (uint8_t)(s << shift);
        if (shift > 1u) {
            out[(bit >> 3) + 1] |= (uint8_t)(s >> (8u - shift));
        }
    }
    return (7u * n + 7u) / 8u;
}

/* A user-data header, then fill bits up to the next septet, then the
 * septets from..to (TS 23.040 9.2.3.16.1: the fill bits end on a septet
 * boundary, so 6 header octets take 7 septets). */
static size_t udh_then_septets(const uint8_t *udh, size_t udh_len, const uint8_t *sept,
                               size_t from, size_t to, uint8_t *out)
{
    size_t bit = udh_len * 8u;
    size_t n = to - from;

    memset(out, 0, UD_MAX);
    memcpy(out, udh, udh_len);
    while (bit % 7u != 0u) {
        bit++; /* the fill bits stay zero */
    }
    for (size_t i = 0; i < n; i++, bit += 7u) {
        size_t shift = bit & 7u;
        uint8_t s = sept[from + i] & 0x7Fu;

        out[bit >> 3] |= (uint8_t)(s << shift);
        if (shift > 1u) {
            out[(bit >> 3) + 1] |= (uint8_t)(s >> (8u - shift));
        }
    }
    return (bit + 7u) / 8u;
}

/* The septet at index k of a user data. */
static uint8_t user_septet(const uint8_t *ud, size_t k)
{
    size_t bit = 7u * k;
    size_t shift = bit & 7u;
    uint8_t s = (uint8_t)((ud[bit >> 3] >> shift) & 0x7Fu);

    if (shift > 1u) {
        s |= (uint8_t)((ud[(bit >> 3) + 1] << (8u - shift)) & 0x7Fu);
    }
    return s;
}

int sms_gsm7_pack(const char *text, uint8_t *out, size_t out_max, size_t *octets,
                  size_t *septets)
{
    static _Thread_local uint8_t sept[SEPTET_MAX];
    static _Thread_local size_t starts[SEPTET_MAX + 1];
    size_t nsep = 0;
    int plain = 0;
    int rc;

    if (text == NULL || out == NULL || octets == NULL || septets == NULL) {
        return -1;
    }
    rc = text_to_septets(text, sept, &nsep, starts, &plain);
    if (rc < 0) {
        return -1;
    }
    if (!plain) {
        return 1;
    }
    if ((7u * nsep + 7u) / 8u > out_max) {
        return -1;
    }
    memset(out, 0, out_max);
    *octets = septets_to_octets(sept, 0, nsep, out);
    *septets = nsep;
    return 0;
}

int sms_gsm7_unpack(const uint8_t *ud, size_t ud_octets, size_t septets,
                    size_t skip_septets, char *out, size_t out_sz)
{
    size_t pos = 0;
    size_t have;

    if (ud == NULL || out == NULL || out_sz == 0) {
        return -1;
    }
    out[0] = '\0';
    have = ud_octets * 8u / 7u;
    if (septets > have) {
        septets = have;
    }
    for (size_t k = skip_septets; k < septets; k++) {
        uint8_t s = user_septet(ud, k);
        uint16_t cp;

        if (s == 0x1Bu) {
            if (++k >= septets) {
                break;
            }
            cp = gsm7_ext[user_septet(ud, k)];
        } else {
            cp = gsm7_def[s];
        }
        if (cp == 0) {
            cp = '?';
        }
        if (sms_utf8_emit(cp, out, out_sz, &pos) != 0) {
            break;
        }
    }
    out[pos] = '\0';
    return (int)pos;
}

/* Destination address: the digit count, the type (91 international with a
 * '+', 81 otherwise), then the digits swapped two to an octet. */
static size_t put_addr(const char *dest, uint8_t *out)
{
    const char *d = (*dest == '+') ? dest + 1 : dest;
    size_t n = strlen(d);

    out[0] = (uint8_t)n;
    out[1] = (*dest == '+') ? 0x91 : 0x81;
    /* An odd digit leaves its high nibble to fill. */
    memset(out + 2, 0xF0, (n + 1u) / 2u);
    for (size_t i = 0; i < n; i++) {
        if ((i & 1u) == 0u) {
            out[2 + i / 2u] = (uint8_t)((uint8_t)(d[i] - '0') | (out[2 + i / 2u] & 0xF0u));
        } else {
            out[2 + i / 2u] = (uint8_t)((out[2 + i / 2u] & 0x0Fu) |
                                        ((uint8_t)(d[i] - '0') << 4));
        }
    }
    return 2 + (n + 1u) / 2u;
}

/* One SMS-SUBMIT: the subscription's default service centre, no validity
 * period (the service centre's own applies) and no status report asked -
 * this modem refuses both (measured 2026-11-30: +CMS ERROR: 513), so the
 * first octet is the bare submit, with UDHI for a concatenated part. ud is
 * the user data, a part's header included; udl counts septets for GSM
 * 7-bit, the header's included, and octets otherwise. */
static size_t put_submit(const char *dest, int ucs2, uint8_t total, const uint8_t *ud,
                         size_t ud_len, size_t udl, uint8_t *pdu)
{
    size_t n = 0;

    pdu[n++] = 0x00;
    pdu[n++] = total > 1 ? 0x41 : 0x01; /* submit, +UDHI */
    pdu[n++] = 0x00; /* MR */
    n += put_addr(dest, pdu + n);
    pdu[n++] = 0x00; /* PID */
    pdu[n++] = ucs2 ? 0x08 : 0x00; /* DCS */
    pdu[n++] = (uint8_t)udl;
    memcpy(pdu + n, ud, ud_len);
    return n + ud_len;
}

static int set_err(char *err, size_t err_sz, const char *msg)
{
    if (err != NULL && err_sz > 0) {
        snprintf(err, err_sz, "%s", msg);
    }
    return -1;
}

int sms_pdu_build_submit(const char *dest, const char *text, struct sms_pdu_part *parts,
                         int max_parts, enum sms_pdu_enc *enc, char *err, size_t err_sz)
{
    static _Thread_local uint8_t sept[SEPTET_MAX];
    static _Thread_local size_t starts[SEPTET_MAX + 1];
    static _Thread_local uint16_t units[UNIT_MAX];
    static _Thread_local size_t begin[SMS_MAX_PARTS];
    static _Thread_local size_t finish[SMS_MAX_PARTS];
    uint8_t ud[UD_MAX];
    size_t nsep = 0;
    size_t nu = 0;
    int ucs2 = 0;
    int nparts = 0;
    uint8_t total;
    uint8_t ref;
    int plain = 0;
    int rc;

    if (dest == NULL || text == NULL || parts == NULL || max_parts <= 0 || enc == NULL) {
        return set_err(err, err_sz, "destination and text are required");
    }
    memset(parts, 0, sizeof(*parts) * (size_t)max_parts);
    rc = text_to_septets(text, sept, &nsep, starts, &plain);
    if (rc < 0) {
        return set_err(err, err_sz, "message text is empty, not valid UTF-8, or too long");
    }
    if (!plain) {
        /* Outside the alphabet: UTF-16, a surrogate pair kept together. */
        const unsigned char *p = (const unsigned char *)text;

        ucs2 = 1;
        while (*p != '\0') {
            uint32_t cp = 0;

            if (sms_utf8_next(&p, &cp) != 0 || nu + 2 > UNIT_MAX) {
                return set_err(err, err_sz, "message text is not valid UTF-8 or too long");
            }
            if (cp > 0xFFFF) {
                uint32_t v = cp - 0x10000;

                units[nu++] = (uint16_t)(0xD800 + (v >> 10));
                units[nu++] = (uint16_t)(0xDC00 + (v & 0x3FF));
            } else {
                units[nu++] = (uint16_t)cp;
            }
        }
    }

    /* The part boundaries: whole characters, a surrogate pair never cut. */
    if (ucs2) {
        size_t cap = SMS_PDU_UCS2_PART;
        size_t pos = 0;

        while (pos < nu) {
            size_t at = pos;

            while (at < nu && at - pos < cap) {
                if (units[at] >= 0xD800 && units[at] <= 0xDBFF && at + 1 < nu &&
                    at - pos + 2 > cap) {
                    break;
                }
                at = (units[at] >= 0xD800 && units[at] <= 0xDBFF && at + 1 < nu) ? at + 2 : at + 1;
            }
            if (nparts == max_parts || nparts == SMS_MAX_PARTS) {
                return set_err(err, err_sz, "message text is too long");
            }
            begin[nparts] = pos;
            finish[nparts] = at;
            nparts++;
            pos = at;
        }
    } else {
        size_t cap = SMS_PDU_GSM7_SINGLE;
        size_t ci = 0;
        size_t nchars = (size_t)rc;

        /* One part takes 160 septets; with a header 153. Decide the count
         * first with the single-part room, then with the header's. */
        if (nsep > cap) {
            cap = SMS_PDU_GSM7_PART;
        }
        while (ci < nchars) {
            size_t first = starts[ci];

            while (ci < nchars && starts[ci + 1] - first <= cap) {
                ci++;
            }
            if (nparts == max_parts || nparts == SMS_MAX_PARTS) {
                return set_err(err, err_sz, "message text is too long");
            }
            begin[nparts] = first;
            finish[nparts] = starts[ci];
            nparts++;
        }
    }

    total = (uint8_t)nparts;
    /* Two long messages sent one after the other differ in length or first
     * character, which is what tells their parts apart on the receiver. */
    ref = (uint8_t)(nsep + nu + (unsigned char)text[0]);
    for (int k = 0; k < nparts; k++) {
        struct sms_pdu_part *q = &parts[k];
        /* Information element 0x00, concatenation, an 8-bit reference. */
        uint8_t udh[SMS_PDU_UDH_LEN] = { 0x05, 0x00, 0x03, ref, total, (uint8_t)(k + 1) };
        size_t udl;
        size_t udlen;

        if (ucs2) {
            udl = 2u * (finish[k] - begin[k]);
            udlen = 0;
            if (total > 1) {
                memcpy(ud, udh, SMS_PDU_UDH_LEN);
                udlen = SMS_PDU_UDH_LEN;
                udl += SMS_PDU_UDH_LEN;
            }
            for (size_t i = begin[k]; i < finish[k]; i++) {
                ud[udlen++] = (uint8_t)(units[i] >> 8);
                ud[udlen++] = (uint8_t)units[i];
            }
            q->len = put_submit(dest, 1, total, ud, udlen, udl, q->pdu);
        } else if (total > 1) {
            udl = (SMS_PDU_UDH_LEN * 8u + 6u) / 7u + (finish[k] - begin[k]);
            udlen = udh_then_septets(udh, SMS_PDU_UDH_LEN, sept, begin[k], finish[k], ud);
            q->len = put_submit(dest, 0, total, ud, udlen, udl, q->pdu);
        } else {
            memset(ud, 0, sizeof ud);
            udl = finish[k] - begin[k];
            udlen = septets_to_octets(sept, begin[k], finish[k], ud);
            q->len = put_submit(dest, 0, 1, ud, udlen, udl, q->pdu);
        }
        q->ref = ref;
        q->total = total;
        q->seq = (uint8_t)(k + 1);
    }
    *enc = ucs2 ? SMS_PDU_ENC_UCS2 : SMS_PDU_ENC_GSM7;
    return nparts;
}

int sms_pdu_tp_len(const uint8_t *pdu, size_t len)
{
    if (pdu == NULL || len == 0 || len > 255 || pdu[0] + 1u >= len) {
        return -1;
    }
    return (int)(len - 1u - pdu[0]);
}

const char *sms_pdu_status_name(int status)
{
    switch (status) {
    case 1:
        return "REC UNREAD";
    case 3:
        return "STO SENT";
    case 4:
        return "STO UNSENT";
    default:
        return "REC READ";
    }
}

/* An address field: the length octet, the type, then the digits swapped. */
static int get_addr(const uint8_t *p, size_t avail, char *out, size_t out_sz, size_t *used)
{
    size_t n = p[0];
    size_t octets;
    size_t pos = 0;

    if (avail < 2) {
        return -1;
    }
    if ((p[1] & 0x70u) == 0x50u) {
        /* Alphanumeric: n counts septets, packed from the next octet. */
        int k;

        octets = (n * 7u + 7u) / 8u;
        if (avail < 2 + octets) {
            return -1;
        }
        k = sms_gsm7_unpack(p + 2, octets, n, 0, out, out_sz);
        if (k < 0) {
            return -1;
        }
        *used = 2 + octets;
        return 0;
    }
    octets = (n + 1u) / 2u;
    if (avail < 2 + octets) {
        return -1;
    }
    if (n != 0 && (p[1] & 0x70u) == 0x10u && out_sz > 1) {
        out[pos++] = '+';
    }
    for (size_t i = 0; i < n && i < 20; i++) {
        uint8_t d = (uint8_t)(((i & 1u) == 0u) ? (p[2 + i / 2u] & 0x0Fu) : (p[2 + i / 2u] >> 4));

        if (d > 9 || pos + 2 >= out_sz) {
            break;
        }
        out[pos++] = (char)('0' + d);
    }
    out[pos] = '\0';
    *used = 2 + octets;
    return 0;
}

static int bcd(uint8_t b)
{
    return (b & 0x0Fu) * 10 + (b >> 4);
}

int sms_pdu_parse_deliver(const uint8_t *pdu, size_t len, int idx, int status,
                          struct sms_raw_part *out)
{
    const uint8_t *q;
    const uint8_t *ud;
    const uint8_t *end;
    uint8_t fo;
    size_t used = 0;
    size_t ud_len;
    size_t udl;
    size_t udh_len = 0;
    int mti;
    int dcs;
    int alphabet; /* 0: GSM 7-bit, 1: 8-bit, 2: UCS2 */

    if (pdu == NULL || out == NULL || len < 9 || pdu[0] + 1u >= len) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->idx = idx;
    q = pdu + 1u + pdu[0];
    end = pdu + len;
    fo = *q++;
    mti = fo & 0x03u;
    if (mti != 0 && mti != 1) {
        return 1;
    }
    /* An SMS-DELIVER carries the sender; a stored SMS-SUBMIT the
     * destination, which is not a sender. */
    if (get_addr(q, (size_t)(end - q), out->from, sizeof(out->from), &used) != 0) {
        return -1;
    }
    q += used;
    if (mti == 1) {
        out->from[0] = '\0';
    }
    if (end - q < 2) {
        return -1;
    }
    q += 1; /* PID */
    dcs = *q++;
    if (mti == 0) {
        int sign;
        int quarters;
        int yy;

        if (end - q < 7) {
            return -1;
        }
        /* The zone is semi-octet inverted like the rest of the stamp: its
         * tens are the low nibble, bit 3 of the octet is the sign (0x23 is
         * +32 quarters, the eight hours of UTC+8). The text is shaped as
         * this modem prints it in text mode, "2026/11/29 18:49:25+32". */
        sign = (q[6] & 0x08u) ? '-' : '+';
        quarters = (int)((q[6] & 0x07u) * 10u + (q[6] >> 4));
        yy = bcd(q[0]);
        snprintf(out->time, sizeof(out->time), "%04d/%02d/%02d %02d:%02d:%02d%c%02d",
                 yy >= 80 ? 1900 + yy : 2000 + yy, bcd(q[1]), bcd(q[2]), bcd(q[3]), bcd(q[4]),
                 bcd(q[5]), sign, quarters);
        q += 7;
    } else {
        size_t vpf = (fo >> 3) & 0x03u;
        size_t vp = (vpf == 2u) ? 1u : ((vpf == 1u || vpf == 3u) ? 7u : 0u);

        if ((size_t)(end - q) < vp + 1u) {
            return -1;
        }
        q += vp;
    }
    if (end - q < 1) {
        return -1;
    }
    udl = *q++;
    ud = q;
    ud_len = (size_t)(end - ud);
    out->has_dcs = 1;
    out->dcs = dcs;
    alphabet = ((dcs & 0x0Cu) == 0x08u) ? 2 : (((dcs & 0x0Cu) == 0x04u) ? 1 : 0);

    if (fo & 0x40u) {
        const uint8_t *ie;

        if (ud_len < 1 || ud[0] + 1u > ud_len) {
            return -1;
        }
        udh_len = 1u + ud[0];
        ie = ud + 1;
        while (ie + 2 <= ud + udh_len) {
            size_t ielen = ie[1];

            if (ie + 2 + ielen > ud + udh_len) {
                break;
            }
            if ((ie[0] == 0x00 && ielen == 3) || (ie[0] == 0x08 && ielen == 4)) {
                /* The reference is one octet or two; total and sequence
                 * follow it. */
                size_t at = (ie[0] == 0x00) ? 3u : 4u;

                out->has_udh = 1;
                out->udh_ref = (ie[0] == 0x00) ? ie[2] : (uint16_t)((ie[2] << 8) | ie[3]);
                out->udh_total = ie[at];
                out->udh_seq = ie[at + 1u];
                if (out->udh_total < 2 || out->udh_total > SMS_MAX_PARTS ||
                    out->udh_seq < 1 || out->udh_seq > out->udh_total) {
                    out->has_udh = 0;
                }
            }
            ie += 2 + ielen;
        }
        /* The header is left in place: a 7-bit part's septets are counted
         * from the start of the user data, the header's among them. */
    }

    if (alphabet == 0) {
        size_t skip = udh_len != 0u ? (udh_len * 8u + 6u) / 7u : 0u;

        if (udl > ud_len * 8u / 7u) {
            return -1;
        }
        if (sms_gsm7_unpack(ud, ud_len, udl, skip, out->body, sizeof(out->body)) < 0) {
            return -1;
        }
    } else {
        static const char hex[] = "0123456789ABCDEF";
        size_t n;
        size_t pos = 0;

        /* Per 3GPP TS 23.040, for 8-bit/UCS2 data TP-UDL counts total octets
         * including any User Data Header (udh_len). */
        if (udl < udh_len || udl > ud_len) {
            return -1;
        }
        n = udl - udh_len;
        if (n * 2 + 1 > sizeof(out->body)) {
            return -1;
        }
        for (size_t i = 0; i < n; i++) {
            uint8_t b = ud[udh_len + i];

            out->body[pos++] = hex[b >> 4];
            out->body[pos++] = hex[b & 0x0Fu];
        }
        out->body[pos] = '\0';
    }
    snprintf(out->status, sizeof(out->status), "%s", sms_pdu_status_name(status));
    return 0;
}
