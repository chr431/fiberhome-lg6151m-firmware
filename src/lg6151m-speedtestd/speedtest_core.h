/* Pure logic helpers for lg6151m-speedtestd (HTTP parsing, auth, CORS, CPU).
 *
 * No socket, thread, or TLS runtime dependencies so unit tests run directly
 * under ASan/UBSan on any host toolchain.
 *
 * MIT License.
 */
#ifndef LG6151M_SPEEDTEST_CORE_H
#define LG6151M_SPEEDTEST_CORE_H

#include <stddef.h>
#include <stdint.h>

#define ST_MAX_HDR_LEN 8192U
#define ST_MAX_PATH_LEN 64U
#define ST_MAX_TOKEN_LEN 128U
#define ST_MIN_TOKEN_LEN 16U
#define ST_MAX_ORIGIN_LEN 256U
#define ST_MAX_CORES 8

enum st_method {
    ST_METHOD_UNKNOWN = 0,
    ST_METHOD_GET,
    ST_METHOD_POST,
    ST_METHOD_OPTIONS,
    ST_METHOD_HEAD
};

struct st_http_req {
    enum st_method method;
    char path[ST_MAX_PATH_LEN];
    char token[ST_MAX_TOKEN_LEN];
    char origin[ST_MAX_ORIGIN_LEN];
    int has_content_length;
    uint64_t content_length;
    int is_chunked;
    int keep_alive;
    uint64_t dl_bytes;
    uint32_t dl_duration_ms;
    int reset_stats;
};

struct st_cpu_sample {
    uint64_t total[ST_MAX_CORES + 1]; /* index 0 = aggregate cpu, 1..8 = cpu0..cpu7 */
    uint64_t idle[ST_MAX_CORES + 1];
    int ncores;
};

/* Parse an HTTP/1.1 request header block.
 * Returns:
 *   1  when a complete valid request header was parsed (*hdr_end_out set to body offset)
 *   0  when headers are incomplete and len < ST_MAX_HDR_LEN
 *  -1  on malformed request, forbidden control chars, or headers >= ST_MAX_HDR_LEN
 */
int st_parse_http_req(const char *buf, size_t len, struct st_http_req *out, size_t *hdr_end_out);

/* Constant-time token comparison.
 * Requires both non-NULL, length in [ST_MIN_TOKEN_LEN, ST_MAX_TOKEN_LEN - 1].
 * Returns 1 on match, 0 otherwise.
 */
int st_token_equal(const char *expected, const char *provided);

/* Validate an Origin header against expected_proto ("http"|"https") and optional
 * allowed_host (IPv4, hostname, or IPv6 with or without brackets).
 * Returns 1 if allowed, 0 otherwise.
 */
int st_origin_allowed(const char *origin, const char *expected_proto, const char *allowed_host);

/* Normalize an IPv4/IPv6 string (unwrapping optional [...] and ::ffff:a.b.c.d).
 * Returns 0 on success, -1 on invalid input (setting out[0] = '\0').
 */
int st_normalize_ip(const char *ip, char *out, size_t cap);

/* Compare peer_ip and allowed_ip numerically, unwrapping IPv4-mapped IPv6
 * (::ffff:a.b.c.d) to IPv4. Returns 1 if equal, 0 otherwise.
 */
int st_ip_matches(const char *peer_ip, const char *allowed_ip);

/* Fill buf with deterministic non-zero pseudo-random bytes (xorshift64*). */
void st_fill_payload(uint8_t *buf, size_t len, uint64_t seed);

/* Parse /proc/stat content into out. Returns 0 on success, -1 if aggregate cpu missing. */
int st_parse_proc_stat(const char *text, struct st_cpu_sample *out);

/* Compute aggregate and peak-core CPU busy percentages [0.0, 100.0] between two samples. */
void st_cpu_delta_pct(const struct st_cpu_sample *prev, const struct st_cpu_sample *cur,
                      double *total_pct, double *max_core_pct);

/* Format JSON response for POST /ul. Returns length written (excluding NUL), or -1. */
int st_format_ul_json(char *buf, size_t cap, uint64_t rx_bytes, uint64_t duration_us);

/* Format JSON response for GET /stats. Returns length written (excluding NUL), or -1. */
int st_format_stats_json(char *buf, size_t cap, uint64_t dl_bytes, uint64_t ul_bytes,
                         int active_conns, uint64_t uptime_ms,
                         double cpu_pct, double cpu_max_core_pct,
                         const char *client_ip);

#endif /* LG6151M_SPEEDTEST_CORE_H */
