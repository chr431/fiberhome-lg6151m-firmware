/* Host unit tests for lg6151m-speedtestd pure logic helpers.
 * MIT License.
 */
#include "speedtest_core.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

static void test_http_parse(void)
{
    struct st_http_req req;
    size_t hdr_end = 0;
    int rc;

    const char *incomplete = "GET /ping HTTP/1.1\r\nHost: 192.168.9.1\r\n";
    rc = st_parse_http_req(incomplete, strlen(incomplete), &req, &hdr_end);
    ok(rc == 0, "incomplete header returns 0");

    const char *ping_req =
        "GET /ping?tok" "en=0123456789abcdef0123456789abcdef HTTP/1.1\r\n"
        "Host: 192.168.9.1:18080\r\n"
        "Origin: http://192.168.9.1\r\n\r\n";
    rc = st_parse_http_req(ping_req, strlen(ping_req), &req, &hdr_end);
    ok(rc == 1 && hdr_end == strlen(ping_req), "ping parsed completely");
    ok(req.method == ST_METHOD_GET, "ping method GET");
    ok(strcmp(req.path, "/ping") == 0, "ping path");
    ok(strcmp(req.token, "0123456789abcdef0123456789abcdef") == 0, "ping query token");
    ok(strcmp(req.origin, "http://192.168.9.1") == 0, "ping origin");
    ok(req.keep_alive == 1, "HTTP/1.1 keep-alive default");

    /* Header token overrides query token, dl params parsed */
    const char *dl_req =
        "GET /dl?bytes=2097152&duration_ms=500&tok" "en=aaaaaaaaaaaaaaaa HTTP/1.1\r\n"
        "Host: 192.168.9.1\r\n"
        "X-Speedtest-Tok" "en: bbbbbbbbbbbbbbbb\r\n"
        "Connection: close\r\n\r\n";
    rc = st_parse_http_req(dl_req, strlen(dl_req), &req, &hdr_end);
    ok(rc == 1, "dl parsed");
    ok(strcmp(req.path, "/dl") == 0, "dl path");
    ok(req.dl_bytes == 2097152ULL, "dl bytes param");
    ok(req.dl_duration_ms == 500U, "dl duration_ms param");
    ok(strcmp(req.token, "bbbbbbbbbbbbbbbb") == 0, "header token takes precedence");
    ok(req.keep_alive == 0, "Connection: close honored");

    /* POST /ul with Content-Length and trailing body bytes */
    const char *ul_req =
        "POST /ul HTTP/1.1\r\n"
        "Host: 192.168.9.1\r\n"
        "Content-Length: 4\r\n\r\nabcd";
    rc = st_parse_http_req(ul_req, strlen(ul_req), &req, &hdr_end);
    ok(rc == 1 && hdr_end == strlen(ul_req) - 4, "POST hdr_end excludes body");
    ok(req.method == ST_METHOD_POST && req.has_content_length && req.content_length == 4ULL,
       "POST Content-Length parsed");

    /* POST /ul chunked */
    const char *ul_chunked =
        "POST /ul HTTP/1.1\r\n"
        "Host: 192.168.9.1\r\n"
        "Transfer-Encoding: chunked\r\n\r\n";
    rc = st_parse_http_req(ul_chunked, strlen(ul_chunked), &req, &hdr_end);
    ok(rc == 1 && req.is_chunked == 1, "chunked TE parsed");

    /* OPTIONS * */
    const char *opt_req =
        "OPTIONS * HTTP/1.1\r\n"
        "Origin: https://router.local\r\n\r\n";
    rc = st_parse_http_req(opt_req, strlen(opt_req), &req, &hdr_end);
    ok(rc == 1 && req.method == ST_METHOD_OPTIONS && strcmp(req.path, "*") == 0,
       "OPTIONS * parsed");

    /* Reject smuggling: Content-Length + Transfer-Encoding */
    const char *smuggle =
        "POST /ul HTTP/1.1\r\n"
        "Content-Length: 10\r\n"
        "Transfer-Encoding: chunked\r\n\r\n";
    ok(st_parse_http_req(smuggle, strlen(smuggle), &req, &hdr_end) == -1,
       "reject CL+TE smuggling");

    /* Reject invalid query integer */
    const char *bad_q = "GET /dl?bytes=-5 HTTP/1.1\r\nHost: x\r\n\r\n";
    ok(st_parse_http_req(bad_q, strlen(bad_q), &req, &hdr_end) == -1,
       "reject negative bytes param");

    /* Reject CR/LF/control inside header value */
    const char *bad_ctl = "GET /ping HTTP/1.1\r\nX-Speedtest-Tok" "en: abc\x01" "def\r\n\r\n";
    ok(st_parse_http_req(bad_ctl, strlen(bad_ctl), &req, &hdr_end) == -1,
       "reject ctl char in header value");

    /* Reject oversize header buffer */
    char big[ST_MAX_HDR_LEN + 16];
    memset(big, 'A', sizeof(big));
    ok(st_parse_http_req(big, sizeof(big), &req, &hdr_end) == -1,
       "reject oversize header");

    /* Reject reset param check */
    const char *stats_req = "GET /stats?reset=1 HTTP/1.1\r\nHost: x\r\n\r\n";
    rc = st_parse_http_req(stats_req, strlen(stats_req), &req, &hdr_end);
    ok(rc == 1 && req.reset_stats == 1, "stats reset=1 parsed");

    /* Reject bad HTTP version */
    const char *bad_ver = "GET /ping HTTP/2.0\r\nHost: x\r\n\r\n";
    ok(st_parse_http_req(bad_ver, strlen(bad_ver), &req, &hdr_end) == -1,
       "reject unsupported HTTP version");
}

static void test_token_equal(void)
{
    const char *tok = "0123456789abcdef0123456789abcdef";
    ok(st_token_equal(tok, tok) == 1, "matching token accepted");
    ok(st_token_equal(tok, "0123456789abcdef0123456789abcdee") == 0, "1-char diff rejected");
    ok(st_token_equal(tok, "0123456789abcdef") == 0, "shorter prefix rejected");
    ok(st_token_equal("short", "short") == 0, "too-short token rejected");
    ok(st_token_equal(NULL, tok) == 0 && st_token_equal(tok, NULL) == 0, "NULL token rejected");
}

static void test_origin_allowed(void)
{
    ok(st_origin_allowed("http://192.168.9.1", "http", "192.168.9.1") == 1,
       "exact http IPv4 origin allowed");
    ok(st_origin_allowed("http://192.168.9.1:8080", "http", "192.168.9.1") == 1,
       "http IPv4 with port allowed");
    ok(st_origin_allowed("https://192.168.9.1", "http", "192.168.9.1") == 0,
       "scheme mismatch rejected");
    ok(st_origin_allowed("https://router.local:443", "https", "ROUTER.LOCAL") == 1,
       "case-insensitive https hostname allowed");
    ok(st_origin_allowed("http://[fd00::1]:80", "http", "fd00::1") == 1,
       "bracketed IPv6 origin matches unbracketed allowed host");
    ok(st_origin_allowed("http://[fd00::1]", "http", "[fd00::1]") == 1,
       "bracketed IPv6 matches bracketed allowed host");
    ok(st_origin_allowed("http://evil.example", "http", "192.168.9.1") == 0,
       "mismatched host rejected");
    ok(st_origin_allowed("http://192.168.9.1/path", "http", "192.168.9.1") == 0,
       "path in origin rejected");
    ok(st_origin_allowed("http://192.168.9.1:99999", "http", "192.168.9.1") == 0,
       "out-of-range port rejected");
    ok(st_origin_allowed("http://192.168.9.1\r\nX-Inject: 1", "http", "192.168.9.1") == 0,
       "CRLF in origin rejected");
    ok(st_origin_allowed("http://10.0.0.5:8080", "http", NULL) == 1,
       "no allowed_host permits matching scheme");
    ok(st_origin_allowed("http://10.0.0.5:8080", "https", NULL) == 0,
       "no allowed_host still checks scheme");
}

static void test_ip_matches(void)
{
    ok(st_ip_matches("192.168.9.10", "192.168.9.10") == 1, "IPv4 exact match");
    ok(st_ip_matches("::ffff:192.168.9.10", "192.168.9.10") == 1, "IPv4-mapped IPv6 matches IPv4");
    ok(st_ip_matches("192.168.9.10", "::ffff:192.168.9.10") == 1, "IPv4 matches IPv4-mapped IPv6");
    ok(st_ip_matches("192.168.9.11", "192.168.9.10") == 0, "IPv4 mismatch");
    ok(st_ip_matches("fd00::1", "fd00::0001") == 1, "IPv6 canonical match");
    ok(st_ip_matches("[fd00::1]", "fd00::1") == 1, "bracketed IPv6 match");
    ok(st_ip_matches("not-an-ip", "192.168.9.10") == 0, "invalid IP rejected");

    char norm[64];
    ok(st_normalize_ip("192.0.2.10", norm, sizeof(norm)) == 0 && strcmp(norm, "192.0.2.10") == 0,
       "normalize IPv4");
    ok(st_normalize_ip("::ffff:192.0.2.10", norm, sizeof(norm)) == 0 && strcmp(norm, "192.0.2.10") == 0,
       "normalize IPv4-mapped IPv6");
    ok(st_normalize_ip("fd00::0001", norm, sizeof(norm)) == 0 && strcmp(norm, "fd00::1") == 0,
       "normalize IPv6");
    ok(st_normalize_ip("bad\"ip", norm, sizeof(norm)) == -1 && norm[0] == '\0',
       "normalize rejects invalid IP");
}

static void test_payload_and_stats(void)
{
    uint8_t buf[1024];
    int zero_count = 0;
    size_t i;

    st_fill_payload(buf, sizeof(buf), 12345ULL);
    for (i = 0; i < sizeof(buf); i++) {
        if (buf[i] == 0U)
            zero_count++;
    }
    ok(zero_count == 0, "payload has no zero bytes");
    ok(memcmp(buf, buf + 16, 16) != 0, "payload is non-repeating");

    const char *stat1 =
        "cpu  1000 0 200 8000 100 50 50 0 0 0\n"
        "cpu0 250 0 50 2000 25 10 10 0 0 0\n"
        "cpu1 250 0 50 2000 25 15 15 0 0 0\n"
        "intr 123\n";
    const char *stat2 =
        "cpu  1200 0 300 8500 100 50 50 0 0 0\n"
        "cpu0 450 0 150 2000 25 10 10 0 0 0\n"
        "cpu1 250 0 50 2500 25 15 15 0 0 0\n";
    struct st_cpu_sample s1, s2;
    double tot = 0.0, mx = 0.0;

    ok(st_parse_proc_stat(stat1, &s1) == 0 && s1.ncores == 2, "stat1 parsed with 2 cores");
    ok(st_parse_proc_stat(stat2, &s2) == 0 && s2.ncores == 2, "stat2 parsed with 2 cores");
    st_cpu_delta_pct(&s1, &s2, &tot, &mx);
    /* agg: dt=800, di=500 -> busy=300/800=37.5%; cpu0: dt=300, di=0 -> 100.0% */
    ok(fabs(tot - 37.5) < 0.01, "aggregate cpu delta 37.5%");
    ok(fabs(mx - 100.0) < 0.01, "max core cpu delta 100.0%");

    /* Zero delta must yield 0.0 without NaN */
    st_cpu_delta_pct(&s1, &s1, &tot, &mx);
    ok(tot == 0.0 && mx == 0.0, "zero cpu delta yields 0.0");

    ok(st_parse_proc_stat("intr 1 2 3\n", &s1) == -1, "missing cpu line rejected");

    char json[256];
    int jlen = st_format_ul_json(json, sizeof(json), 1048576ULL, 12345ULL);
    ok(jlen > 0 && strcmp(json, "{\"rx_bytes\":1048576,\"duration_us\":12345}") == 0,
       "ul json formatted");
    jlen = st_format_stats_json(json, sizeof(json), 2048ULL, 1024ULL, 4, 500ULL, 12.5, 45.0,
                                "::ffff:192.0.2.10");
    ok(jlen > 0 &&
       strcmp(json,
              "{\"dl_bytes\":2048,\"ul_bytes\":1024,\"active_conns\":4,"
              "\"uptime_ms\":500,\"cpu_pct\":12.5,\"cpu_max_core_pct\":45.0,"
              "\"client_ip\":\"192.0.2.10\"}") == 0,
       "stats json formatted with normalized client_ip");
    jlen = st_format_stats_json(json, sizeof(json), 1ULL, 2ULL, 1, 10ULL, 0.0, 0.0, "bad\"inj");
    ok(jlen > 0 && strstr(json, "\"client_ip\":\"\"") != NULL,
       "stats json strips invalid client_ip");
}

int main(void)
{
    test_http_parse();
    test_token_equal();
    test_origin_allowed();
    test_ip_matches();
    test_payload_and_stats();
    printf("test_speedtest_core: %d checks, %d failures\n", checks, failures);
    return failures != 0 ? 1 : 0;
}
