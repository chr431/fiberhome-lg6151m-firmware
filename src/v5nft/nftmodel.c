/* nftmodel - firewall/NAT model, ruleset renderer, drift diff. MIT. */
#define _GNU_SOURCE
#include "nftmodel.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netjson.h"

static int nft_fail(struct nft_model *m, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m->err, sizeof(m->err), fmt, ap);
    va_end(ap);
    return -1;
}

void nft_init(struct nft_model *m)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->schema, sizeof(m->schema), "%s", "v5.nft.v1");
    snprintf(m->table, sizeof(m->table), "%s", "v5");
    snprintf(m->family, sizeof(m->family), "%s", "inet");
    snprintf(m->input_policy, sizeof(m->input_policy), "%s", "drop");
    snprintf(m->forward_policy, sizeof(m->forward_policy), "%s", "drop");
    snprintf(m->nft_path, sizeof(m->nft_path), "%s", "nft");
    m->meter = 0;
    m->meter_timeout_s = 3600;
    m->meter_size = 256;
    m->flow_offload = 0;
    m->flow_offload_counter = 1;
    m->flow_offload_hw = 0;
    m->nflow_devices = 0;
}

static int valid_name(const char *s, size_t maxlen)
{
    size_t n;
    if (s == NULL) {
        return 0;
    }
    n = strlen(s);
    if (n == 0 || n >= maxlen) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

static int valid_ifname(const char *s)
{
    size_t n;
    if (s == NULL) {
        return 0;
    }
    n = strlen(s);
    if (n == 0 || n >= IF_NAMESIZE) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.' || c == ':')) {
            return 0;
        }
    }
    return 1;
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

static int service_valid(const char *s)
{
    static const char *known[] = { "dhcp", "dhcpv6", "dns", "ssh", "http", "https",
                                   "icmp", "ntp", "mdns", "all" };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(s, known[i]) == 0) {
            return 1;
        }
    }
    if (strncmp(s, "tcp/", 4) == 0 || strncmp(s, "udp/", 4) == 0) {
        char *end = NULL;
        long port = strtol(s + 4, &end, 10);
        return end != NULL && *end == '\0' && port >= 1 && port <= 65535;
    }
    return 0;
}

const struct nft_zone *nft_find_zone(const struct nft_model *m, const char *name)
{
    for (size_t i = 0; i < m->nzones; i++) {
        if (strcmp(m->zones[i].name, name) == 0) {
            return &m->zones[i];
        }
    }
    return NULL;
}

static int zone_add(struct nft_model *m, const char *name, const struct jval *o, const char *origin)
{
    struct nft_zone *z;
    const char *role;
    const struct jval *arr;

    if (m->nzones >= NFT_MAX_ZONES) {
        return nft_fail(m, "%s: too many zones", origin);
    }
    z = &m->zones[m->nzones];
    memset(z, 0, sizeof(*z));
    if (!valid_name(name, sizeof(z->name))) {
        return nft_fail(m, "%s: invalid zone name %.32s", origin, name);
    }
    snprintf(z->name, sizeof(z->name), "%s", name);
    role = jobj_str(o, "role", "custom");
    if (!valid_name(role, sizeof(z->role))) {
        return nft_fail(m, "%s: zone %s: invalid role", origin, name);
    }
    snprintf(z->role, sizeof(z->role), "%s", role);
    z->masquerade = jobj_bool(o, "masquerade", 0);
    arr = jobj_arr(o, "interfaces");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const char *s = NULL;
        if (jstr(jarr_at(arr, i), &s) != 0 || !valid_ifname(s)) {
            return nft_fail(m, "%s: zone %s: invalid interface", origin, name);
        }
        if (z->nifs >= NFT_MAX_IFS) {
            return nft_fail(m, "%s: zone %s: too many interfaces", origin, name);
        }
        snprintf(z->ifs[z->nifs], sizeof(z->ifs[0]), "%s", s);
        z->nifs++;
    }
    if (z->nifs == 0) {
        return nft_fail(m, "%s: zone %s: needs at least one interface", origin, name);
    }
    arr = jobj_arr(o, "services");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const char *s = NULL;
        if (jstr(jarr_at(arr, i), &s) != 0 || !service_valid(s)) {
            return nft_fail(m, "%s: zone %s: invalid service %s", origin, name,
                            s != NULL ? s : "?");
        }
        if (z->nservices >= NFT_MAX_SERVICES) {
            return nft_fail(m, "%s: zone %s: too many services", origin, name);
        }
        snprintf(z->services[z->nservices], sizeof(z->services[0]), "%s", s);
        z->nservices++;
    }
    arr = jobj_arr(o, "forward_to");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const char *s = NULL;
        if (jstr(jarr_at(arr, i), &s) != 0 || !valid_name(s, 32)) {
            return nft_fail(m, "%s: zone %s: invalid forward_to entry", origin, name);
        }
        if (z->nforward_to >= NFT_MAX_ZONES) {
            return nft_fail(m, "%s: zone %s: too many forward_to entries", origin, name);
        }
        snprintf(z->forward_to[z->nforward_to], sizeof(z->forward_to[0]), "%s", s);
        z->nforward_to++;
    }
    arr = jobj_arr(o, "isolate");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const char *s = NULL;
        if (jstr(jarr_at(arr, i), &s) != 0 || !valid_name(s, 32)) {
            return nft_fail(m, "%s: zone %s: invalid isolate entry", origin, name);
        }
        if (z->nisolate >= NFT_MAX_ZONES) {
            return nft_fail(m, "%s: zone %s: too many isolate entries", origin, name);
        }
        snprintf(z->isolate[z->nisolate], sizeof(z->isolate[0]), "%s", s);
        z->nisolate++;
    }
    m->nzones++;
    return 0;
}

int nft_parse(struct nft_model *m, const char *text, size_t len, const char *origin)
{
    struct jdoc *doc;
    struct jval *root, *zones, *arr;
    char jerr[256];
    const char *schema;

    nft_init(m);
    doc = jparse(text, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return nft_fail(m, "%s: json: %s", origin, jerr);
    }
    root = jroot(doc);
    if (!jis_obj(root)) {
        jdoc_free(doc);
        return nft_fail(m, "%s: top level must be an object", origin);
    }
    schema = jobj_str(root, "schema", NULL);
    if (schema != NULL) {
        snprintf(m->schema, sizeof(m->schema), "%s", schema);
        if (strncmp(m->schema, "v5.nft.", 7) != 0) {
            jdoc_free(doc);
            return nft_fail(m, "%s: unexpected schema %s", origin, m->schema);
        }
    }
    if (!valid_name(jobj_str(root, "table", "v5"), sizeof(m->table))) {
        jdoc_free(doc);
        return nft_fail(m, "%s: invalid table name", origin);
    }
    snprintf(m->table, sizeof(m->table), "%s", jobj_str(root, "table", "v5"));
    {
        const char *fam = jobj_str(root, "family", "inet");
        snprintf(m->family, sizeof(m->family), "%s", fam);
        if (strcmp(m->family, "inet") != 0 && strcmp(m->family, "ip") != 0 &&
            strcmp(m->family, "ip6") != 0 && strcmp(m->family, "bridge") != 0) {
            jdoc_free(doc);
            return nft_fail(m, "%s: unsupported family %s", origin, m->family);
        }
    }
    {
        const char *pol = jobj_str(root, "input_policy", "drop");
        if (strcmp(pol, "drop") != 0 && strcmp(pol, "accept") != 0) {
            jdoc_free(doc);
            return nft_fail(m, "%s: input_policy must be drop or accept", origin);
        }
        snprintf(m->input_policy, sizeof(m->input_policy), "%s", pol);
        pol = jobj_str(root, "forward_policy", "drop");
        if (strcmp(pol, "drop") != 0 && strcmp(pol, "accept") != 0) {
            jdoc_free(doc);
            return nft_fail(m, "%s: forward_policy must be drop or accept", origin);
        }
        snprintf(m->forward_policy, sizeof(m->forward_policy), "%s", pol);
    }
    snprintf(m->nft_path, sizeof(m->nft_path), "%s", jobj_str(root, "nft_path", "nft"));
    if (strchr(m->nft_path, ' ') != NULL) {
        jdoc_free(doc);
        return nft_fail(m, "%s: nft_path must not contain spaces", origin);
    }
    {
        const struct jval *meter = jobj_obj(root, "meter");
        if (meter != NULL) {
            m->meter = (int)jobj_bool(meter, "enabled", 0);
            m->meter_timeout_s = (int)jobj_int(meter, "timeout_s", 3600);
            m->meter_size = (int)jobj_int(meter, "size", 256);
            if (m->meter_timeout_s < 60 || m->meter_timeout_s > 86400) {
                jdoc_free(doc);
                return nft_fail(m, "%s: meter.timeout_s must be 60..86400", origin);
            }
            if (m->meter_size < 16 || m->meter_size > 65535) {
                jdoc_free(doc);
                return nft_fail(m, "%s: meter.size must be 16..65535", origin);
            }
        }
    }
    {
        const struct jval *fo = jobj_obj(root, "flow_offload");
        if (fo != NULL) {
            const struct jval *devs = jobj_arr(fo, "devices");
            m->flow_offload = (int)jobj_bool(fo, "enabled", 0);
            m->flow_offload_counter = (int)jobj_bool(fo, "counter", 1);
            m->flow_offload_hw = (int)jobj_bool(fo, "hw_offload", 0);
            for (size_t i = 0; i < jarr_len(devs); i++) {
                const char *s = NULL;
                if (jstr(jarr_at(devs, i), &s) != 0 || !valid_ifname(s)) {
                    jdoc_free(doc);
                    return nft_fail(m, "%s: flow_offload: invalid device", origin);
                }
                if (m->nflow_devices >= NFT_MAX_IFS) {
                    jdoc_free(doc);
                    return nft_fail(m, "%s: flow_offload: too many devices", origin);
                }
                snprintf(m->flow_devices[m->nflow_devices], sizeof(m->flow_devices[0]), "%s", s);
                m->nflow_devices++;
            }
            if (m->flow_offload && m->nflow_devices == 0) {
                jdoc_free(doc);
                return nft_fail(m, "%s: flow_offload.devices must not be empty", origin);
            }
        }
    }
    zones = jobj_obj(root, "zones");
    for (size_t i = 0; i < jobj_len(zones); i++) {
        const char *name = jobj_key(zones, i);
        struct jval *val = jobj_val(zones, i);
        char zone_name[32];
        char ctx[96];
        size_t zone_len = name != NULL ? strlen(name) : 0;
        snprintf(ctx, sizeof(ctx), "%s: zones", origin);
        if (zone_len == 0 || zone_len >= sizeof(zone_name)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: invalid zone name", ctx);
        }
        snprintf(zone_name, sizeof(zone_name), "%s", name);
        if (!jis_obj(val)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: zone %s must be an object", ctx, zone_name);
        }
        if (zone_add(m, zone_name, val, ctx) != 0) {
            jdoc_free(doc);
            return -1;
        }
    }
    if (m->nzones == 0) {
        jdoc_free(doc);
        return nft_fail(m, "%s: at least one zone is required", origin);
    }
    /* Cross-zone references. */
    for (size_t i = 0; i < m->nzones; i++) {
        const struct nft_zone *z = &m->zones[i];
        for (size_t k = 0; k < z->nforward_to; k++) {
            if (nft_find_zone(m, z->forward_to[k]) == NULL) {
                jdoc_free(doc);
                return nft_fail(m, "%s: zone %s: forward_to %s is not a zone", origin, z->name,
                                z->forward_to[k]);
            }
        }
        for (size_t k = 0; k < z->nisolate; k++) {
            if (nft_find_zone(m, z->isolate[k]) == NULL) {
                jdoc_free(doc);
                return nft_fail(m, "%s: zone %s: isolate %s is not a zone", origin, z->name,
                                z->isolate[k]);
            }
        }
    }
    arr = jobj_arr(root, "port_forwards");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct nft_forward *f;
        const char *proto, *to, *zone;
        long long listen_port = 0, to_port = -1;
        char ctx[96];

        snprintf(ctx, sizeof(ctx), "%s: port_forwards[%zu]", origin, i);
        if (!jis_obj(o)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: expected object", ctx);
        }
        if (m->nforwards >= NFT_MAX_FORWARDS) {
            jdoc_free(doc);
            return nft_fail(m, "%s: too many port forwards", origin);
        }
        f = &m->forwards[m->nforwards];
        memset(f, 0, sizeof(*f));
        proto = jobj_str(o, "proto", NULL);
        if (proto == NULL || (strcmp(proto, "tcp") != 0 && strcmp(proto, "udp") != 0)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: proto must be tcp or udp", ctx);
        }
        snprintf(f->proto, sizeof(f->proto), "%s", proto);
        to = jobj_str(o, "to", NULL);
        snprintf(f->to, sizeof(f->to), "%s", to != NULL ? to : "?");
        if (to == NULL || !valid_ifname(f->to)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: invalid destination %s", ctx, f->to);
        }
        if (parse_num(o, "listen_port", -1, &listen_port) != 0 || listen_port < 1 ||
            listen_port > 65535) {
            jdoc_free(doc);
            return nft_fail(m, "%s: invalid listen_port", ctx);
        }
        if (parse_num(o, "to_port", listen_port, &to_port) != 0 || to_port < 1 ||
            to_port > 65535) {
            jdoc_free(doc);
            return nft_fail(m, "%s: invalid to_port", ctx);
        }
        f->listen_port = (int)listen_port;
        f->to_port = (int)to_port;
        f->enabled = jobj_bool(o, "enabled", 1);
        snprintf(f->name, sizeof(f->name), "%s", jobj_str(o, "name", ""));
        zone = jobj_str(o, "zone", NULL);
        if (zone == NULL) {
            for (size_t k = 0; k < m->nzones; k++) {
                if (strcmp(m->zones[k].role, "wan") == 0) {
                    zone = m->zones[k].name;
                    break;
                }
            }
        }
        if (zone == NULL || nft_find_zone(m, zone) == NULL) {
            jdoc_free(doc);
            return nft_fail(m, "%s: zone must name a declared wan zone", ctx);
        }
        snprintf(f->zone, sizeof(f->zone), "%s", zone);
        m->nforwards++;
    }
    arr = jobj_arr(root, "extra_rules");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct nft_extra *x;
        const char *chain, *action, *iface, *proto;
        long long dport = 0;
        char ctx[96];

        snprintf(ctx, sizeof(ctx), "%s: extra_rules[%zu]", origin, i);
        if (!jis_obj(o)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: expected object", ctx);
        }
        if (m->nextras >= NFT_MAX_EXTRA) {
            jdoc_free(doc);
            return nft_fail(m, "%s: too many extra rules", origin);
        }
        x = &m->extras[m->nextras];
        memset(x, 0, sizeof(*x));
        chain = jobj_str(o, "chain", NULL);
        if (chain == NULL || (strcmp(chain, "input") != 0 && strcmp(chain, "forward") != 0)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: chain must be input or forward", ctx);
        }
        snprintf(x->chain, sizeof(x->chain), "%s", chain);
        iface = jobj_str(o, "iface", NULL);
        if (iface != NULL) {
            if (!valid_ifname(iface)) {
                jdoc_free(doc);
                return nft_fail(m, "%s: invalid iface", ctx);
            }
            snprintf(x->iface, sizeof(x->iface), "%s", iface);
        }
        proto = jobj_str(o, "proto", NULL);
        if (proto != NULL && strcmp(proto, "tcp") != 0 && strcmp(proto, "udp") != 0 &&
            strcmp(proto, "icmp") != 0) {
            jdoc_free(doc);
            return nft_fail(m, "%s: invalid proto", ctx);
        }
        if (proto != NULL) {
            snprintf(x->proto, sizeof(x->proto), "%s", proto);
        }
        if (parse_num(o, "dport", 0, &dport) != 0 || dport < 0 || dport > 65535) {
            jdoc_free(doc);
            return nft_fail(m, "%s: invalid dport", ctx);
        }
        x->dport = (int)dport;
        action = jobj_str(o, "action", NULL);
        if (action == NULL || (strcmp(action, "accept") != 0 && strcmp(action, "drop") != 0 &&
                               strcmp(action, "reject") != 0)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: action must be accept, drop or reject", ctx);
        }
        snprintf(x->action, sizeof(x->action), "%s", action);
        snprintf(x->comment, sizeof(x->comment), "%s", jobj_str(o, "comment", ""));
        m->nextras++;
    }
    for (size_t i = 0; i < m->nzones; i++) {
        if (m->zones[i].masquerade) {
            m->has_nat = 1;
        }
    }
    if (m->nforwards > 0) {
        m->has_nat = 1;
    }
    jdoc_free(doc);
    return 0;
}


/* ---- operator overlay (portmap.json) ---------------------------------- */

struct lan_v4 {
    unsigned int net;           /* network, host order */
    unsigned int mask;
    unsigned int host;          /* the interface's own address */
};

static int zone_has_if(const struct nft_model *m, const char *name)
{
    for (size_t i = 0; i < m->nzones; i++) {
        if (strcmp(m->zones[i].role, "lan") != 0) {
            continue;
        }
        for (size_t k = 0; k < m->zones[i].nifs; k++) {
            if (strcmp(m->zones[i].ifs[k], name) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

/* The subnets a forward may land in: every IPv4 address of every interface
 * that belongs to a zone of role "lan". A guest or usb interface is not a
 * forward target, and neither is the gateway's own address. */
static int collect_lan_v4(const struct nft_model *m, const char *net_path,
                          struct lan_v4 *out, size_t max, char *err, size_t errsz)
{
    char jerr[320];
    struct jdoc *doc;
    struct jval *ifs;
    size_t n = 0;

    doc = jparse_file(net_path, jerr, sizeof(jerr));
    if (doc == NULL) {
        snprintf(err, errsz, "net model %s: %.200s", net_path, jerr);
        return -1;
    }
    ifs = jobj_arr(jroot(doc), "interfaces");
    for (size_t i = 0; i < jarr_len(ifs) && n < max; i++) {
        const struct jval *o = jarr_at(ifs, i);
        const char *name = jobj_str(o, "name", NULL);
        struct jval *addrs;
        if (name == NULL || !zone_has_if(m, name)) {
            continue;
        }
        addrs = jobj_arr(o, "addresses");
        for (size_t k = 0; k < jarr_len(addrs) && n < max; k++) {
            const struct jval *a = jarr_at(addrs, k);
            const char *text = jobj_str(a, "address", NULL);
            long long prefix = 0;
            struct in_addr in;
            if (text == NULL || parse_num(a, "prefix", -1, &prefix) != 0 || prefix < 0 ||
                prefix > 32) {
                continue;
            }
            if (inet_pton(AF_INET, text, &in) != 1) {
                continue;
            }
            out[n].mask = prefix == 0 ? 0u : (0xffffffffu << (32 - (int)prefix));
            out[n].host = ntohl(in.s_addr);
            out[n].net = out[n].host & out[n].mask;
            n++;
        }
    }
    jdoc_free(doc);
    if (n == 0) {
        snprintf(err, errsz, "no IPv4 address on a lan-role interface in %s", net_path);
        return -1;
    }
    return (int)n;
}

static int lan_verdict(const struct lan_v4 *lan, size_t n, const char *host, char *err,
                       size_t errsz)
{
    struct in_addr in;
    unsigned int v;

    if (inet_pton(AF_INET, host, &in) != 1) {
        snprintf(err, errsz, "to_host %s is not an IPv4 address (IPv6 forwards are not modelled)",
                 host);
        return -1;
    }
    v = ntohl(in.s_addr);
    for (size_t i = 0; i < n; i++) {
        if (v == lan[i].host) {
            snprintf(err, errsz, "to_host %s is a gateway the box itself holds", host);
            return -1;
        }
        if ((v & lan[i].mask) == lan[i].net) {
            return 0;
        }
    }
    snprintf(err, errsz, "to_host %s is outside every lan zone subnet in net.json", host);
    return -1;
}

/* Ports the image itself answers on; a forward may not take one. The list is
 * the service set of the tracked model plus the GUI - a forward on 443 would
 * dnat the operator's own door. */
static const struct {
    int port;
    const char *what;
} V5_SERVED[] = {
    {22, "ssh"},   {53, "dns"},  {67, "dhcp"}, {68, "dhcp-lease"},
    {80, "push"},  {443, "gui"}, {547, "dhcpv6"},
};

static int served_port(int port)
{
    for (size_t i = 0; i < sizeof(V5_SERVED) / sizeof(V5_SERVED[0]); i++) {
        if (V5_SERVED[i].port == port) {
            return 1;
        }
    }
    return 0;
}

int nft_parse_portmap(struct nft_model *m, const char *path, const char *net_path)
{
    char jerr[320];
    char err[NFT_ERRLEN] = "";
    struct jdoc *doc;
    struct jval *root;
    struct jval *arr;
    struct lan_v4 lan[16];
    int nlan;
    const char *schema;

    doc = jparse_file(path, jerr, sizeof(jerr));
    if (doc == NULL) {
        return nft_fail(m, "%s: %.300s", path, jerr);
    }
    root = jroot(doc);
    schema = jobj_str(root, "schema", NULL);
    if (schema == NULL || strcmp(schema, "v5.portmap.v1") != 0) {
        jdoc_free(doc);
        return nft_fail(m, "%s: schema must be v5.portmap.v1", path);
    }
    nlan = collect_lan_v4(m, net_path, lan, sizeof(lan) / sizeof(lan[0]), err, sizeof(err));
    if (nlan < 0) {
        jdoc_free(doc);
        return nft_fail(m, "%s: %s", path, err);
    }
    arr = jobj_arr(root, "forwards");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct nft_forward *f;
        const char *proto, *host, *zone;
        long long listen_port = 0, to_port = -1;
        char ctx[96];
        int enabled;

        snprintf(ctx, sizeof(ctx), "%s: forwards[%zu]", path, i);
        if (!jis_obj(o)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: expected an object", ctx);
        }
        if (m->nforwards >= NFT_MAX_FORWARDS) {
            jdoc_free(doc);
            return nft_fail(m, "%s: more than %d rows", path, NFT_MAX_FORWARDS);
        }
        proto = jobj_str(o, "proto", NULL);
        if (proto == NULL || (strcmp(proto, "tcp") != 0 && strcmp(proto, "udp") != 0)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: proto must be tcp or udp", ctx);
        }
        if (parse_num(o, "listen_port", -1, &listen_port) != 0 || listen_port < 1 ||
            listen_port > 65535) {
            jdoc_free(doc);
            return nft_fail(m, "%s: listen_port must be 1..65535", ctx);
        }
        if (served_port((int)listen_port)) {
            jdoc_free(doc);
            return nft_fail(m, "%s: port %lld is one the image serves", ctx, listen_port);
        }
        if (parse_num(o, "to_port", listen_port, &to_port) != 0 || to_port < 1 ||
            to_port > 65535) {
            jdoc_free(doc);
            return nft_fail(m, "%s: to_port must be 1..65535", ctx);
        }
        host = jobj_str(o, "to_host", NULL);
        if (host == NULL) {
            jdoc_free(doc);
            return nft_fail(m, "%s: to_host is required", ctx);
        }
        if (lan_verdict(lan, (size_t)nlan, host, err, sizeof(err)) != 0) {
            jdoc_free(doc);
            return nft_fail(m, "%s: %s", ctx, err);
        }
        enabled = jobj_bool(o, "enabled", 1);
        zone = jobj_str(o, "zone", NULL);
        if (zone == NULL) {
            for (size_t k = 0; k < m->nzones; k++) {
                if (strcmp(m->zones[k].role, "wan") == 0) {
                    zone = m->zones[k].name;
                    break;
                }
            }
        }
        {
            const struct nft_zone *z = zone != NULL ? nft_find_zone(m, zone) : NULL;
            if (z == NULL || strcmp(z->role, "wan") != 0) {
                jdoc_free(doc);
                return nft_fail(m, "%s: zone must name a wan zone", ctx);
            }
        }
        if (enabled) {
            for (size_t k = 0; k < m->nforwards; k++) {
                if (m->forwards[k].enabled &&
                    strcmp(m->forwards[k].proto, proto) == 0 &&
                    m->forwards[k].listen_port == (int)listen_port) {
                    jdoc_free(doc);
                    return nft_fail(m, "%s: %s/%lld is already forwarded", ctx, proto,
                                    listen_port);
                }
            }
        }
        f = &m->forwards[m->nforwards];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", jobj_str(o, "name", ""));
        if (f->name[0] != '\0' && !valid_name(f->name, sizeof(f->name))) {
            jdoc_free(doc);
            return nft_fail(m, "%s: name must be letters, digits, _ or -", ctx);
        }
        snprintf(f->proto, sizeof(f->proto), "%s", proto);
        snprintf(f->to, sizeof(f->to), "%s", host);
        snprintf(f->zone, sizeof(f->zone), "%s", zone);
        f->listen_port = (int)listen_port;
        f->to_port = (int)to_port;
        f->enabled = enabled;
        m->nforwards++;
        m->has_nat = 1;
    }
    {
        const struct jval *dmz = jobj_obj(root, "dmz");
        if (dmz != NULL && jobj_bool(dmz, "enabled", 1)) {
            const char *host = jobj_str(dmz, "to_host", NULL);
            if (host == NULL) {
                jdoc_free(doc);
                return nft_fail(m, "%s: dmz.to_host is required", path);
            }
            if (lan_verdict(lan, (size_t)nlan, host, err, sizeof(err)) != 0) {
                jdoc_free(doc);
                return nft_fail(m, "%s: dmz: %s", path, err);
            }
            for (size_t k = 0; k < m->nforwards; k++) {
                if (strcmp(m->forwards[k].to, host) == 0) {
                    jdoc_free(doc);
                    return nft_fail(m, "%s: dmz host %s already has a forward", path, host);
                }
            }
            snprintf(m->dmz_to, sizeof(m->dmz_to), "%s", host);
            m->dmz = 1;
            m->has_nat = 1;
        }
    }
    jdoc_free(doc);
    return 0;
}

int nft_parse_file(struct nft_model *m, const char *path)
{
    char jerr[320];
    struct jdoc *doc = jparse_file(path, jerr, sizeof(jerr));
    FILE *fp;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    int rc;

    if (doc == NULL) {
        nft_init(m);
        return nft_fail(m, "%s", jerr);
    }
    jdoc_free(doc);
    fp = fopen(path, "rb");
    if (fp == NULL) {
        nft_init(m);
        return nft_fail(m, "%s: cannot open", path);
    }
    for (;;) {
        size_t n;
        if (len + 4096 + 1 > cap) {
            size_t ncap = cap ? cap * 2 : 8192;
            char *nb = realloc(buf, ncap);
            if (nb == NULL) {
                free(buf);
                fclose(fp);
                nft_init(m);
                return nft_fail(m, "out of memory");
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
        nft_init(m);
        return nft_fail(m, "%s: empty", path);
    }
    rc = nft_parse(m, buf, len, path);
    free(buf);
    return rc;
}

/* ---- render ---------------------------------------------------------- */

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

static void render_services(struct rbuf *r, const char *indent, const char *iface,
                            const char *service)
{
    if (strcmp(service, "dhcp") == 0) {
        rb_add(r, "%siifname \"%s\" udp dport 67 accept\n", indent, iface);
    } else if (strcmp(service, "dhcpv6") == 0) {
        rb_add(r, "%siifname \"%s\" udp dport 547 accept\n", indent, iface);
    } else if (strcmp(service, "dns") == 0) {
        rb_add(r, "%siifname \"%s\" udp dport 53 accept\n", indent, iface);
        rb_add(r, "%siifname \"%s\" tcp dport 53 accept\n", indent, iface);
    } else if (strcmp(service, "ssh") == 0) {
        rb_add(r, "%siifname \"%s\" tcp dport 22 accept\n", indent, iface);
    } else if (strcmp(service, "http") == 0) {
        rb_add(r, "%siifname \"%s\" tcp dport 80 accept\n", indent, iface);
    } else if (strcmp(service, "https") == 0) {
        rb_add(r, "%siifname \"%s\" tcp dport 443 accept\n", indent, iface);
    } else if (strcmp(service, "ntp") == 0) {
        rb_add(r, "%siifname \"%s\" udp dport 123 accept\n", indent, iface);
    } else if (strcmp(service, "mdns") == 0) {
        rb_add(r, "%siifname \"%s\" udp dport 5353 accept\n", indent, iface);
    } else if (strcmp(service, "icmp") == 0) {
        /* One rule per type: nft reorders set elements, which would show up as
         * permanent drift in the text diff. */
        rb_add(r, "%siifname \"%s\" icmp type echo-request accept\n", indent, iface);
        rb_add(r, "%siifname \"%s\" icmpv6 type echo-request accept\n", indent, iface);
        rb_add(r, "%siifname \"%s\" icmpv6 type nd-router-solicit accept\n", indent, iface);
        rb_add(r, "%siifname \"%s\" icmpv6 type nd-neighbor-solicit accept\n", indent, iface);
        rb_add(r, "%siifname \"%s\" icmpv6 type nd-neighbor-advert accept\n", indent, iface);
    } else if (strcmp(service, "all") == 0) {
        rb_add(r, "%siifname \"%s\" accept\n", indent, iface);
    } else {
        char proto[8];
        const char *slash = strchr(service, '/');
        size_t plen = slash != NULL ? (size_t)(slash - service) : 0;
        if (plen >= sizeof(proto)) {
            plen = sizeof(proto) - 1;
        }
        memcpy(proto, service, plen);
        proto[plen] = '\0';
        rb_add(r, "%siifname \"%s\" %s dport %s accept\n", indent, iface, proto,
               slash + 1);
    }
}

static int render_impl(const struct nft_model *m, char *out, size_t outsz, int body_only)
{
    struct rbuf r;
    const char *ind = body_only ? "" : "\t";
    const char *ind2 = body_only ? "" : "\t\t";

    rb_init(&r, out, outsz);
    if (!body_only) {
        rb_add(&r, "table %s %s {\n", m->family, m->table);
    }
    if (m->meter) {
        /* Two sets, one per direction, and the kernel keeps a counter on every
         * element. A dynamic set ages an idle address out by itself, so an
         * operator who unplugs a laptop leaves no row behind for ever. */
        static const char *const dir[2] = { "up", "down" };
        for (size_t i = 0; i < 2; i++) {
            rb_add(&r, "%sset clients4_%s {\n", ind, dir[i]);
            rb_add(&r, "%stype ipv4_addr\n", ind2);
            rb_add(&r, "%ssize %d\n", ind2, m->meter_size);
            rb_add(&r, "%sflags dynamic,timeout\n", ind2);
            rb_add(&r, "%stimeout %ds\n", ind2, m->meter_timeout_s);
            rb_add(&r, "%scounter\n", ind2);
            rb_add(&r, "%s}\n", ind);
        }
    }
    if (m->flow_offload && m->nflow_devices > 0) {
        rb_add(&r, "%sflowtable ft {\n", ind);
        rb_add(&r, "%shook ingress priority filter\n", ind2);
        rb_add(&r, "%sdevices = { ", ind2);
        for (size_t i = 0; i < m->nflow_devices; i++) {
            rb_add(&r, "%s%s", i > 0 ? ", " : "", m->flow_devices[i]);
        }
        rb_add(&r, " }\n");
        if (m->flow_offload_hw) {
            rb_add(&r, "%sflags offload\n", ind2);
        }
        if (m->flow_offload_counter) {
            rb_add(&r, "%scounter\n", ind2);
        }
        rb_add(&r, "%s}\n", ind);
    }
    rb_add(&r, "%schain input {\n", ind);
    rb_add(&r, "%stype filter hook input priority filter; policy %s;\n", ind2, m->input_policy);
    rb_add(&r, "%siifname \"lo\" accept\n", ind2);
    rb_add(&r, "%sct state established,related accept\n", ind2);
    rb_add(&r, "%sct state invalid drop\n", ind2);
    for (size_t i = 0; i < m->nzones; i++) {
        const struct nft_zone *z = &m->zones[i];
        for (size_t k = 0; k < z->nifs; k++) {
            for (size_t s = 0; s < z->nservices; s++) {
                render_services(&r, ind2, z->ifs[k], z->services[s]);
            }
        }
    }
    /* Accept ICMPv6 Router Advertisement and Neighbor Discovery on WAN and
     * modem ccmni* interfaces so IPv6 SLAAC / IMS P-CSCF PDNs resolve even
     * when the kernel forwards IPv6 traffic across unrelated zones. */
    {
        int has_wan = 0;
        for (size_t i = 0; i < m->nzones; i++) {
            const struct nft_zone *z = &m->zones[i];
            if (strcmp(z->role, "wan") != 0) {
                continue;
            }
            has_wan = 1;
            for (size_t k = 0; k < z->nifs; k++) {
                rb_add(&r, "%siifname \"%s\" icmpv6 type nd-router-advert accept\n",
                       ind2, z->ifs[k]);
                rb_add(&r, "%siifname \"%s\" icmpv6 type nd-neighbor-solicit accept\n",
                       ind2, z->ifs[k]);
                rb_add(&r, "%siifname \"%s\" icmpv6 type nd-neighbor-advert accept\n",
                       ind2, z->ifs[k]);
            }
        }
        if (has_wan) {
            rb_add(&r, "%siifname \"ccmni*\" icmpv6 type nd-router-advert accept\n", ind2);
            rb_add(&r, "%siifname \"ccmni*\" icmpv6 type nd-neighbor-solicit accept\n", ind2);
            rb_add(&r, "%siifname \"ccmni*\" icmpv6 type nd-neighbor-advert accept\n", ind2);
        }
    }
    for (size_t i = 0; i < m->nextras; i++) {
        const struct nft_extra *x = &m->extras[i];
        if (strcmp(x->chain, "input") != 0) {
            continue;
        }
        rb_add(&r, "%s", ind2);
        if (x->iface[0] != '\0') {
            rb_add(&r, "iifname \"%s\" ", x->iface);
        }
        if (x->proto[0] != '\0') {
            rb_add(&r, "%s ", x->proto);
        }
        if (x->dport > 0) {
            rb_add(&r, "dport %d ", x->dport);
        }
        rb_add(&r, "%s", x->action);
        if (x->comment[0] != '\0') {
            rb_add(&r, " comment \"%s\"", x->comment);
        }
        rb_add(&r, "\n");
    }
    rb_add(&r, "%s}\n", ind);

    rb_add(&r, "%schain forward {\n", ind);
    rb_add(&r, "%stype filter hook forward priority filter; policy %s;\n", ind2,
           m->forward_policy);
    /* Invalid state is not traffic: it is dropped before the counters see it
     * (the same verdict this chain carried two lines later), so a device's
     * number is what the box forwarded rather than what arrived damaged. */
    rb_add(&r, "%sct state invalid drop\n", ind2);
    if (m->meter) {
        /* Meter only client-facing zones ("lan" and "guest") so inbound/outbound
         * remote Internet addresses do not fill clients4_up / clients4_down.
         * Lookups record bytes; updates create or refresh the element timeout. */
        for (size_t i = 0; i < m->nzones; i++) {
            const struct nft_zone *z = &m->zones[i];
            if (strcmp(z->role, "lan") != 0 && strcmp(z->role, "guest") != 0) {
                continue;
            }
            for (size_t k = 0; k < z->nifs; k++) {
                rb_add(&r, "%siifname \"%s\" ip saddr @clients4_up counter\n", ind2, z->ifs[k]);
                rb_add(&r, "%siifname \"%s\" update @clients4_up { ip saddr }\n", ind2,
                       z->ifs[k]);
                rb_add(&r, "%soifname \"%s\" ip daddr != 224.0.0.0/4 ip daddr @clients4_down counter\n",
                       ind2, z->ifs[k]);
                rb_add(&r, "%soifname \"%s\" ip daddr != 224.0.0.0/4 update @clients4_down { ip daddr }\n",
                       ind2, z->ifs[k]);
            }
        }
    }
    /* A forwarded packet arrives with destination = the LAN host, so it enters
     * this chain with no conntrack state and the shipped drop policy would eat
     * it: the dnat would look installed and do nothing (docs/archive/reference/port-forwards.md
     * decision 5). One accept per wan interface that actually carries a row. */
    for (size_t i = 0; i < m->nzones; i++) {
        const struct nft_zone *z = &m->zones[i];
        int carries = m->dmz && strcmp(z->role, "wan") == 0;
        for (size_t k = 0; k < m->nforwards && !carries; k++) {
            carries = m->forwards[k].enabled && strcmp(m->forwards[k].zone, z->name) == 0;
        }
        if (!carries) {
            continue;
        }
        for (size_t k = 0; k < z->nifs; k++) {
            rb_add(&r, "%siifname \"%s\" ct status dnat accept\n", ind2, z->ifs[k]);
        }
    }
    if (m->flow_offload && m->nflow_devices > 0) {
        rb_add(&r, "%smeta l4proto { tcp, udp } flow add @ft\n", ind2);
    }
    rb_add(&r, "%sct state established,related accept\n", ind2);
    for (size_t i = 0; i < m->nzones; i++) {
        const struct nft_zone *z = &m->zones[i];
        for (size_t k = 0; k < z->nisolate; k++) {
            const struct nft_zone *target = nft_find_zone(m, z->isolate[k]);
            if (target == NULL) {
                continue;
            }
            for (size_t a = 0; a < z->nifs; a++) {
                for (size_t b = 0; b < target->nifs; b++) {
                    rb_add(&r, "%siifname \"%s\" oifname \"%s\" drop\n", ind2, z->ifs[a],
                           target->ifs[b]);
                }
            }
        }
    }
    for (size_t i = 0; i < m->nzones; i++) {
        const struct nft_zone *z = &m->zones[i];
        for (size_t k = 0; k < z->nforward_to; k++) {
            const struct nft_zone *target = nft_find_zone(m, z->forward_to[k]);
            if (target == NULL) {
                continue;
            }
            for (size_t a = 0; a < z->nifs; a++) {
                for (size_t b = 0; b < target->nifs; b++) {
                    rb_add(&r, "%siifname \"%s\" oifname \"%s\" accept\n", ind2, z->ifs[a],
                           target->ifs[b]);
                }
            }
        }
    }
    for (size_t i = 0; i < m->nextras; i++) {
        const struct nft_extra *x = &m->extras[i];
        if (strcmp(x->chain, "forward") != 0) {
            continue;
        }
        rb_add(&r, "%s", ind2);
        if (x->iface[0] != '\0') {
            rb_add(&r, "iifname \"%s\" ", x->iface);
        }
        if (x->proto[0] != '\0') {
            rb_add(&r, "%s ", x->proto);
        }
        if (x->dport > 0) {
            rb_add(&r, "dport %d ", x->dport);
        }
        rb_add(&r, "%s", x->action);
        if (x->comment[0] != '\0') {
            rb_add(&r, " comment \"%s\"", x->comment);
        }
        rb_add(&r, "\n");
    }
    rb_add(&r, "%s}\n", ind);

    rb_add(&r, "%schain output {\n", ind);
    rb_add(&r, "%stype filter hook output priority filter; policy accept;\n", ind2);
    rb_add(&r, "%s}\n", ind);

    if (m->has_nat) {
        rb_add(&r, "%schain srcnat {\n", ind);
        rb_add(&r, "%stype nat hook postrouting priority srcnat; policy accept;\n", ind2);
        for (size_t i = 0; i < m->nzones; i++) {
            const struct nft_zone *z = &m->zones[i];
            if (!z->masquerade) {
                continue;
            }
            for (size_t k = 0; k < z->nifs; k++) {
                rb_add(&r, "%soifname \"%s\" masquerade\n", ind2, z->ifs[k]);
            }
        }
        rb_add(&r, "%s}\n", ind);
        rb_add(&r, "%schain dstnat {\n", ind);
        rb_add(&r, "%stype nat hook prerouting priority dstnat; policy accept;\n", ind2);
        for (size_t i = 0; i < m->nforwards; i++) {
            const struct nft_forward *f = &m->forwards[i];
            const struct nft_zone *z = nft_find_zone(m, f->zone);
            if (z == NULL || !f->enabled) {
                continue;
            }
            const char *fam_kw = strchr(f->to, ':') != NULL ? "ip6" : "ip";
            for (size_t k = 0; k < z->nifs; k++) {
                if (f->to_port == f->listen_port) {
                    rb_add(&r, "%siifname \"%s\" %s dport %d dnat %s to %s\n", ind2, z->ifs[k],
                           f->proto, f->listen_port, fam_kw, f->to);
                } else {
                    rb_add(&r, "%siifname \"%s\" %s dport %d dnat %s to %s:%d\n", ind2,
                           z->ifs[k], f->proto, f->listen_port, fam_kw, f->to, f->to_port);
                }
            }
        }
        if (m->dmz) {
            /* Last, so a named forward keeps its port: the catch-all only sees
             * what no row claimed. */
            for (size_t i = 0; i < m->nzones; i++) {
                const struct nft_zone *z = &m->zones[i];
                if (strcmp(z->role, "wan") != 0) {
                    continue;
                }
                const char *fam_kw = strchr(m->dmz_to, ':') != NULL ? "ip6" : "ip";
                for (size_t k = 0; k < z->nifs; k++) {
                    rb_add(&r, "%siifname \"%s\" dnat %s to %s\n", ind2, z->ifs[k], fam_kw,
                           m->dmz_to);
                }
            }
        }
        rb_add(&r, "%s}\n", ind);
    }
    if (!body_only) {
        rb_add(&r, "}\n");
    }
    if (r.err) {
        return -1;
    }
    return 0;
}

int nft_render(const struct nft_model *m, char *out, size_t outsz)
{
    return render_impl(m, out, outsz, 0);
}

int nft_render_body(const struct nft_model *m, char *out, size_t outsz)
{
    return render_impl(m, out, outsz, 1);
}

/* ---- actual ruleset parse -------------------------------------------- */

static void normalize_line(const char *in, char *out, size_t outsz)
{
    size_t used = 0;
    int space = 0;
    const char *p = in;

    while (*p == ' ' || *p == '\t') {
        p++;
    }
    for (; *p != '\0' && *p != '\n'; p++) {
        char c = *p;
        if (c == '\t') {
            c = ' ';
        }
        if (c == ' ') {
            space = 1;
            continue;
        }
        if (used + 2 >= outsz) {
            break;
        }
        if (space && used > 0) {
            out[used++] = ' ';
        }
        space = 0;
        out[used++] = c;
    }
    while (used > 0 && (out[used - 1] == ' ' || out[used - 1] == ';')) {
        used--;
    }
    out[used] = '\0';
    /* nft prints a counter's live values in the rule text - "counter packets 6
     * bytes 685" - while the model says "counter". Comparing them as written
     * made every counter rule read as drift on the box (the traffic plane's
     * first boot, 2026-11-22): two rules "missing", two "added", for ever.
     * The values are runtime state, not model. */
    {
        char *cp = strstr(out, " counter packets ");
        if (cp != NULL) {
            snprintf(cp, outsz - (size_t)(cp - out), " counter");
        }
    }
}

int nft_actual_parse(const char *text, size_t len, struct nft_actual *out)
{
    const char *p = text;
    const char *end = text + len;
    struct nft_chain_actual *cur = NULL;

    memset(out, 0, sizeof(*out));
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t linelen = nl != NULL ? (size_t)(nl - p) : (size_t)(end - p);
        char line[256];
        char norm[192];
        size_t copy = linelen < sizeof(line) - 1 ? linelen : sizeof(line) - 1;

        memcpy(line, p, copy);
        line[copy] = '\0';
        p = nl != NULL ? nl + 1 : end;
        normalize_line(line, norm, sizeof(norm));
        if (norm[0] == '\0' || norm[0] == '#') {
            continue;
        }
        if (strncmp(norm, "table ", 6) == 0) {
            char fam[16], name[64];
            if (sscanf(norm, "table %15s %63s {", fam, name) == 2) {
                snprintf(out->family, sizeof(out->family), "%s", fam);
                snprintf(out->table, sizeof(out->table), "%s", name);
                out->found = 1;
            }
            continue;
        }
        if (strncmp(norm, "chain ", 6) == 0) {
            char name[32];
            if (sscanf(norm, "chain %31s {", name) == 1 && out->nchains < NFT_MAX_CHAINS) {
                cur = &out->chains[out->nchains++];
                memset(cur, 0, sizeof(*cur));
                snprintf(cur->name, sizeof(cur->name), "%s", name);
            }
            continue;
        }
        if (strcmp(norm, "}") == 0) {
            cur = NULL;
            continue;
        }
        if (cur == NULL) {
            continue;
        }
        if (strncmp(norm, "type ", 5) == 0) {
            const char *pol = strstr(norm, "policy ");
            if (pol != NULL) {
                size_t n = 0;
                pol += 7;
                while (pol[n] != '\0' && pol[n] != ' ' && pol[n] != ';' && n + 1 < sizeof(cur->policy)) {
                    n++;
                }
                memcpy(cur->policy, pol, n);
                cur->policy[n] = '\0';
            }
            continue;
        }
        if (cur->nrules < NFT_MAX_RULES) {
            snprintf(cur->rules[cur->nrules], sizeof(cur->rules[0]), "%s", norm);
            cur->nrules++;
        }
    }
    return 0;
}

static int chain_has_rule(const struct nft_chain_actual *c, const char *rule)
{
    for (size_t i = 0; i < c->nrules; i++) {
        if (strcmp(c->rules[i], rule) == 0) {
            return 1;
        }
    }
    return 0;
}

void nft_diff_model(const struct nft_model *m, const struct nft_actual *a, struct nft_diff *d)
{
    char *rendered = malloc(NFT_RENDER_MAX);
    struct nft_actual want;

    memset(d, 0, sizeof(*d));
    if (rendered == NULL) {
        d->converged = 0;
        return;
    }
    if (nft_render(m, rendered, NFT_RENDER_MAX) != 0) {
        free(rendered);
        d->converged = 0;
        return;
    }
    nft_actual_parse(rendered, strlen(rendered), &want);
    free(rendered);
    if (!a->found) {
        d->table_missing = 1;
        d->converged = 0;
        return;
    }
    for (size_t i = 0; i < want.nchains; i++) {
        const struct nft_chain_actual *wc = &want.chains[i];
        const struct nft_chain_actual *ac = NULL;
        for (size_t k = 0; k < a->nchains; k++) {
            if (strcmp(a->chains[k].name, wc->name) == 0) {
                ac = &a->chains[k];
                break;
            }
        }
        if (ac == NULL) {
            if (d->nchains_missing < 8) {
                snprintf(d->chains_missing[d->nchains_missing], 32, "%s", wc->name);
                d->nchains_missing++;
            }
            continue;
        }
        if (strcmp(wc->policy, ac->policy) != 0 && d->npolicy_changed < 8) {
            snprintf(d->policy_changed[d->npolicy_changed], 96, "%s: want %s have %s", wc->name,
                     wc->policy[0] != '\0' ? wc->policy : "-",
                     ac->policy[0] != '\0' ? ac->policy : "-");
            d->npolicy_changed++;
        }
        for (size_t r = 0; r < wc->nrules; r++) {
            if (!chain_has_rule(ac, wc->rules[r]) && d->nrules_added < 16) {
                snprintf(d->rules_added[d->nrules_added], sizeof(d->rules_added[0]), "%s: %s",
                         wc->name, wc->rules[r]);
                d->nrules_added++;
            }
        }
        for (size_t r = 0; r < ac->nrules; r++) {
            if (!chain_has_rule(wc, ac->rules[r]) && d->nrules_missing < 16) {
                snprintf(d->rules_missing[d->nrules_missing], sizeof(d->rules_missing[0]), "%s: %s",
                         ac->name, ac->rules[r]);
                d->nrules_missing++;
            }
        }
    }
    for (size_t k = 0; k < a->nchains; k++) {
        int found = 0;
        for (size_t i = 0; i < want.nchains; i++) {
            if (strcmp(want.chains[i].name, a->chains[k].name) == 0) {
                found = 1;
                break;
            }
        }
        if (!found && d->nchains_extra < 8) {
            snprintf(d->chains_extra[d->nchains_extra], 32, "%s", a->chains[k].name);
            d->nchains_extra++;
        }
    }
    d->converged = (d->npolicy_changed == 0 && d->nrules_added == 0 && d->nrules_missing == 0 &&
                    d->nchains_missing == 0 && d->nchains_extra == 0 && !d->table_missing);
}

/* ---- JSON ------------------------------------------------------------ */

int nft_diff_json(const struct nft_diff *d, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.nft.diff.v1") != 0 ||
        jb_kv_bool(&b, "converged", d->converged) != 0 ||
        jb_kv_bool(&b, "table_missing", d->table_missing) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "chains_missing") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < d->nchains_missing; i++) {
            if (jb_comma(&b) != 0 || jb_str(&b, d->chains_missing[i]) != 0) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "chains_extra") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < d->nchains_extra; i++) {
            if (jb_comma(&b) != 0 || jb_str(&b, d->chains_extra[i]) != 0) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "policy_changed") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < d->npolicy_changed; i++) {
            if (jb_comma(&b) != 0 || jb_str(&b, d->policy_changed[i]) != 0) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "rules_added") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < d->nrules_added; i++) {
            if (jb_comma(&b) != 0 || jb_str(&b, d->rules_added[i]) != 0) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "rules_missing") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < d->nrules_missing; i++) {
            if (jb_comma(&b) != 0 || jb_str(&b, d->rules_missing[i]) != 0) {
                rc = -1;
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

int nft_model_json(const struct nft_model *m, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.nft.model.v1") != 0 ||
        jb_kv_str(&b, "table", m->table) != 0 ||
        jb_kv_str(&b, "family", m->family) != 0 ||
        jb_kv_str(&b, "input_policy", m->input_policy) != 0 ||
        jb_kv_str(&b, "forward_policy", m->forward_policy) != 0 ||
        jb_kv_bool(&b, "nat", m->has_nat) != 0 ||
        jb_kv_int(&b, "zones", (long long)m->nzones) != 0 ||
        jb_kv_int(&b, "port_forwards", (long long)m->nforwards) != 0 ||
        jb_kv_int(&b, "extra_rules", (long long)m->nextras) != 0 ||
        jb_obj_end(&b) != 0 ||
        jb_lit(&b, "\n") != 0) {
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
