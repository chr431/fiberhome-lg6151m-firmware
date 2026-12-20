/* sms - pure SMS codec, AT response parser, and multipart reassembler.
 * Original code, MIT.
 */
#define _POSIX_C_SOURCE 200809L

#include "sms.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    return -1;
}

static int parse_hex_u8(const char *p, uint8_t *out)
{
    int hi = hex_val(p[0]);
    int lo = hex_val(p[1]);
    if (hi < 0 || lo < 0) {
        return -1;
    }
    *out = (uint8_t)((hi << 4) | lo);
    return 0;
}

static int parse_hex_u16(const char *p, uint16_t *out)
{
    uint8_t b0, b1;
    if (parse_hex_u8(p, &b0) != 0 || parse_hex_u8(p + 2, &b1) != 0) {
        return -1;
    }
    *out = (uint16_t)(((uint16_t)b0 << 8) | b1);
    return 0;
}

int sms_validate_number(const char *num)
{
    size_t i = 0;
    size_t digits = 0;

    if (num == NULL || num[0] == '\0') {
        return -1;
    }
    if (num[0] == '+') {
        i = 1;
    }
    for (; num[i] != '\0'; i++) {
        if (num[i] < '0' || num[i] > '9') {
            return -1;
        }
        digits++;
    }
    if (digits < 3 || digits > 20) {
        return -1;
    }
    return 0;
}

void sms_mask_number(const char *num, char *out, size_t out_sz)
{
    size_t n;

    if (out == NULL || out_sz == 0) {
        return;
    }
    if (num == NULL) {
        snprintf(out, out_sz, "***");
        return;
    }
    n = strlen(num);
    if (n <= 4) {
        snprintf(out, out_sz, "***");
        return;
    }
    snprintf(out, out_sz, "***%s", num + (n - 4));
}

/* Decode one UTF-8 codepoint starting at *p. Returns 0 ok, -1 invalid UTF-8.
 * Shared with sms_pdu.c, which walks the same text. */
int sms_utf8_next(const unsigned char **p, uint32_t *cp)
{
    const unsigned char *s = *p;
    unsigned char c0 = s[0];

    if (c0 < 0x80) {
        *cp = c0;
        *p = s + 1;
        return 0;
    }
    if ((c0 & 0xE0) == 0xC0) {
        unsigned char c1 = s[1];
        uint32_t v;
        if ((c1 & 0xC0) != 0x80) {
            return -1;
        }
        v = ((uint32_t)(c0 & 0x1F) << 6) | (uint32_t)(c1 & 0x3F);
        if (v < 0x80) {
            return -1;
        }
        *cp = v;
        *p = s + 2;
        return 0;
    }
    if ((c0 & 0xF0) == 0xE0) {
        unsigned char c1 = s[1];
        unsigned char c2;
        uint32_t v;
        if ((c1 & 0xC0) != 0x80) {
            return -1;
        }
        c2 = s[2];
        if ((c2 & 0xC0) != 0x80) {
            return -1;
        }
        v = ((uint32_t)(c0 & 0x0F) << 12) | ((uint32_t)(c1 & 0x3F) << 6) | (uint32_t)(c2 & 0x3F);
        if (v < 0x800 || (v >= 0xD800 && v <= 0xDFFF)) {
            return -1;
        }
        *cp = v;
        *p = s + 3;
        return 0;
    }
    if ((c0 & 0xF8) == 0xF0) {
        unsigned char c1 = s[1];
        unsigned char c2;
        unsigned char c3;
        uint32_t v;
        if ((c1 & 0xC0) != 0x80) {
            return -1;
        }
        c2 = s[2];
        if ((c2 & 0xC0) != 0x80) {
            return -1;
        }
        c3 = s[3];
        if ((c3 & 0xC0) != 0x80) {
            return -1;
        }
        v = ((uint32_t)(c0 & 0x07) << 18) | ((uint32_t)(c1 & 0x3F) << 12) |
            ((uint32_t)(c2 & 0x3F) << 6) | (uint32_t)(c3 & 0x3F);
        if (v < 0x10000 || v > 0x10FFFF) {
            return -1;
        }
        *cp = v;
        *p = s + 4;
        return 0;
    }
    return -1;
}

int sms_utf8_emit(uint32_t cp, char *out, size_t out_sz, size_t *pos)
{
    if (cp < 0x80) {
        if (*pos + 1 >= out_sz) {
            return -1;
        }
        out[(*pos)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*pos + 2 >= out_sz) {
            return -1;
        }
        out[(*pos)++] = (char)(0xC0 | (cp >> 6));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        if (*pos + 3 >= out_sz) {
            return -1;
        }
        out[(*pos)++] = (char)(0xE0 | (cp >> 12));
        out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        if (*pos + 4 >= out_sz) {
            return -1;
        }
        out[(*pos)++] = (char)(0xF0 | (cp >> 18));
        out[(*pos)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        return -1;
    }
    return 0;
}

int sms_encode_send(const char *text, enum sms_enc *enc, char *encoded, size_t enc_sz,
                    char *err, size_t err_sz)
{
    int need_ucs2 = 0;
    size_t len;
    const unsigned char *p;

    if (text == NULL || text[0] == '\0') {
        if (err != NULL && err_sz > 0) {
            snprintf(err, err_sz, "message text is empty");
        }
        return -1;
    }
    if (enc == NULL || encoded == NULL || enc_sz == 0) {
        return -1;
    }
    len = strlen(text);
    /* Scan 1: validate UTF-8 and decide GSM7 vs UCS2.
     * Quotes and newlines/tabs cannot be passed literally in AT+EMGS="..." so
     * they take the UCS2 hex path, which carries any Unicode safely. */
    p = (const unsigned char *)text;
    while (*p != '\0') {
        uint32_t cp = 0;
        if (sms_utf8_next(&p, &cp) != 0) {
            if (err != NULL && err_sz > 0) {
                snprintf(err, err_sz, "message text is not valid UTF-8");
            }
            return -1;
        }
        if (cp < 0x20 && cp != '\n' && cp != '\r' && cp != '\t') {
            if (err != NULL && err_sz > 0) {
                snprintf(err, err_sz, "message text contains control characters");
            }
            return -1;
        }
        if (cp < 0x20 || cp >= 0x7F || cp == '"') {
            need_ucs2 = 1;
        }
    }

    if (!need_ucs2) {
        if (len > SMS_MAX_SEND_GSM7) {
            if (err != NULL && err_sz > 0) {
                snprintf(err, err_sz, "ASCII message exceeds %d characters", SMS_MAX_SEND_GSM7);
            }
            return -1;
        }
        if (len + 1 > enc_sz) {
            if (err != NULL && err_sz > 0) {
                snprintf(err, err_sz, "encoded buffer too small");
            }
            return -1;
        }
        memcpy(encoded, text, len + 1);
        *enc = SMS_ENC_GSM7;
        return 0;
    }

    /* UCS2 / UTF-16BE uppercase hex */
    {
        static const char hex[] = "0123456789ABCDEF";
        size_t units = 0;
        size_t out_pos = 0;

        p = (const unsigned char *)text;
        while (*p != '\0') {
            uint32_t cp = 0;
            uint16_t u[2];
            int nu = 0;

            (void)sms_utf8_next(&p, &cp);
            if (cp <= 0xFFFF) {
                u[0] = (uint16_t)cp;
                nu = 1;
            } else {
                uint32_t v = cp - 0x10000;
                u[0] = (uint16_t)(0xD800 + (v >> 10));
                u[1] = (uint16_t)(0xDC00 + (v & 0x3FF));
                nu = 2;
            }
            if (units + (size_t)nu > SMS_MAX_SEND_UCS2_UNITS) {
                if (err != NULL && err_sz > 0) {
                    snprintf(err, err_sz, "Unicode message exceeds %d UCS2 units",
                             SMS_MAX_SEND_UCS2_UNITS);
                }
                return -1;
            }
            if (out_pos + (size_t)nu * 4 + 1 > enc_sz) {
                if (err != NULL && err_sz > 0) {
                    snprintf(err, err_sz, "encoded buffer too small");
                }
                return -1;
            }
            for (int k = 0; k < nu; k++) {
                uint16_t w = u[k];
                encoded[out_pos++] = hex[(w >> 12) & 0xF];
                encoded[out_pos++] = hex[(w >> 8) & 0xF];
                encoded[out_pos++] = hex[(w >> 4) & 0xF];
                encoded[out_pos++] = hex[w & 0xF];
            }
            units += (size_t)nu;
        }
        encoded[out_pos] = '\0';
        *enc = SMS_ENC_UCS2;
        return 0;
    }
}

int sms_decode_ucs2_hex(const char *hex, size_t hex_len, char *out, size_t out_sz)
{
    size_t pos = 0;
    size_t i = 0;

    if (hex == NULL || out == NULL || out_sz == 0 || (hex_len % 4) != 0) {
        return -1;
    }
    while (i < hex_len) {
        uint16_t w = 0;
        uint32_t cp;

        if (parse_hex_u16(hex + i, &w) != 0) {
            return -1;
        }
        i += 4;
        if (w >= 0xD800 && w <= 0xDBFF && i + 4 <= hex_len) {
            uint16_t lo = 0;
            if (parse_hex_u16(hex + i, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + (((uint32_t)(w - 0xD800) << 10) | (uint32_t)(lo - 0xDC00));
                i += 4;
            } else {
                cp = 0xFFFD;
            }
        } else if (w >= 0xDC00 && w <= 0xDFFF) {
            cp = 0xFFFD;
        } else {
            cp = w;
        }
        if (sms_utf8_emit(cp, out, out_sz, &pos) != 0) {
            return -1;
        }
    }
    out[pos] = '\0';
    return (int)pos;
}

int sms_parse_cpms(const char *resp, struct sms_cpms *out)
{
    const char *p;
    const char *q;
    char *end = NULL;
    long used, total;

    if (resp == NULL || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    p = strstr(resp, "+CPMS:");
    if (p == NULL) {
        return -1;
    }
    p += 6;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != '"') {
        return -1;
    }
    p++;
    q = strchr(p, '"');
    if (q == NULL || q == p || (size_t)(q - p) >= sizeof(out->storage)) {
        return -1;
    }
    memcpy(out->storage, p, (size_t)(q - p));
    out->storage[q - p] = '\0';
    p = q + 1;
    while (*p == ' ' || *p == ',') {
        p++;
    }
    used = strtol(p, &end, 10);
    if (end == p || used < 0 || used > 10000) {
        return -1;
    }
    p = end;
    while (*p == ' ' || *p == ',') {
        p++;
    }
    total = strtol(p, &end, 10);
    if (end == p || total < 0 || total > 10000) {
        return -1;
    }
    out->used = (int)used;
    out->total = (int)total;
    return 0;
}

/* Read one CSV token from *p (quoted or unquoted). Advances *p past the comma. */
static int next_csv_field(const char **p, char *buf, size_t bufsz)
{
    const char *s = *p;
    size_t n = 0;

    while (*s == ' ') {
        s++;
    }
    if (*s == '\0' || *s == '\r' || *s == '\n') {
        buf[0] = '\0';
        *p = s;
        return 0;
    }
    if (*s == '"') {
        s++;
        while (*s != '\0' && *s != '"' && *s != '\r' && *s != '\n') {
            if (n + 1 < bufsz) {
                buf[n++] = *s;
            }
            s++;
        }
        if (*s == '"') {
            s++;
        }
        while (*s == ' ') {
            s++;
        }
        if (*s == ',') {
            s++;
        }
    } else {
        while (*s != '\0' && *s != ',' && *s != '\r' && *s != '\n') {
            if (n + 1 < bufsz) {
                buf[n++] = *s;
            }
            s++;
        }
        if (*s == ',') {
            s++;
        }
    }
    buf[n] = '\0';
    *p = s;
    return 1;
}

/* If a sender address arrived as UCS2-BE hex (e.g. "002B00380036..."),
 * decode it when every decoded character is printable ASCII. */
static void maybe_decode_addr(char *addr, size_t sz)
{
    size_t n = strlen(addr);
    char tmp[SMS_MAX_ADDR * 2];
    int dec;

    if (n < 8 || (n % 4) != 0) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (hex_val(addr[i]) < 0) {
            return;
        }
    }
    dec = sms_decode_ucs2_hex(addr, n, tmp, sizeof(tmp));
    if (dec <= 0) {
        return;
    }
    for (int i = 0; i < dec; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c < 0x20 || c >= 0x7F) {
            return;
        }
    }
    snprintf(addr, sz, "%s", tmp);
}

int sms_parse_cmgr(int idx, const char *resp, struct sms_raw_part *out)
{
    const char *p;
    const char *eol;
    const char *body_start;
    const char *body_end;
    char f0[SMS_MAX_STATUS] = "";
    char f1[SMS_MAX_ADDR * 2] = "";
    char f2[64] = "";
    char f3[SMS_MAX_TIME] = "";
    char extra[8][32];
    int nextra = 0;
    size_t blen;

    if (resp == NULL || out == NULL || idx < 0) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->idx = idx;

    if (strstr(resp, "+CMS ERROR") != NULL || strstr(resp, "+CME ERROR") != NULL) {
        return -1;
    }
    p = strstr(resp, "+CMGR:");
    if (p == NULL) {
        return -1;
    }
    p += 6;
    if (!next_csv_field(&p, f0, sizeof(f0))) {
        return -1;
    }
    (void)next_csv_field(&p, f1, sizeof(f1));
    (void)next_csv_field(&p, f2, sizeof(f2));
    (void)next_csv_field(&p, f3, sizeof(f3));
    while (nextra < 8 && *p != '\0' && *p != '\r' && *p != '\n') {
        if (!next_csv_field(&p, extra[nextra], sizeof(extra[nextra]))) {
            break;
        }
        nextra++;
    }

    snprintf(out->status, sizeof(out->status), "%s", f0);
    snprintf(out->from, sizeof(out->from), "%s", f1);
    maybe_decode_addr(out->from, sizeof(out->from));
    snprintf(out->time, sizeof(out->time), "%s", f3);

    /* With AT+CSDH=1, fields after scts are: tooa(0), fo(1), pid(2), dcs(3)... */
    if (nextra >= 4 && extra[3][0] != '\0') {
        char *end = NULL;
        long dcs = strtol(extra[3], &end, 10);
        if (end != extra[3] && dcs >= 0 && dcs <= 255) {
            out->has_dcs = 1;
            out->dcs = (int)dcs;
        }
    }

    eol = strchr(p, '\n');
    if (eol == NULL) {
        return -1;
    }
    body_start = eol + 1;
    /* Body ends right before "\r\nOK" or "\nOK" (or end of string). */
    body_end = strstr(body_start, "\r\nOK");
    if (body_end == NULL) {
        body_end = strstr(body_start, "\nOK");
    }
    if (body_end == NULL) {
        body_end = body_start + strlen(body_start);
    }
    while (body_end > body_start && (body_end[-1] == '\r' || body_end[-1] == '\n')) {
        body_end--;
    }
    blen = (size_t)(body_end - body_start);
    if (blen == 0) {
        return -1;
    }
    if (blen >= sizeof(out->body)) {
        blen = sizeof(out->body) - 1;
    }
    memcpy(out->body, body_start, blen);
    out->body[blen] = '\0';

    /* Strip 8-bit concat UDH: 050003<RR><NN><SS> (12 hex chars) */
    if (blen >= 12 && strncmp(out->body, "050003", 6) == 0) {
        uint8_t ref = 0, tot = 0, seq = 0;
        if (parse_hex_u8(out->body + 6, &ref) == 0 &&
            parse_hex_u8(out->body + 8, &tot) == 0 &&
            parse_hex_u8(out->body + 10, &seq) == 0 &&
            tot >= 2 && tot <= SMS_MAX_PARTS && seq >= 1 && seq <= tot) {
            out->has_udh = 1;
            out->udh_ref = ref;
            out->udh_total = tot;
            out->udh_seq = seq;
            memmove(out->body, out->body + 12, blen - 12 + 1);
        }
    } else if (blen >= 14 && strncmp(out->body, "060804", 6) == 0) {
        /* 16-bit concat UDH: 060804<RRRR><NN><SS> (14 hex chars) */
        uint16_t ref = 0;
        uint8_t tot = 0, seq = 0;
        if (parse_hex_u16(out->body + 6, &ref) == 0 &&
            parse_hex_u8(out->body + 10, &tot) == 0 &&
            parse_hex_u8(out->body + 12, &seq) == 0 &&
            tot >= 2 && tot <= SMS_MAX_PARTS && seq >= 1 && seq <= tot) {
            out->has_udh = 1;
            out->udh_ref = ref;
            out->udh_total = tot;
            out->udh_seq = seq;
            memmove(out->body, out->body + 14, blen - 14 + 1);
        }
    }
    return 0;
}

static int is_plausible_ucs2_unit(uint16_t w)
{
    if (w == '\n' || w == '\r' || w == '\t') {
        return 1;
    }
    if (w >= 0x0020 && w <= 0x007E) {
        return 1;
    }
    if (w >= 0x00A0 && w <= 0x024F) {
        return 1;
    }
    if (w >= 0x2000 && w <= 0x9FFF) {
        return 1;
    }
    if (w >= 0xD800 && w <= 0xDFFF) {
        return 1;
    }
    if (w >= 0xF900 && w <= 0xFFEF) {
        return 1;
    }
    return 0;
}

static int looks_like_ucs2_hex(const char *s)
{
    size_t n = strlen(s);
    int has_signal = 0;

    if (n < 4 || (n % 4) != 0) {
        return 0;
    }
    for (size_t i = 0; i < n; i += 4) {
        uint16_t w = 0;
        if (parse_hex_u16(s + i, &w) != 0) {
            return 0;
        }
        if (!is_plausible_ucs2_unit(w)) {
            return 0;
        }
        if (w < 0x0080 || w >= 0x2000) {
            has_signal = 1;
        }
    }
    return has_signal;
}

static void decode_body(const char *raw, int has_dcs, int dcs, int has_udh,
                        char *out, size_t out_sz)
{
    size_t n = strlen(raw);
    int want_ucs2 = 0;

    if (has_dcs) {
        want_ucs2 = ((dcs & 0x0C) == 0x08);
    } else if (has_udh && n >= 4 && (n % 4) == 0) {
        int all_hex = 1;
        for (size_t i = 0; i < n; i++) {
            if (hex_val(raw[i]) < 0) {
                all_hex = 0;
                break;
            }
        }
        want_ucs2 = all_hex;
    } else {
        want_ucs2 = looks_like_ucs2_hex(raw);
    }

    if (want_ucs2 && sms_decode_ucs2_hex(raw, n, out, out_sz) >= 0) {
        return;
    }
    snprintf(out, out_sz, "%s", raw);
}

int sms_reassemble(const struct sms_raw_part *parts, int nparts,
                   struct sms_msg *out, int max_out)
{
    int used[SMS_MAX_MSGS * 2];
    int nout = 0;

    if (parts == NULL || out == NULL || nparts <= 0 || max_out <= 0) {
        return 0;
    }
    if (nparts > (int)(sizeof(used) / sizeof(used[0]))) {
        nparts = (int)(sizeof(used) / sizeof(used[0]));
    }
    memset(used, 0, sizeof(used));

    for (int i = 0; i < nparts && nout < max_out; i++) {
        const struct sms_raw_part *p = &parts[i];
        struct sms_msg *m;

        if (used[i]) {
            continue;
        }
        used[i] = 1;
        m = &out[nout++];
        memset(m, 0, sizeof(*m));
        m->idx = p->idx;
        snprintf(m->status, sizeof(m->status), "%s", p->status);
        snprintf(m->from, sizeof(m->from), "%s", p->from);
        snprintf(m->time, sizeof(m->time), "%s", p->time);

        if (!p->has_udh) {
            m->indices[0] = p->idx;
            m->nindices = 1;
            decode_body(p->body, p->has_dcs, p->dcs, 0, m->text, sizeof(m->text));
            continue;
        }

        /* Collect all matching parts for (from, udh_ref, udh_total) */
        {
            const struct sms_raw_part *group[SMS_MAX_PARTS];
            int ng = 0;
            char joined[SMS_MAX_TEXT * 2];
            size_t jlen = 0;

            group[ng++] = p;
            for (int j = i + 1; j < nparts && ng < SMS_MAX_PARTS; j++) {
                if (!used[j] && parts[j].has_udh &&
                    parts[j].udh_ref == p->udh_ref &&
                    parts[j].udh_total == p->udh_total &&
                    strcmp(parts[j].from, p->from) == 0) {
                    used[j] = 1;
                    group[ng++] = &parts[j];
                }
            }
            /* Insertion sort by udh_seq (1..total) */
            for (int a = 1; a < ng; a++) {
                const struct sms_raw_part *key = group[a];
                int b = a - 1;
                while (b >= 0 && group[b]->udh_seq > key->udh_seq) {
                    group[b + 1] = group[b];
                    b--;
                }
                group[b + 1] = key;
            }
            m->idx = group[0]->idx;
            for (int a = 0; a < ng; a++) {
                size_t bl = strlen(group[a]->body);
                m->indices[m->nindices++] = group[a]->idx;
                if (jlen + bl < sizeof(joined)) {
                    memcpy(joined + jlen, group[a]->body, bl);
                    jlen += bl;
                }
            }
            joined[jlen] = '\0';
            decode_body(joined, p->has_dcs, p->dcs, 1, m->text, sizeof(m->text));
        }
    }
    return nout;
}

int sms_format_list_json(const struct sms_cpms *cpms, const struct sms_msg *msgs,
                         int nmsgs, struct lg_buf *out)
{
    if (out == NULL) {
        return -1;
    }
    lg_buf_puts(out, "{\"schema\":\"lg6151m.sms.list.v1\",\"ok\":true,\"storage\":");
    lg_buf_put_json_string(out, (cpms != NULL && cpms->storage[0] != '\0') ? cpms->storage : "SM");
    lg_buf_puts(out, ",\"used\":");
    lg_buf_put_json_int(out, cpms != NULL ? cpms->used : 0);
    lg_buf_puts(out, ",\"total\":");
    lg_buf_put_json_int(out, cpms != NULL ? cpms->total : 0);
    lg_buf_puts(out, ",\"messages\":[");
    for (int i = 0; i < nmsgs; i++) {
        const struct sms_msg *m = &msgs[i];
        if (i > 0) {
            lg_buf_putc(out, ',');
        }
        lg_buf_puts(out, "{\"idx\":");
        lg_buf_put_json_int(out, m->idx);
        lg_buf_puts(out, ",\"indices\":[");
        for (int k = 0; k < m->nindices; k++) {
            if (k > 0) {
                lg_buf_putc(out, ',');
            }
            lg_buf_put_json_int(out, m->indices[k]);
        }
        lg_buf_puts(out, "],\"status\":");
        lg_buf_put_json_string(out, m->status);
        lg_buf_puts(out, ",\"from\":");
        lg_buf_put_json_string(out, m->from);
        lg_buf_puts(out, ",\"time\":");
        lg_buf_put_json_string(out, m->time);
        lg_buf_puts(out, ",\"text\":");
        lg_buf_put_json_string(out, m->text);
        lg_buf_putc(out, '}');
    }
    lg_buf_puts(out, "]}");
    return out->failed ? -1 : 0;
}
