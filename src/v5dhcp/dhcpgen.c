/* dhcpgen - dnsmasq config generator and validator. MIT. */
#define _GNU_SOURCE
#include "dhcpgen.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netjson.h"

static int dhcp_fail(struct dhcp_model *m, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m->err, sizeof(m->err), fmt, ap);
    va_end(ap);
    return -1;
}

void dhcp_init(struct dhcp_model *m)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->schema, sizeof(m->schema), "%s", "v5.dhcp.v1");
    snprintf(m->domain, sizeof(m->domain), "%s", "lan");
    snprintf(m->bind_mode, sizeof(m->bind_mode), "%s", "dynamic");
    m->all_servers = 1;
    m->authoritative = 1;
    m->log_dhcp = 1;
    m->cache_size = 1000;
    m->local_ttl = 0;
    m->domain_needed = 1;
    m->bogus_priv = 1;
    m->no_resolv = 1;
    snprintf(m->lease_file, sizeof(m->lease_file), "%s", "/data/v5/dnsmasq.leases");
    snprintf(m->pid_file, sizeof(m->pid_file), "%s", "/data/v5/run/dnsmasq.pid");
    snprintf(m->conf_dir, sizeof(m->conf_dir), "%s", "/data/v5/dnsmasq.d");
    snprintf(m->dnsmasq_path, sizeof(m->dnsmasq_path), "%s", "/usr/sbin/dnsmasq");
}

static int parse_num(const struct jval *o, const char *key, long long def, long long *out)
{
    struct jval *v = jobj_get(o, key);
    long long n = 0;
    const char *s = NULL;
    if (v == NULL) {
        *out = def;
        return 0;
    }
    if (jint(v, &n) == 0) {
        *out = n;
        return 0;
    }
    if (jstr(v, &s) == 0) {
        char *end = NULL;
        n = strtoll(s, &end, 0);
        if (end != NULL && *end == '\0') {
            *out = n;
            return 0;
        }
    }
    return -1;
}

static int ipv4_parse(const char *text, struct in_addr *out)
{
    return (text != NULL && inet_pton(AF_INET, text, out) == 1) ? 0 : -1;
}

static int ipv4_valid(const char *text)
{
    struct in_addr a;
    return ipv4_parse(text, &a) == 0;
}

static unsigned ipv4_host(const struct in_addr *a)
{
    return ntohl(a->s_addr);
}

static void ipv4_text(unsigned host, char *out, size_t outsz)
{
    struct in_addr a;
    a.s_addr = htonl(host);
    (void)inet_ntop(AF_INET, &a, out, (socklen_t)outsz);
}

static int ipv6_parse(const char *text, struct in6_addr *out)
{
    return (text != NULL && inet_pton(AF_INET6, text, out) == 1) ? 0 : -1;
}

static int ipv6_valid(const char *text)
{
    struct in6_addr a;
    return ipv6_parse(text, &a) == 0;
}

/* True when the first /prefix bits of a and b agree: the test a v6 pool needs
 * and the one inet_pton does not give it. */
static int ipv6_same_prefix(const struct in6_addr *a, const struct in6_addr *b, int prefix)
{
    int whole = prefix / 8;
    int bits = prefix % 8;

    if (memcmp(a->s6_addr, b->s6_addr, (size_t)whole) != 0) {
        return 0;
    }
    if (bits == 0) {
        return 1;
    }
    return (a->s6_addr[whole] & (0xff << (8 - bits))) == (b->s6_addr[whole] & (0xff << (8 - bits)));
}

static void prefix_mask(int prefix, char *out, size_t outsz)
{
    unsigned mask = prefix <= 0 ? 0u : (prefix >= 32 ? 0xffffffffu : (0xffffffffu << (32 - prefix)));
    ipv4_text(mask, out, outsz);
}

static int lease_time_valid(const char *s)
{
    size_t n;
    char last;
    if (s == NULL) {
        return 0;
    }
    if (strcmp(s, "infinite") == 0) {
        return 1;
    }
    n = strlen(s);
    if (n == 0 || n > 12) {
        return 0;
    }
    last = s[n - 1];
    if (last == 's' || last == 'm' || last == 'h' || last == 'd' || last == 'w') {
        n--;
    }
    if (n == 0) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
    }
    return 1;
}

static int mac_valid(const char *s)
{
    size_t n;
    if (s == NULL) {
        return 0;
    }
    n = strlen(s);
    if (n != 17) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if ((i % 3) == 2) {
            if (s[i] != ':' && s[i] != '-') {
                return 0;
            }
        } else if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') ||
                     (s[i] >= 'A' && s[i] <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

static int label_valid(const char *s, size_t maxlen)
{
    size_t n, start = 0;
    if (s == NULL) {
        return 0;
    }
    n = strlen(s);
    if (n == 0 || n >= maxlen) {
        return 0;
    }
    for (size_t i = 0; i <= n; i++) {
        char c = i < n ? s[i] : '.';
        if (c == '.') {
            size_t len = i - start;
            if (len == 0 || len > 63) {
                return 0;
            }
            if (s[start] == '-' || s[i - 1] == '-') {
                return 0;
            }
            start = i + 1;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-')) {
            return 0;
        }
    }
    return 1;
}

/* A v6 pool is the LAN's ULA. Three modes, and the model says which: "slaac"
 * (the default) is RA with the A-flag plus RDNSS, which is the only one Android
 * honours and the one that needs no DHCPv6 state at all; "ra-stateless" keeps
 * SLAAC and sets the O-flag, so a client may ask for the DNS option over
 * DHCPv6 and get an answer instead of silence; "stateful" hands out addresses
 * from an explicit range and asks clients to talk DHCPv6 (M-flag).
 * All need the interface, not a netmask: dnsmasq builds its own prefixes from
 * the interface's configured addresses. */
static int parse_pool_v6(struct dhcp_model *m, const struct jval *o, const char *ctx,
                         struct dhcp_pool *p)
{
    const char *network = jobj_str(o, "network", NULL);
    const char *start = jobj_str(o, "range_start", NULL);
    const char *end = jobj_str(o, "range_end", NULL);
    const char *mode = jobj_str(o, "mode", "slaac");
    struct in6_addr net_a, start_a, end_a;
    long long prefix = -1;
    long long ra_lifetime = 0;
    const struct jval *dns;

    if (ipv6_parse(network, &net_a) != 0) {
        return dhcp_fail(m, "%s: invalid network", ctx);
    }
    if (parse_num(o, "prefix", -1, &prefix) != 0 || prefix < 48 || prefix > 64) {
        return dhcp_fail(m, "%s: an IPv6 pool prefix must be within [48,64]", ctx);
    }
    p->family = AF_INET6;
    p->prefix = (int)prefix;
    if (inet_ntop(AF_INET6, &net_a, p->network, sizeof(p->network)) == NULL) {
        return dhcp_fail(m, "%s: invalid network", ctx);
    }
    if (strcmp(mode, "slaac") != 0 && strcmp(mode, "ra-stateless") != 0 &&
        strcmp(mode, "stateful") != 0) {
        return dhcp_fail(m, "%s: mode must be slaac|ra-stateless|stateful", ctx);
    }
    snprintf(p->mode, sizeof(p->mode), "%s", mode);
    p->ra = 1;
    snprintf(p->lease_time, sizeof(p->lease_time), "%s", jobj_str(o, "lease_time", "12h"));
    if (!lease_time_valid(p->lease_time)) {
        return dhcp_fail(m, "%s: invalid lease_time", ctx);
    }
    if (parse_num(o, "ra_lifetime", 1800, &ra_lifetime) != 0 || ra_lifetime < 0 ||
        ra_lifetime > 86400) {
        return dhcp_fail(m, "%s: invalid ra_lifetime", ctx);
    }
    p->ra_lifetime = (int)ra_lifetime;
    if (strcmp(mode, "stateful") == 0) {
        if (ipv6_parse(start, &start_a) != 0 || ipv6_parse(end, &end_a) != 0) {
            return dhcp_fail(m, "%s: a stateful v6 pool needs range_start and range_end", ctx);
        }
        if (!ipv6_same_prefix(&start_a, &net_a, (int)prefix) ||
            !ipv6_same_prefix(&end_a, &net_a, (int)prefix)) {
            return dhcp_fail(m, "%s: range is outside network %s/%d", ctx, p->network, p->prefix);
        }
        if (memcmp(&start_a, &end_a, sizeof(start_a)) > 0) {
            return dhcp_fail(m, "%s: range_start is above range_end", ctx);
        }
        snprintf(p->range_start, sizeof(p->range_start), "%s", start);
        snprintf(p->range_end, sizeof(p->range_end), "%s", end);
    } else if (start != NULL || end != NULL) {
        return dhcp_fail(m, "%s: a %s pool takes no range; dnsmasq derives it", ctx, mode);
    }
    dns = jobj_arr(o, "dns");
    for (size_t i = 0; i < jarr_len(dns); i++) {
        const char *s = NULL;
        if (jstr(jarr_at(dns, i), &s) != 0 || !ipv6_valid(s)) {
            return dhcp_fail(m, "%s: invalid IPv6 dns address", ctx);
        }
        if (p->ndns >= DHCP_MAX_DNS) {
            return dhcp_fail(m, "%s: too many dns addresses", ctx);
        }
        snprintf(p->dns[p->ndns], sizeof(p->dns[0]), "%s", s);
        p->ndns++;
    }
    m->npools++;
    return 0;
}

static int parse_pool(struct dhcp_model *m, const struct jval *o, const char *ctx)
{
    struct dhcp_pool *p;
    const char *name, *iface, *network, *start, *end, *gw, *domain;
    struct in_addr net_a, start_a, end_a, gw_a;
    long long prefix = -1;
    unsigned net_host, mask_host, start_host, end_host;
    const struct jval *dns;

    if (m->npools >= DHCP_MAX_POOLS) {
        return dhcp_fail(m, "%s: too many pools", ctx);
    }
    p = &m->pools[m->npools];
    memset(p, 0, sizeof(*p));
    name = jobj_str(o, "name", NULL);
    if (name == NULL || strlen(name) >= sizeof(p->name)) {
        return dhcp_fail(m, "%s: invalid pool name", ctx);
    }
    snprintf(p->name, sizeof(p->name), "%s", name);
    iface = jobj_str(o, "interface", NULL);
    if (iface == NULL || strlen(iface) >= IF_NAMESIZE) {
        return dhcp_fail(m, "%s: invalid interface", ctx);
    }
    snprintf(p->interface, sizeof(p->interface), "%s", iface);
    if (strcmp(jobj_str(o, "family", "ipv4"), "ipv6") == 0) {
        return parse_pool_v6(m, o, ctx, p);
    }
    network = jobj_str(o, "network", NULL);
    if (ipv4_parse(network, &net_a) != 0) {
        return dhcp_fail(m, "%s: invalid network", ctx);
    }
    if (parse_num(o, "prefix", -1, &prefix) != 0 || prefix < 8 || prefix > 30) {
        return dhcp_fail(m, "%s: prefix must be within [8,30]", ctx);
    }
    p->family = AF_INET;
    p->prefix = (int)prefix;
    mask_host = prefix >= 32 ? 0xffffffffu : (0xffffffffu << (32 - prefix));
    net_host = ipv4_host(&net_a) & mask_host;
    ipv4_text(net_host, p->network, sizeof(p->network));
    prefix_mask((int)prefix, p->netmask, sizeof(p->netmask));
    start = jobj_str(o, "range_start", NULL);
    end = jobj_str(o, "range_end", NULL);
    if (ipv4_parse(start, &start_a) != 0 || ipv4_parse(end, &end_a) != 0) {
        return dhcp_fail(m, "%s: invalid range", ctx);
    }
    start_host = ipv4_host(&start_a);
    end_host = ipv4_host(&end_a);
    if ((start_host & mask_host) != net_host || (end_host & mask_host) != net_host) {
        return dhcp_fail(m, "%s: range is outside network %s/%d", ctx, p->network, p->prefix);
    }
    if (start_host > end_host) {
        return dhcp_fail(m, "%s: range_start is above range_end", ctx);
    }
    if (start_host == net_host || end_host == (net_host | ~mask_host)) {
        return dhcp_fail(m, "%s: range must not include network/broadcast address", ctx);
    }
    snprintf(p->range_start, sizeof(p->range_start), "%s", start);
    snprintf(p->range_end, sizeof(p->range_end), "%s", end);
    snprintf(p->lease_time, sizeof(p->lease_time), "%s", jobj_str(o, "lease_time", "12h"));
    if (!lease_time_valid(p->lease_time)) {
        return dhcp_fail(m, "%s: invalid lease_time", ctx);
    }
    gw = jobj_str(o, "gateway", NULL);
    if (gw != NULL) {
        if (ipv4_parse(gw, &gw_a) != 0) {
            return dhcp_fail(m, "%s: invalid gateway", ctx);
        }
        if ((ipv4_host(&gw_a) & mask_host) != net_host) {
            return dhcp_fail(m, "%s: gateway is outside network", ctx);
        }
        snprintf(p->gateway, sizeof(p->gateway), "%s", gw);
    }
    dns = jobj_arr(o, "dns");
    for (size_t i = 0; i < jarr_len(dns); i++) {
        const char *s = NULL;
        if (jstr(jarr_at(dns, i), &s) != 0 || !ipv4_valid(s)) {
            return dhcp_fail(m, "%s: invalid dns address", ctx);
        }
        if (p->ndns >= DHCP_MAX_DNS) {
            return dhcp_fail(m, "%s: too many dns addresses", ctx);
        }
        snprintf(p->dns[p->ndns], sizeof(p->dns[0]), "%s", s);
        p->ndns++;
    }
    domain = jobj_str(o, "domain", NULL);
    if (domain != NULL) {
        if (!label_valid(domain, sizeof(p->domain))) {
            return dhcp_fail(m, "%s: invalid domain", ctx);
        }
        snprintf(p->domain, sizeof(p->domain), "%s", domain);
    }
    m->npools++;
    return 0;
}

int dhcp_parse(struct dhcp_model *m, const char *text, size_t len, const char *origin)
{
    struct jdoc *doc;
    struct jval *root, *arr;
    char jerr[256];
    const char *schema;

    dhcp_init(m);
    doc = jparse(text, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return dhcp_fail(m, "%s: json: %s", origin, jerr);
    }
    root = jroot(doc);
    if (!jis_obj(root)) {
        jdoc_free(doc);
        return dhcp_fail(m, "%s: top level must be an object", origin);
    }
    schema = jobj_str(root, "schema", NULL);
    if (schema != NULL) {
        snprintf(m->schema, sizeof(m->schema), "%s", schema);
        if (strncmp(m->schema, "v5.dhcp.", 7) != 0) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: unexpected schema %s", origin, m->schema);
        }
    }
    {
        const char *d = jobj_str(root, "domain", "lan");
        if (!label_valid(d, sizeof(m->domain))) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: invalid domain", origin);
        }
        snprintf(m->domain, sizeof(m->domain), "%s", d);
    }
    arr = jobj_arr(root, "interfaces");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const char *s = NULL;
        if (jstr(jarr_at(arr, i), &s) != 0 || strlen(s) >= IF_NAMESIZE) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: invalid interface", origin);
        }
        if (m->ninterfaces >= DHCP_MAX_IFS) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: too many interfaces", origin);
        }
        snprintf(m->interfaces[m->ninterfaces], IF_NAMESIZE, "%s", s);
        m->ninterfaces++;
    }
    {
        const char *bm = jobj_str(root, "bind_mode", "dynamic");
        if (strcmp(bm, "dynamic") != 0 && strcmp(bm, "static") != 0) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: bind_mode must be dynamic or static", origin);
        }
        snprintf(m->bind_mode, sizeof(m->bind_mode), "%s", bm);
    }
    arr = jobj_arr(root, "pools");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        char ctx[64];
        snprintf(ctx, sizeof(ctx), "%s: pools[%zu]", origin, i);
        if (!jis_obj(jarr_at(arr, i))) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: expected object", ctx);
        }
        if (parse_pool(m, jarr_at(arr, i), ctx) != 0) {
            jdoc_free(doc);
            return -1;
        }
    }
    if (m->npools == 0) {
        jdoc_free(doc);
        return dhcp_fail(m, "%s: at least one pool is required", origin);
    }
    for (size_t i = 0; i < m->npools; i++) {
        for (size_t k = i + 1; k < m->npools; k++) {
            if (strcmp(m->pools[i].name, m->pools[k].name) == 0) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: duplicate pool %s", origin, m->pools[i].name);
            }
            if (strcmp(m->pools[i].network, m->pools[k].network) == 0 &&
                m->pools[i].prefix == m->pools[k].prefix) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: pools %s and %s share a subnet", origin,
                                 m->pools[i].name, m->pools[k].name);
            }
        }
    }
    arr = jobj_arr(root, "static_leases");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct dhcp_lease *l;
        const char *mac, *ip, *host, *pool;
        char ctx[64];

        snprintf(ctx, sizeof(ctx), "%s: static_leases[%zu]", origin, i);
        if (!jis_obj(o)) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: expected object", ctx);
        }
        if (m->nleases >= DHCP_MAX_LEASES) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: too many static leases", origin);
        }
        l = &m->leases[m->nleases];
        memset(l, 0, sizeof(*l));
        mac = jobj_str(o, "mac", NULL);
        ip = jobj_str(o, "ip", NULL);
        host = jobj_str(o, "hostname", NULL);
        pool = jobj_str(o, "pool", NULL);
        if (!mac_valid(mac)) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: invalid mac", ctx);
        }
        if (!ipv4_valid(ip)) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: invalid ip", ctx);
        }
        if (host != NULL && !label_valid(host, sizeof(l->hostname))) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: invalid hostname", ctx);
        }
        /* dnsmasq reads a hyphenated address as a hostname ("DHCP host has
         * multiple names", measured against 2.91 and the reason the rendered
         * file failed its own syntax check), so the model may write either form
         * and the render target gets the one dnsmasq parses. */
        for (size_t k = 0; mac[k] != '\0' && k + 1 < sizeof(l->mac); k++) {
            l->mac[k] = mac[k] == '-' ? ':' : mac[k];
            l->mac[k + 1] = '\0';
        }
        snprintf(l->ip, sizeof(l->ip), "%s", ip);
        if (host != NULL) {
            snprintf(l->hostname, sizeof(l->hostname), "%s", host);
        }
        if (pool != NULL) {
            int found = 0;
            snprintf(l->pool, sizeof(l->pool), "%s", pool);
            for (size_t k = 0; k < m->npools; k++) {
                if (strcmp(m->pools[k].name, l->pool) == 0) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: pool %s does not exist", ctx, l->pool);
            }
        }
        for (size_t k = 0; k < m->nleases; k++) {
            if (strcmp(m->leases[k].mac, l->mac) == 0) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: duplicate mac %s", ctx, l->mac);
            }
            if (strcmp(m->leases[k].ip, l->ip) == 0) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: duplicate ip %s", ctx, l->ip);
            }
        }
        /* A static lease must sit inside a pool subnet and outside its range. */
        {
            struct in_addr la;
            int in_pool = 0;
            if (ipv4_parse(l->ip, &la) != 0) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: invalid ip", ctx);
            }
            for (size_t k = 0; k < m->npools; k++) {
                const struct dhcp_pool *p = &m->pools[k];
                struct in_addr na, sa, ea;
                unsigned mask;
                if (l->pool[0] != '\0' && strcmp(l->pool, p->name) != 0) {
                    continue;
                }
                if (ipv4_parse(p->network, &na) != 0 || ipv4_parse(p->range_start, &sa) != 0 ||
                    ipv4_parse(p->range_end, &ea) != 0) {
                    continue;
                }
                mask = p->prefix >= 32 ? 0xffffffffu : (0xffffffffu << (32 - p->prefix));
                if ((ipv4_host(&la) & mask) != (ipv4_host(&na) & mask)) {
                    continue;
                }
                in_pool = 1;
                if (ipv4_host(&la) >= ipv4_host(&sa) && ipv4_host(&la) <= ipv4_host(&ea)) {
                    jdoc_free(doc);
                    return dhcp_fail(m, "%s: static ip %s is inside the dynamic range of %s", ctx,
                                     l->ip, p->name);
                }
            }
            if (!in_pool) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: static ip %s is outside every pool subnet", ctx, l->ip);
            }
        }
        m->nleases++;
    }
    arr = jobj_arr(root, "upstream");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct dhcp_upstream *u;
        const char *addr, *dom;
        char ctx[64];

        snprintf(ctx, sizeof(ctx), "%s: upstream[%zu]", origin, i);
        if (!jis_obj(o)) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: expected object", ctx);
        }
        if (m->nupstream >= DHCP_MAX_UPSTREAM) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: too many upstream servers", origin);
        }
        u = &m->upstream[m->nupstream];
        memset(u, 0, sizeof(*u));
        addr = jobj_str(o, "address", NULL);
        if (!ipv4_valid(addr)) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: invalid upstream address", ctx);
        }
        snprintf(u->address, sizeof(u->address), "%s", addr);
        dom = jobj_str(o, "domain", NULL);
        if (dom != NULL) {
            if (!label_valid(dom, sizeof(u->domain))) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: invalid upstream domain", ctx);
            }
            snprintf(u->domain, sizeof(u->domain), "%s", dom);
        }
        m->nupstream++;
    }
    if (m->nupstream == 0) {
        jdoc_free(doc);
        return dhcp_fail(m, "%s: at least one upstream server is required", origin);
    }
    {
        const struct jval *o = jobj_obj(root, "options");
        long long v = 0;
        m->all_servers = jobj_bool(o, "all_servers", 1);
        m->authoritative = jobj_bool(o, "authoritative", 1);
        m->log_dhcp = jobj_bool(o, "log_dhcp", 1);
        m->domain_needed = jobj_bool(o, "domain_needed", 1);
        m->bogus_priv = jobj_bool(o, "bogus_priv", 1);
        m->no_resolv = jobj_bool(o, "no_resolv", 1);
        if (parse_num(o, "cache_size", 1000, &v) != 0 || v < 0 || v > 100000) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: invalid cache_size", origin);
        }
        m->cache_size = (int)v;
        if (parse_num(o, "local_ttl", 0, &v) != 0 || v < 0 || v > 86400) {
            jdoc_free(doc);
            return dhcp_fail(m, "%s: invalid local_ttl", origin);
        }
        m->local_ttl = (int)v;
    }
    {
        const char *p = jobj_str(root, "lease_file", NULL);
        if (p != NULL) {
            if (strlen(p) >= sizeof(m->lease_file)) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: lease_file too long", origin);
            }
            snprintf(m->lease_file, sizeof(m->lease_file), "%s", p);
        }
        p = jobj_str(root, "pid_file", NULL);
        if (p != NULL) {
            if (strlen(p) >= sizeof(m->pid_file)) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: pid_file too long", origin);
            }
            snprintf(m->pid_file, sizeof(m->pid_file), "%s", p);
        }
        p = jobj_str(root, "conf_dir", NULL);
        if (p != NULL) {
            if (strlen(p) >= sizeof(m->conf_dir)) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: conf_dir too long", origin);
            }
            snprintf(m->conf_dir, sizeof(m->conf_dir), "%s", p);
        }
        p = jobj_str(root, "dnsmasq_path", NULL);
        if (p != NULL) {
            if (strchr(p, ' ') != NULL || strlen(p) >= sizeof(m->dnsmasq_path)) {
                jdoc_free(doc);
                return dhcp_fail(m, "%s: invalid dnsmasq_path", origin);
            }
            snprintf(m->dnsmasq_path, sizeof(m->dnsmasq_path), "%s", p);
        }
    }
    jdoc_free(doc);
    return 0;
}

int dhcp_parse_file(struct dhcp_model *m, const char *path)
{
    char jerr[320];
    struct jdoc *doc = jparse_file(path, jerr, sizeof(jerr));
    FILE *fp;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    int rc;

    if (doc == NULL) {
        dhcp_init(m);
        return dhcp_fail(m, "%s", jerr);
    }
    jdoc_free(doc);
    fp = fopen(path, "rb");
    if (fp == NULL) {
        dhcp_init(m);
        return dhcp_fail(m, "%s: cannot open", path);
    }
    for (;;) {
        size_t n;
        if (len + 4096 + 1 > cap) {
            size_t ncap = cap ? cap * 2 : 8192;
            char *nb = realloc(buf, ncap);
            if (nb == NULL) {
                free(buf);
                fclose(fp);
                dhcp_init(m);
                return dhcp_fail(m, "out of memory");
            }
            buf = nb;
            cap = ncap;
        }
        n = fread(buf + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0) {
            break;
        }
    }
    fclose(fp);
    if (buf == NULL) {
        dhcp_init(m);
        return dhcp_fail(m, "%s: empty", path);
    }
    rc = dhcp_parse(m, buf, len, path);
    free(buf);
    return rc;
}

struct rbuf {
    char *buf;
    size_t len;
    size_t cap;
    int err;
};

static void rb_init(struct rbuf *r, char *out, size_t outsz)
{
    r->buf = out;
    r->len = 0;
    r->cap = outsz;
    r->err = 0;
    if (outsz > 0) {
        out[0] = '\0';
    }
}

static void rb_add(struct rbuf *r, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (r->err || r->len + 1 >= r->cap) {
        r->err = 1;
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(r->buf + r->len, r->cap - r->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= r->cap - r->len) {
        r->err = 1;
        return;
    }
    r->len += (size_t)n;
}

int dhcp_render(const struct dhcp_model *m, char *out, size_t outsz)
{
    struct rbuf r;
    rb_init(&r, out, outsz);
    rb_add(&r, "# generated by v5dhcp %s - do not edit\n", "0.1.0");
    rb_add(&r, "conf-dir=%s,*.conf\n", m->conf_dir);
    rb_add(&r, "pid-file=%s\n", m->pid_file);
    rb_add(&r, "dhcp-leasefile=%s\n", m->lease_file);
    /* The image has no privilege-drop target and DHCP needs the raw sockets, so
     * the daemon stays root - stated here rather than left to dnsmasq's default
     * lookup of a "dnsmasq" user this rootfs does not have. */
    rb_add(&r, "user=root\n");
    if (m->no_resolv) {
        rb_add(&r, "no-resolv\n");
    }
    if (m->domain_needed) {
        rb_add(&r, "domain-needed\n");
    }
    if (m->bogus_priv) {
        rb_add(&r, "bogus-priv\n");
    }
    if (strcmp(m->bind_mode, "dynamic") == 0) {
        rb_add(&r, "bind-dynamic\n");
    } else {
        rb_add(&r, "bind-interfaces\n");
    }
    rb_add(&r, "domain=%s\n", m->domain);
    rb_add(&r, "local=/%s/\n", m->domain);
    if (m->authoritative) {
        rb_add(&r, "dhcp-authoritative\n");
    }
    if (m->log_dhcp) {
        rb_add(&r, "log-dhcp\n");
    }
    rb_add(&r, "cache-size=%d\n", m->cache_size);
    if (m->local_ttl > 0) {
        rb_add(&r, "local-ttl=%d\n", m->local_ttl);
    }
    for (size_t i = 0; i < m->ninterfaces; i++) {
        rb_add(&r, "interface=%s\n", m->interfaces[i]);
    }
    for (size_t i = 0; i < m->nupstream; i++) {
        if (m->upstream[i].domain[0] != '\0') {
            rb_add(&r, "server=/%s/%s\n", m->upstream[i].domain, m->upstream[i].address);
        } else {
            rb_add(&r, "server=%s\n", m->upstream[i].address);
        }
    }
    if (m->all_servers && m->nupstream > 1) {
        rb_add(&r, "all-servers\n");
    }
    {
        int any_v6 = 0;
        for (size_t i = 0; i < m->npools; i++) {
            if (m->pools[i].family == AF_INET6 && m->pools[i].ra) {
                any_v6 = 1;
            }
        }
        if (any_v6) {
            rb_add(&r, "enable-ra\n");
        }
    }
    for (size_t i = 0; i < m->npools; i++) {
        const struct dhcp_pool *p = &m->pools[i];
        if (p->family == AF_INET6) {
            /* slaac: dnsmasq derives the prefix from the interface and answers
             * RS with A=1 + RDNSS, so a client needs no DHCPv6 exchange at all;
             * ra-stateless: the same range with the O-flag, which is what turns
             * the option6:dns-server line below into an answer rather than dead
             * configuration - a client that ignores RDNSS can ask for it;
             * stateful: an explicit range with the M-flag. ra-lifetime is a
             * global in dnsmasq, so one line covers every v6 pool. */
            if (strcmp(p->mode, "stateful") == 0) {
                rb_add(&r, "dhcp-range=set:%s,%s,%s,%d,%s\n", p->name, p->range_start,
                       p->range_end, p->prefix, p->lease_time);
            } else {
                rb_add(&r, "dhcp-range=set:%s,::,constructor:%s,%s\n", p->name, p->interface,
                       p->mode);
                rb_add(&r, "ra-param=%s,high,%d,%d\n", p->interface, 60, p->ra_lifetime);
            }
            if (p->ndns > 0) {
                rb_add(&r, "dhcp-option=tag:%s,option6:dns-server", p->name);
                for (size_t k = 0; k < p->ndns; k++) {
                    rb_add(&r, "%s[%s]", k == 0 ? "," : ",", p->dns[k]);
                }
                rb_add(&r, "\n");
            }
            continue;
        }
        rb_add(&r, "dhcp-range=set:%s,%s,%s,%s,%s\n", p->name, p->range_start, p->range_end,
               p->netmask, p->lease_time);
        if (p->gateway[0] != '\0') {
            rb_add(&r, "dhcp-option=tag:%s,3,%s\n", p->name, p->gateway);
        }
        if (p->ndns > 0) {
            rb_add(&r, "dhcp-option=tag:%s,6", p->name);
            for (size_t k = 0; k < p->ndns; k++) {
                rb_add(&r, "%s%s", k == 0 ? "," : ",", p->dns[k]);
            }
            rb_add(&r, "\n");
        }
        if (p->domain[0] != '\0') {
            rb_add(&r, "dhcp-option=tag:%s,15,%s\n", p->name, p->domain);
        }
        if (p->interface[0] != '\0') {
            rb_add(&r, "dhcp-option=tag:%s,252,\"http://%s/\"\n", p->name, p->interface);
        }
    }
    for (size_t i = 0; i < m->nleases; i++) {
        const struct dhcp_lease *l = &m->leases[i];
        if (l->pool[0] != '\0') {
            if (l->hostname[0] != '\0') {
                rb_add(&r, "dhcp-host=%s,set:%s,%s,%s\n", l->mac, l->pool, l->ip, l->hostname);
            } else {
                rb_add(&r, "dhcp-host=%s,set:%s,%s\n", l->mac, l->pool, l->ip);
            }
        } else if (l->hostname[0] != '\0') {
            rb_add(&r, "dhcp-host=%s,%s,%s\n", l->mac, l->ip, l->hostname);
        } else {
            rb_add(&r, "dhcp-host=%s,%s\n", l->mac, l->ip);
        }
    }
    if (r.err) {
        return -1;
    }
    return 0;
}

int dhcp_model_json(const struct dhcp_model *m, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.dhcp.model.v1") != 0 ||
        jb_kv_str(&b, "domain", m->domain) != 0 ||
        jb_kv_str(&b, "bind_mode", m->bind_mode) != 0 ||
        jb_kv_int(&b, "pools", (long long)m->npools) != 0 ||
        jb_kv_int(&b, "static_leases", (long long)m->nleases) != 0 ||
        jb_kv_int(&b, "upstream", (long long)m->nupstream) != 0 ||
        jb_kv_bool(&b, "all_servers", m->all_servers) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "pool_detail") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < m->npools; i++) {
            const struct dhcp_pool *p = &m->pools[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "name", p->name) != 0 ||
                jb_kv_str(&b, "interface", p->interface) != 0 ||
                jb_kv_str(&b, "family", p->family == AF_INET6 ? "ipv6" : "ipv4") != 0 ||
                jb_kv_str(&b, "mode", p->mode) != 0 ||
                jb_kv_str(&b, "network", p->network) != 0 ||
                jb_kv_int(&b, "prefix", p->prefix) != 0 ||
                jb_kv_str(&b, "range_start", p->range_start) != 0 ||
                jb_kv_str(&b, "range_end", p->range_end) != 0 ||
                jb_kv_str(&b, "lease_time", p->lease_time) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_obj_end(&b) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_lit(&b, "\n") != 0) {
        rc = -1;
    }
    if (rc == 0) {
        if (strlen(jb_cstr(&b)) + 1 > outsz) {
            rc = -1;
        } else {
            snprintf(out, outsz, "%s", jb_cstr(&b));
        }
    }
    jb_free(&b);
    return rc;
}
