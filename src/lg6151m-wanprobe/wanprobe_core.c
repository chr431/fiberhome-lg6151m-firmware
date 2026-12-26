/* Pure state-machine, packet, and resolv.conf helpers for lg6151m-wanprobed.
 * MIT License.
 */
#include "wanprobe_core.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

void wp_fsm_init(struct wp_fsm *fsm, enum wp_state initial,
                 unsigned fail_thresh, unsigned recover_thresh)
{
    if (!fsm)
        return;
    fsm->state = initial;
    fsm->fail_count = 0;
    fsm->pass_count = 0;
    fsm->fail_thresh = fail_thresh ? fail_thresh : 1;
    fsm->recover_thresh = recover_thresh ? recover_thresh : 1;
}

enum wp_action wp_fsm_step(struct wp_fsm *fsm, enum wp_event ev, int backup_up)
{
    if (!fsm)
        return WP_ACT_NONE;

    switch (ev) {
    case WP_EV_PRIMARY_DOWN:
        fsm->state = WP_DOWN;
        fsm->fail_count = 0;
        fsm->pass_count = 0;
        return WP_ACT_NONE;

    case WP_EV_CARRIER_DOWN:
        fsm->pass_count = 0;
        if (backup_up) {
            if (fsm->state != WP_DEMOTED) {
                fsm->state = WP_DEMOTED;
                fsm->fail_count = fsm->fail_thresh;
                return WP_ACT_DEMOTE;
            }
            fsm->fail_count = fsm->fail_thresh;
            return WP_ACT_NONE;
        }
        fsm->state = WP_DOWN;
        fsm->fail_count = 0;
        return WP_ACT_NONE;

    case WP_EV_CARRIER_UP:
        if (fsm->state == WP_DOWN) {
            fsm->state = WP_HEALTHY;
            fsm->fail_count = 0;
            fsm->pass_count = 0;
        }
        /* If WP_DEMOTED, stay demoted until recover_thresh probes succeed. */
        return WP_ACT_NONE;

    case WP_EV_PROBE_FAIL:
        fsm->pass_count = 0;
        if (fsm->fail_count < 1000000U)
            fsm->fail_count++;
        if (fsm->state != WP_DEMOTED && fsm->fail_count >= fsm->fail_thresh) {
            fsm->state = WP_DEMOTED;
            return WP_ACT_DEMOTE;
        }
        return WP_ACT_NONE;

    case WP_EV_PROBE_OK:
        fsm->fail_count = 0;
        if (fsm->state == WP_DEMOTED) {
            if (fsm->pass_count < 1000000U)
                fsm->pass_count++;
            if (fsm->pass_count >= fsm->recover_thresh) {
                fsm->state = WP_HEALTHY;
                fsm->pass_count = 0;
                return WP_ACT_RECOVER;
            }
            return WP_ACT_NONE;
        }
        fsm->state = WP_HEALTHY;
        fsm->pass_count = 0;
        return WP_ACT_NONE;
    }

    return WP_ACT_NONE;
}

const char *wp_state_name(enum wp_state st)
{
    switch (st) {
    case WP_HEALTHY: return "healthy";
    case WP_DEMOTED: return "demoted";
    case WP_DOWN:
    default:
        return "down";
    }
}

uint16_t wp_icmp_checksum(const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t sum = 0;

    while (len > 1) {
        sum += ((uint32_t)p[0] << 8) | (uint32_t)p[1];
        p += 2;
        len -= 2;
    }
    if (len == 1)
        sum += (uint32_t)p[0] << 8;

    while (sum >> 16)
        sum = (sum & 0xffffU) + (sum >> 16);

    return (uint16_t)(~sum & 0xffffU);
}

size_t wp_icmp_build_echo(uint8_t *out, size_t cap,
                          uint16_t id, uint16_t seq, uint64_t ts_ms)
{
    uint16_t csum;
    size_t i;

    if (!out || cap < 16)
        return 0;

    memset(out, 0, 16);
    out[0] = 8; /* Echo Request */
    out[1] = 0;
    out[4] = (uint8_t)(id >> 8);
    out[5] = (uint8_t)(id & 0xffU);
    out[6] = (uint8_t)(seq >> 8);
    out[7] = (uint8_t)(seq & 0xffU);
    for (i = 0; i < 8; i++)
        out[8 + i] = (uint8_t)((ts_ms >> (56 - i * 8)) & 0xffU);

    csum = wp_icmp_checksum(out, 16);
    out[2] = (uint8_t)(csum >> 8);
    out[3] = (uint8_t)(csum & 0xffU);
    return 16;
}

int wp_icmp_match_reply(const uint8_t *pkt, size_t len,
                        uint16_t expect_id, uint16_t expect_seq,
                        uint32_t *src_ip_out)
{
    size_t ihl;
    uint16_t got_id, got_seq;

    if (!pkt || len < 28)
        return 0;
    if ((pkt[0] >> 4) != 4)
        return 0;

    ihl = (size_t)(pkt[0] & 0x0fU) * 4;
    if (ihl < 20 || len < ihl + 8)
        return 0;
    if (pkt[9] != 1) /* IPPROTO_ICMP */
        return 0;

    if (pkt[ihl] != 0 || pkt[ihl + 1] != 0) /* Echo Reply */
        return 0;

    got_id = (uint16_t)(((uint16_t)pkt[ihl + 4] << 8) | pkt[ihl + 5]);
    got_seq = (uint16_t)(((uint16_t)pkt[ihl + 6] << 8) | pkt[ihl + 7]);
    if (got_id != expect_id || got_seq != expect_seq)
        return 0;

    if (src_ip_out) {
        uint32_t ip;
        memcpy(&ip, pkt + 12, 4);
        *src_ip_out = ip;
    }
    return 1;
}

size_t wp_dns_build_probe(uint8_t *out, size_t cap, uint16_t txid)
{
    /* RFC 6761 reserved '.invalid' A IN query: compatible with ISP resolvers
     * and stub proxies (e.g. Windows ICS, dnsmasq) that stall on root '.' NS. */
    static const uint8_t qbody[19] = {
        5, 'p', 'r', 'o', 'b', 'e',
        7, 'i', 'n', 'v', 'a', 'l', 'i', 'd',
        0,
        0x00, 0x01, /* QTYPE: A (1) */
        0x00, 0x01  /* QCLASS: IN (1) */
    };

    if (!out || cap < 31)
        return 0;

    out[0] = (uint8_t)(txid >> 8);
    out[1] = (uint8_t)(txid & 0xffU);
    out[2] = 0x01; /* RD=1 */
    out[3] = 0x00;
    out[4] = 0x00; /* QDCOUNT=1 */
    out[5] = 0x01;
    out[6] = 0x00; /* ANCOUNT=0 */
    out[7] = 0x00;
    out[8] = 0x00; /* NSCOUNT=0 */
    out[9] = 0x00;
    out[10] = 0x00; /* ARCOUNT=0 */
    out[11] = 0x00;
    memcpy(out + 12, qbody, sizeof qbody);
    return 31;
}

int wp_dns_match_reply(const uint8_t *pkt, size_t len, uint16_t expect_txid)
{
    uint16_t got_txid;

    if (!pkt || len < 12)
        return 0;
    got_txid = (uint16_t)(((uint16_t)pkt[0] << 8) | pkt[1]);
    if (got_txid != expect_txid)
        return 0;
    if ((pkt[2] & 0x80U) == 0) /* QR must be 1 (response) */
        return 0;
    return 1;
}

int wp_is_valid_ipv4(const char *s)
{
    int parts = 0;
    const char *p = s;

    if (!s || !*s)
        return 0;

    while (parts < 4) {
        unsigned val = 0;
        int digits = 0;
        if (!isdigit((unsigned char)*p))
            return 0;
        while (isdigit((unsigned char)*p)) {
            val = val * 10U + (unsigned)(*p - '0');
            if (val > 255U)
                return 0;
            digits++;
            p++;
        }
        if (digits == 0)
            return 0;
        parts++;
        if (parts < 4) {
            if (*p != '.')
                return 0;
            p++;
        }
    }
    return *p == '\0';
}

size_t wp_parse_resolv_iface(const char *text, const char *iface,
                             char out[][16], size_t max_out)
{
    const char *p = text;
    int in_iface = 0;
    size_t count = 0;
    size_t iface_len;

    if (!text || !iface || !*iface || !out || max_out == 0)
        return 0;

    iface_len = strlen(iface);

    while (*p && count < max_out) {
        const char *eol = p;
        char line[128];
        size_t len, i;

        while (*eol && *eol != '\n')
            eol++;
        len = (size_t)(eol - p);
        if (len >= sizeof line)
            len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t'))
            line[--len] = '\0';

        i = 0;
        while (line[i] == ' ' || line[i] == '\t')
            i++;

        if (strncmp(line + i, "# Interface ", 12) == 0) {
            const char *name = line + i + 12;
            while (*name == ' ' || *name == '\t')
                name++;
            in_iface = (strncmp(name, iface, iface_len) == 0 &&
                        (name[iface_len] == '\0' || name[iface_len] == ' ' || name[iface_len] == '\t'));
        } else if (in_iface && strncmp(line + i, "nameserver", 10) == 0 &&
                   (line[i + 10] == ' ' || line[i + 10] == '\t')) {
            const char *tok = line + i + 10;
            char addr[16];
            size_t alen = 0;
            int dup = 0;
            size_t j;

            while (*tok == ' ' || *tok == '\t')
                tok++;
            while (*tok && *tok != ' ' && *tok != '\t' && *tok != '#' && alen < sizeof addr - 1)
                addr[alen++] = *tok++;
            addr[alen] = '\0';

            if (wp_is_valid_ipv4(addr) && strncmp(addr, "127.", 4) != 0) {
                for (j = 0; j < count; j++) {
                    if (strcmp(out[j], addr) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    memcpy(out[count], addr, alen + 1);
                    count++;
                }
            }
        }

        p = (*eol == '\n') ? eol + 1 : eol;
    }

    return count;
}

size_t wp_build_weighted_slots(const unsigned *weights, const int *healthy,
                               size_t count, size_t *slots_out, size_t max_slots)
{
    unsigned rem[WP_MAX_MEMBERS];
    size_t n = count > WP_MAX_MEMBERS ? WP_MAX_MEMBERS : count;
    size_t emitted = 0;
    size_t i;

    if (!weights || !healthy || !slots_out || max_slots == 0 || n == 0)
        return 0;

    for (i = 0; i < n; i++) {
        if (!healthy[i] || weights[i] == 0)
            rem[i] = 0;
        else if (weights[i] > 10U)
            rem[i] = 10U;
        else
            rem[i] = weights[i];
    }

    while (emitted < max_slots) {
        int any = 0;
        for (i = 0; i < n && emitted < max_slots; i++) {
            if (rem[i] > 0) {
                slots_out[emitted++] = i;
                rem[i]--;
                any = 1;
            }
        }
        if (!any)
            break;
    }

    return emitted;
}

static int wp_valid_iface_name(const char *s)
{
    size_t len = 0;
    if (!s || !*s)
        return 0;
    while (s[len]) {
        unsigned char c = (unsigned char)s[len];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
            return 0;
        len++;
        if (len >= 32)
            return 0;
    }
    return 1;
}

static int wp_valid_dev_name(const char *s)
{
    size_t len = 0;
    if (!s)
        return 0;
    while (s[len]) {
        unsigned char c = (unsigned char)s[len];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-')
            return 0;
        len++;
        if (len >= 32)
            return 0;
    }
    return 1;
}

static int wp_parse_strict_uint(const char *s, unsigned *out)
{
    unsigned long v = 0;
    const char *p = s;

    if (!s || !*s)
        return -1;
    while (*p) {
        if (!isdigit((unsigned char)*p))
            return -1;
        v = v * 10UL + (unsigned long)(*p - '0');
        if (v > 65535UL)
            return -1;
        p++;
    }
    *out = (unsigned)v;
    return 0;
}

static int wp_parse_strict_hex32(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v;

    if (!s || !*s)
        return -1;
    if (s[0] == '-' || s[0] == '+')
        return -1;
    if (isspace((unsigned char)s[0]))
        return -1;
    v = strtoul(s, &end, 16);
    if (!end || *end != '\0' || v == 0 || v > 0xffffffffUL)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

const char *wp_role_name(enum wp_role r)
{
    switch (r) {
    case WP_ROLE_ACTIVE: return "active";
    case WP_ROLE_STANDBY: return "standby";
    case WP_ROLE_DISABLED:
    default:
        return "disabled";
    }
}

size_t wp_select_egress(const struct wp_member_spec *specs,
                        const enum wp_state *states,
                        size_t count, int *selected_out)
{
    size_t n = count > WP_MAX_MEMBERS ? WP_MAX_MEMBERS : count;
    size_t i, active_cnt = 0;
    size_t best_standby = n;
    unsigned best_prio = 0;

    if (!specs || !states || !selected_out)
        return 0;

    for (i = 0; i < n; i++)
        selected_out[i] = 0;

    /* Pass 1: all healthy, up, active members with weight > 0. */
    for (i = 0; i < n; i++) {
        if (specs[i].role == WP_ROLE_ACTIVE &&
            specs[i].up &&
            states[i] == WP_HEALTHY &&
            specs[i].weight > 0) {
            selected_out[i] = 1;
            active_cnt++;
        }
    }
    if (active_cnt > 0)
        return active_cnt;

    /* Pass 2: lowest-priority healthy, up, standby member (ties broken by index). */
    for (i = 0; i < n; i++) {
        if (specs[i].role == WP_ROLE_STANDBY &&
            specs[i].up &&
            states[i] == WP_HEALTHY) {
            if (best_standby == n || specs[i].priority < best_prio) {
                best_standby = i;
                best_prio = specs[i].priority;
            }
        }
    }
    if (best_standby < n) {
        selected_out[best_standby] = 1;
        return 1;
    }

    return 0;
}

static int wp_parse_role(const char *s, enum wp_role *out)
{
    if (!s || !out)
        return -1;
    if (strcmp(s, "active") == 0) {
        *out = WP_ROLE_ACTIVE;
        return 0;
    }
    if (strcmp(s, "standby") == 0) {
        *out = WP_ROLE_STANDBY;
        return 0;
    }
    if (strcmp(s, "disabled") == 0) {
        *out = WP_ROLE_DISABLED;
        return 0;
    }
    return -1;
}

int wp_parse_member_spec(const char *spec, struct wp_member_spec *out)
{
    char buf[256];
    char *fields[11];
    size_t len;
    int f = 0;
    char *p;
    unsigned up_val = 0, weight_val = 0, table_val = 0;
    unsigned prio_val = 1, metric_val = 10;
    enum wp_role role_val = WP_ROLE_ACTIVE;
    uint32_t mark_val = 0;

    if (!spec || !out)
        return -1;
    len = strlen(spec);
    if (len == 0 || len >= sizeof buf)
        return -1;
    memcpy(buf, spec, len + 1);

    fields[f++] = buf;
    for (p = buf; *p; p++) {
        if (*p == ':') {
            if (f >= 11)
                return -1;
            *p = '\0';
            fields[f++] = p + 1;
        }
    }
    if (f != 8 && f != 10 && f != 11)
        return -1;

    if (!wp_valid_iface_name(fields[0]))
        return -1;
    if (!wp_valid_dev_name(fields[1]))
        return -1;
    if (fields[2][0] && !wp_is_valid_ipv4(fields[2]))
        return -1;
    if (fields[3][0] && !wp_is_valid_ipv4(fields[3]))
        return -1;
    if (wp_parse_strict_uint(fields[4], &up_val) != 0 || up_val > 1U)
        return -1;
    if (wp_parse_strict_uint(fields[5], &weight_val) != 0 || weight_val > 10U)
        return -1;
    if (wp_parse_strict_uint(fields[6], &table_val) != 0 || table_val < 100U || table_val > 250U)
        return -1;
    if (wp_parse_strict_hex32(fields[7], &mark_val) != 0)
        return -1;

    if (f == 8) {
        role_val = weight_val > 0 ? WP_ROLE_ACTIVE : WP_ROLE_DISABLED;
        prio_val = 1U;
        metric_val = 10U;
    } else {
        if (wp_parse_role(fields[8], &role_val) != 0)
            return -1;
        if (wp_parse_strict_uint(fields[9], &prio_val) != 0 || prio_val < 1U || prio_val > 100U)
            return -1;
        if (f == 11) {
            if (wp_parse_strict_uint(fields[10], &metric_val) != 0 || metric_val > 99U)
                return -1;
        } else {
            metric_val = (role_val == WP_ROLE_STANDBY) ? (20U + prio_val * 10U) : 10U;
        }
    }

    memset(out, 0, sizeof *out);
    memcpy(out->iface, fields[0], strlen(fields[0]) + 1);
    memcpy(out->dev, fields[1], strlen(fields[1]) + 1);
    if (fields[2][0])
        memcpy(out->gw, fields[2], strlen(fields[2]) + 1);
    if (fields[3][0])
        memcpy(out->ip, fields[3], strlen(fields[3]) + 1);
    out->up = (int)up_val;
    out->weight = weight_val;
    out->table_id = table_val;
    out->mark = mark_val;
    out->role = role_val;
    out->priority = prio_val;
    out->base_metric = metric_val;
    return 0;
}
