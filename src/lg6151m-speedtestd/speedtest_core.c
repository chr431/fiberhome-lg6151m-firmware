/* Pure logic helpers for lg6151m-speedtestd (HTTP parsing, auth, CORS, CPU).
 *
 * MIT License.
 */
#define _POSIX_C_SOURCE 200809L

#include "speedtest_core.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int ascii_tolower(int c)
{
    if (c >= 'A' && c <= 'Z')
        return c + ('a' - 'A');
    return c;
}

static int ci_equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (ascii_tolower((unsigned char)*a) != ascii_tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int ci_equal_n(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (ascii_tolower((unsigned char)a[i]) != ascii_tolower((unsigned char)b[i]))
            return 0;
    }
    return 1;
}

static int ci_contains_token(const char *value, const char *needle)
{
    size_t nlen = strlen(needle);
    const char *p = value;

    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        if (!*p)
            break;
        const char *start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t')
            p++;
        if ((size_t)(p - start) == nlen && ci_equal_n(start, needle, nlen))
            return 1;
    }
    return 0;
}

static int has_bad_ctl(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20U || c == 0x7fU)
            return 1;
    }
    return 0;
}

static int parse_u64_strict(const char *s, size_t n, uint64_t *out)
{
    uint64_t val = 0;
    size_t i;

    if (n == 0)
        return -1;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9')
            return -1;
        uint64_t d = (uint64_t)(c - '0');
        if (val > (UINT64_MAX - d) / 10ULL)
            return -1;
        val = val * 10ULL + d;
    }
    *out = val;
    return 0;
}

static int copy_trimmed(const char *src, size_t len, char *dst, size_t cap)
{
    while (len > 0 && (src[0] == ' ' || src[0] == '\t')) {
        src++;
        len--;
    }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t'))
        len--;
    if (len >= cap)
        return -1;
    if (has_bad_ctl(src, len))
        return -1;
    memcpy(dst, src, len);
    dst[len] = '\0';
    return 0;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

static int url_decode_param(const char *src, size_t len, char *dst, size_t cap)
{
    size_t i = 0, o = 0;

    while (i < len) {
        char ch = src[i++];
        if (ch == '%') {
            int hi, lo;
            if (i + 1 >= len)
                return -1;
            hi = hex_val(src[i]);
            lo = hex_val(src[i + 1]);
            if (hi < 0 || lo < 0)
                return -1;
            ch = (char)((hi << 4) | lo);
            i += 2;
        }
        if ((unsigned char)ch < 0x20U || (unsigned char)ch == 0x7fU)
            return -1;
        if (o + 1 >= cap)
            return -1;
        dst[o++] = ch;
    }
    dst[o] = '\0';
    return 0;
}

static int parse_query_params(const char *q, size_t qlen, struct st_http_req *out)
{
    size_t pos = 0;

    while (pos < qlen) {
        size_t amp = pos;
        while (amp < qlen && q[amp] != '&')
            amp++;
        size_t part_len = amp - pos;
        if (part_len > 0) {
            const char *part = q + pos;
            const char *eq = memchr(part, '=', part_len);
            if (eq) {
                size_t klen = (size_t)(eq - part);
                const char *val = eq + 1;
                size_t vlen = part_len - klen - 1;
                uint64_t num = 0;

                if (klen == 5 && memcmp(part, "token", 5) == 0) {
                    if (out->token[0] == '\0') {
                        if (url_decode_param(val, vlen, out->token, sizeof out->token) != 0)
                            return -1;
                    }
                } else if (klen == 5 && memcmp(part, "bytes", 5) == 0) {
                    if (parse_u64_strict(val, vlen, &num) != 0)
                        return -1;
                    out->dl_bytes = num;
                } else if (klen == 11 && memcmp(part, "duration_ms", 11) == 0) {
                    if (parse_u64_strict(val, vlen, &num) != 0 || num > UINT32_MAX)
                        return -1;
                    out->dl_duration_ms = (uint32_t)num;
                } else if (klen == 5 && memcmp(part, "reset", 5) == 0) {
                    if (parse_u64_strict(val, vlen, &num) != 0)
                        return -1;
                    out->reset_stats = (num == 1ULL) ? 1 : 0;
                }
            }
        }
        pos = (amp < qlen) ? (amp + 1) : qlen;
    }
    return 0;
}

int st_parse_http_req(const char *buf, size_t len, struct st_http_req *out, size_t *hdr_end_out)
{
    size_t i;
    size_t hdr_end = 0;
    int found = 0;

    if (!buf || !out || !hdr_end_out)
        return -1;

    memset(out, 0, sizeof(*out));
    out->keep_alive = 1;
    *hdr_end_out = 0;

    for (i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            hdr_end = i + 4;
            found = 1;
            break;
        }
    }

    if (!found) {
        if (len >= ST_MAX_HDR_LEN)
            return -1;
        return 0;
    }

    if (hdr_end > ST_MAX_HDR_LEN)
        return -1;

    /* Reject embedded NUL bytes inside headers */
    if (memchr(buf, '\0', hdr_end) != NULL)
        return -1;

    /* Parse request line */
    const char *line = buf;
    const char *hdr_limit = buf + hdr_end - 2; /* points to final "\r\n" */
    const char *eol = strstr(line, "\r\n");
    if (!eol || eol > hdr_limit)
        return -1;

    size_t rllen = (size_t)(eol - line);
    if (has_bad_ctl(line, rllen))
        return -1;

    const char *sp1 = memchr(line, ' ', rllen);
    if (!sp1 || sp1 == line)
        return -1;
    size_t mlen = (size_t)(sp1 - line);
    if (mlen == 3 && memcmp(line, "GET", 3) == 0)
        out->method = ST_METHOD_GET;
    else if (mlen == 4 && memcmp(line, "POST", 4) == 0)
        out->method = ST_METHOD_POST;
    else if (mlen == 7 && memcmp(line, "OPTIONS", 7) == 0)
        out->method = ST_METHOD_OPTIONS;
    else if (mlen == 4 && memcmp(line, "HEAD", 4) == 0)
        out->method = ST_METHOD_HEAD;
    else
        out->method = ST_METHOD_UNKNOWN;

    const char *tgt = sp1 + 1;
    size_t rem = (size_t)(eol - tgt);
    const char *sp2 = memchr(tgt, ' ', rem);
    if (!sp2 || sp2 == tgt)
        return -1;
    size_t tlen = (size_t)(sp2 - tgt);

    const char *ver = sp2 + 1;
    size_t vlen = (size_t)(eol - ver);
    if (vlen == 8 && memcmp(ver, "HTTP/1.1", 8) == 0) {
        out->keep_alive = 1;
    } else if (vlen == 8 && memcmp(ver, "HTTP/1.0", 8) == 0) {
        out->keep_alive = 0;
    } else {
        return -1;
    }

    /* Validate target: must start with '/' (or '*' for OPTIONS) */
    if (tgt[0] == '*' && tlen == 1) {
        if (out->method != ST_METHOD_OPTIONS)
            return -1;
        out->path[0] = '*';
        out->path[1] = '\0';
    } else if (tgt[0] == '/') {
        const char *q = memchr(tgt, '?', tlen);
        size_t plen = q ? (size_t)(q - tgt) : tlen;
        if (plen == 0 || plen >= sizeof(out->path))
            return -1;
        memcpy(out->path, tgt, plen);
        out->path[plen] = '\0';
        if (q) {
            size_t qlen = tlen - plen - 1;
            if (parse_query_params(q + 1, qlen, out) != 0)
                return -1;
        }
    } else {
        return -1;
    }

    /* Parse headers */
    int has_te = 0;
    line = eol + 2;
    while (line < hdr_limit) {
        eol = strstr(line, "\r\n");
        if (!eol || eol > hdr_limit)
            return -1;
        size_t llen = (size_t)(eol - line);
        if (llen == 0)
            break;
        /* Disallow obsolete line folding */
        if (line[0] == ' ' || line[0] == '\t')
            return -1;
        const char *colon = memchr(line, ':', llen);
        if (!colon || colon == line)
            return -1;
        size_t hlen = (size_t)(colon - line);
        /* Reject whitespace inside header field name */
        for (i = 0; i < hlen; i++) {
            unsigned char c = (unsigned char)line[i];
            if (c <= 0x20U || c == 0x7fU)
                return -1;
        }
        const char *hval = colon + 1;
        size_t hvlen = llen - hlen - 1;
        char valbuf[ST_MAX_ORIGIN_LEN];

        if (hlen == 14 && ci_equal_n(line, "Content-Length", 14)) {
            char clbuf[32];
            uint64_t cl = 0;
            if (copy_trimmed(hval, hvlen, clbuf, sizeof clbuf) != 0)
                return -1;
            if (parse_u64_strict(clbuf, strlen(clbuf), &cl) != 0)
                return -1;
            if (out->has_content_length && out->content_length != cl)
                return -1;
            out->has_content_length = 1;
            out->content_length = cl;
        } else if (hlen == 17 && ci_equal_n(line, "Transfer-Encoding", 17)) {
            if (copy_trimmed(hval, hvlen, valbuf, sizeof valbuf) != 0)
                return -1;
            has_te = 1;
            if (ci_contains_token(valbuf, "chunked"))
                out->is_chunked = 1;
            else
                return -1;
        } else if (hlen == 17 && ci_equal_n(line, "X-Speedtest-Token", 17)) {
            if (copy_trimmed(hval, hvlen, out->token, sizeof out->token) != 0)
                return -1;
        } else if (hlen == 6 && ci_equal_n(line, "Origin", 6)) {
            if (copy_trimmed(hval, hvlen, out->origin, sizeof out->origin) != 0)
                return -1;
        } else if (hlen == 10 && ci_equal_n(line, "Connection", 10)) {
            if (copy_trimmed(hval, hvlen, valbuf, sizeof valbuf) != 0)
                return -1;
            if (ci_contains_token(valbuf, "close"))
                out->keep_alive = 0;
            else if (ci_contains_token(valbuf, "keep-alive"))
                out->keep_alive = 1;
        } else {
            if (has_bad_ctl(hval, hvlen))
                return -1;
        }

        line = eol + 2;
    }

    /* Reject ambiguous Content-Length + Transfer-Encoding smuggling shape */
    if (has_te && out->has_content_length)
        return -1;

    *hdr_end_out = hdr_end;
    return 1;
}

int st_token_equal(const char *expected, const char *provided)
{
    size_t elen, plen, max_len, i;
    unsigned char diff = 0;

    if (!expected || !provided)
        return 0;

    elen = strlen(expected);
    plen = strlen(provided);
    if (elen < ST_MIN_TOKEN_LEN || elen >= ST_MAX_TOKEN_LEN)
        return 0;
    if (plen >= ST_MAX_TOKEN_LEN)
        return 0;

    diff |= (unsigned char)(elen != plen);
    max_len = (elen > plen) ? elen : plen;
    for (i = 0; i < max_len; i++) {
        unsigned char a = (i < elen) ? (unsigned char)expected[i] : 0U;
        unsigned char b = (i < plen) ? (unsigned char)provided[i] : 0U;
        diff |= (unsigned char)(a ^ b);
    }
    return diff == 0U;
}

static void strip_brackets(const char *src, char *dst, size_t cap)
{
    size_t len = strlen(src);
    if (len >= 2 && src[0] == '[' && src[len - 1] == ']') {
        src++;
        len -= 2;
    }
    if (len >= cap)
        len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

int st_origin_allowed(const char *origin, const char *expected_proto, const char *allowed_host)
{
    size_t olen, plen;
    const char *authority, *p, *host_start, *host_end, *port_start = NULL;
    char host[ST_MAX_ORIGIN_LEN];

    if (!origin || !expected_proto || !expected_proto[0])
        return 0;

    olen = strlen(origin);
    if (olen == 0 || olen >= ST_MAX_ORIGIN_LEN)
        return 0;
    if (has_bad_ctl(origin, olen))
        return 0;

    /* Reject whitespace, path, query, fragment, or userinfo in Origin */
    for (size_t i = 0; i < olen; i++) {
        if (origin[i] == ' ' || origin[i] == '\t' || origin[i] == '?' ||
            origin[i] == '#' || origin[i] == '@' || origin[i] == '\\')
            return 0;
    }

    plen = strlen(expected_proto);
    if (olen <= plen + 3)
        return 0;
    if (!ci_equal_n(origin, expected_proto, plen))
        return 0;
    if (memcmp(origin + plen, "://", 3) != 0)
        return 0;

    authority = origin + plen + 3;
    if (strchr(authority, '/') != NULL)
        return 0;

    if (authority[0] == '[') {
        host_start = authority + 1;
        host_end = strchr(host_start, ']');
        if (!host_end || host_end == host_start)
            return 0;
        p = host_end + 1;
        if (*p == ':')
            port_start = p + 1;
        else if (*p != '\0')
            return 0;
    } else {
        host_start = authority;
        const char *colon = strchr(authority, ':');
        if (colon) {
            host_end = colon;
            port_start = colon + 1;
            /* Reject multiple colons outside brackets */
            if (strchr(port_start, ':') != NULL)
                return 0;
        } else {
            host_end = authority + strlen(authority);
        }
    }

    size_t hlen = (size_t)(host_end - host_start);
    if (hlen == 0 || hlen >= sizeof(host))
        return 0;
    memcpy(host, host_start, hlen);
    host[hlen] = '\0';

    if (port_start) {
        uint64_t port = 0;
        size_t ptlen = strlen(port_start);
        if (ptlen == 0 || ptlen > 5)
            return 0;
        if (parse_u64_strict(port_start, ptlen, &port) != 0)
            return 0;
        if (port < 1ULL || port > 65535ULL)
            return 0;
    }

    if (allowed_host && allowed_host[0] != '\0') {
        char norm_allowed[ST_MAX_ORIGIN_LEN];
        strip_brackets(allowed_host, norm_allowed, sizeof norm_allowed);
        if (!ci_equal(host, norm_allowed))
            return 0;
    }

    return 1;
}

static int parse_addr_norm(const char *ip, int *is_v6, uint8_t out[16])
{
    struct in_addr v4;
    struct in6_addr v6;
    static const uint8_t v4_mapped_prefix[12] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff
    };
    char clean[INET6_ADDRSTRLEN + 2];

    if (!ip || !ip[0])
        return -1;
    strip_brackets(ip, clean, sizeof clean);

    if (inet_pton(AF_INET, clean, &v4) == 1) {
        *is_v6 = 0;
        memset(out, 0, 16);
        memcpy(out, &v4.s_addr, 4);
        return 0;
    }
    if (inet_pton(AF_INET6, clean, &v6) == 1) {
        if (memcmp(v6.s6_addr, v4_mapped_prefix, 12) == 0) {
            *is_v6 = 0;
            memset(out, 0, 16);
            memcpy(out, v6.s6_addr + 12, 4);
            return 0;
        }
        *is_v6 = 1;
        memcpy(out, v6.s6_addr, 16);
        return 0;
    }
    return -1;
}

int st_normalize_ip(const char *ip, char *out, size_t cap)
{
    int is_v6 = 0;
    uint8_t bytes[16];

    if (!out || cap == 0)
        return -1;
    out[0] = '\0';
    if (parse_addr_norm(ip, &is_v6, bytes) != 0)
        return -1;
    if (is_v6) {
        struct in6_addr v6;
        memcpy(v6.s6_addr, bytes, 16);
        if (!inet_ntop(AF_INET6, &v6, out, (socklen_t)cap)) {
            out[0] = '\0';
            return -1;
        }
    } else {
        struct in_addr v4;
        memcpy(&v4.s_addr, bytes, 4);
        if (!inet_ntop(AF_INET, &v4, out, (socklen_t)cap)) {
            out[0] = '\0';
            return -1;
        }
    }
    return 0;
}

int st_ip_matches(const char *peer_ip, const char *allowed_ip)
{
    int p_v6 = 0, a_v6 = 0;
    uint8_t p_bytes[16], a_bytes[16];

    if (parse_addr_norm(peer_ip, &p_v6, p_bytes) != 0)
        return 0;
    if (parse_addr_norm(allowed_ip, &a_v6, a_bytes) != 0)
        return 0;
    if (p_v6 != a_v6)
        return 0;
    return memcmp(p_bytes, a_bytes, p_v6 ? 16 : 4) == 0;
}

void st_fill_payload(uint8_t *buf, size_t len, uint64_t seed)
{
    uint64_t state = seed ? seed : 0x9e3779b97f4a7c15ULL;
    size_t i = 0;

    while (i < len) {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        uint64_t r = state * 2685821657736338717ULL;
        size_t chunk = len - i;
        if (chunk > 8)
            chunk = 8;
        for (size_t j = 0; j < chunk; j++) {
            uint8_t b = (uint8_t)((r >> (j * 8)) & 0xffU);
            /* Avoid long runs of NUL bytes */
            buf[i + j] = (b == 0U) ? 0xa5U : b;
        }
        i += chunk;
    }
}

static int parse_cpu_line(const char *line, uint64_t *total_out, uint64_t *idle_out)
{
    uint64_t vals[10];
    int nvals = 0;
    const char *p = line;

    /* Skip label */
    while (*p && *p != ' ' && *p != '\t')
        p++;

    while (*p && *p != '\n' && nvals < 10) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0' || *p == '\n')
            break;
        if (*p < '0' || *p > '9')
            return -1;
        uint64_t v = 0;
        while (*p >= '0' && *p <= '9') {
            uint64_t d = (uint64_t)(*p - '0');
            if (v > (UINT64_MAX - d) / 10ULL)
                return -1;
            v = v * 10ULL + d;
            p++;
        }
        vals[nvals++] = v;
    }

    if (nvals < 4)
        return -1;

    uint64_t total = 0;
    for (int i = 0; i < nvals; i++) {
        if (total > UINT64_MAX - vals[i])
            return -1;
        total += vals[i];
    }
    uint64_t idle = vals[3];
    if (nvals >= 5) {
        if (idle <= UINT64_MAX - vals[4])
            idle += vals[4];
    }
    *total_out = total;
    *idle_out = idle;
    return 0;
}

int st_parse_proc_stat(const char *text, struct st_cpu_sample *out)
{
    const char *p;
    int have_agg = 0;
    int max_core = -1;

    if (!text || !out)
        return -1;
    memset(out, 0, sizeof(*out));

    p = text;
    while (*p) {
        if (strncmp(p, "cpu ", 4) == 0 || strncmp(p, "cpu\t", 4) == 0) {
            if (parse_cpu_line(p, &out->total[0], &out->idle[0]) == 0)
                have_agg = 1;
        } else if (strncmp(p, "cpu", 3) == 0 && p[3] >= '0' && p[3] <= '9') {
            int idx = p[3] - '0';
            if ((p[4] == ' ' || p[4] == '\t') && idx < ST_MAX_CORES) {
                if (parse_cpu_line(p, &out->total[idx + 1], &out->idle[idx + 1]) == 0) {
                    if (idx > max_core)
                        max_core = idx;
                }
            }
        }
        while (*p && *p != '\n')
            p++;
        if (*p == '\n')
            p++;
    }

    if (!have_agg)
        return -1;
    out->ncores = (max_core >= 0) ? (max_core + 1) : 0;
    return 0;
}

static double calc_busy_pct(uint64_t prev_tot, uint64_t prev_idle,
                            uint64_t cur_tot, uint64_t cur_idle)
{
    if (cur_tot <= prev_tot)
        return 0.0;
    uint64_t dt = cur_tot - prev_tot;
    uint64_t di = (cur_idle >= prev_idle) ? (cur_idle - prev_idle) : 0ULL;
    if (di > dt)
        di = dt;
    double pct = ((double)(dt - di) * 100.0) / (double)dt;
    if (pct < 0.0)
        return 0.0;
    if (pct > 100.0)
        return 100.0;
    return pct;
}

void st_cpu_delta_pct(const struct st_cpu_sample *prev, const struct st_cpu_sample *cur,
                      double *total_pct, double *max_core_pct)
{
    double tot = 0.0, mx = 0.0;
    int ncores;

    if (!prev || !cur) {
        if (total_pct)
            *total_pct = 0.0;
        if (max_core_pct)
            *max_core_pct = 0.0;
        return;
    }

    tot = calc_busy_pct(prev->total[0], prev->idle[0], cur->total[0], cur->idle[0]);
    ncores = (prev->ncores < cur->ncores) ? prev->ncores : cur->ncores;
    if (ncores > ST_MAX_CORES)
        ncores = ST_MAX_CORES;
    for (int i = 1; i <= ncores; i++) {
        double p = calc_busy_pct(prev->total[i], prev->idle[i], cur->total[i], cur->idle[i]);
        if (p > mx)
            mx = p;
    }
    if (ncores == 0)
        mx = tot;

    if (total_pct)
        *total_pct = tot;
    if (max_core_pct)
        *max_core_pct = mx;
}

int st_format_ul_json(char *buf, size_t cap, uint64_t rx_bytes, uint64_t duration_us)
{
    int n;
    if (!buf || cap == 0)
        return -1;
    n = snprintf(buf, cap, "{\"rx_bytes\":%llu,\"duration_us\":%llu}",
                 (unsigned long long)rx_bytes, (unsigned long long)duration_us);
    if (n < 0 || (size_t)n >= cap)
        return -1;
    return n;
}

int st_format_stats_json(char *buf, size_t cap, uint64_t dl_bytes, uint64_t ul_bytes,
                         int active_conns, uint64_t uptime_ms,
                         double cpu_pct, double cpu_max_core_pct,
                         const char *client_ip)
{
    char norm_ip[INET6_ADDRSTRLEN];
    int n;

    if (!buf || cap == 0)
        return -1;
    if (!client_ip || st_normalize_ip(client_ip, norm_ip, sizeof(norm_ip)) != 0)
        norm_ip[0] = '\0';
    n = snprintf(buf, cap,
                 "{\"dl_bytes\":%llu,\"ul_bytes\":%llu,\"active_conns\":%d,"
                 "\"uptime_ms\":%llu,\"cpu_pct\":%.1f,\"cpu_max_core_pct\":%.1f,"
                 "\"client_ip\":\"%s\"}",
                 (unsigned long long)dl_bytes, (unsigned long long)ul_bytes,
                 active_conns, (unsigned long long)uptime_ms,
                 cpu_pct, cpu_max_core_pct, norm_ip);
    if (n < 0 || (size_t)n >= cap)
        return -1;
    return n;
}
