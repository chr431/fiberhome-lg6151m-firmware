/* netmodel - declarative model, validation, reconcile plan. MIT. */
#define _GNU_SOURCE
#include "netmodel.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_addr.h>
#include <linux/rtnetlink.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "netjson.h"

#define DEFAULT_TABLE 254
#define DEFAULT_METRIC 0

static int nm_fail(struct nm_model *m, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m->err, sizeof(m->err), fmt, ap);
    va_end(ap);
    return -1;
}

void nm_init(struct nm_model *m)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->schema, sizeof(m->schema), "%s", "v5.net.v1");
    snprintf(m->name, sizeof(m->name), "%s", "default");
    m->reconcile_interval_ms = 15000;
    m->op_timeout_ms = 3000;
    m->rule_prio_min = NM_RULE_PRIO_MIN;
    m->rule_prio_max = NM_RULE_PRIO_MAX;
    probe_cfg_defaults(&m->probe);
}

const char *nm_kind_name(enum nm_kind k)
{
    switch (k) {
    case NM_KIND_PHYSICAL: return "physical";
    case NM_KIND_DUMMY: return "dummy";
    case NM_KIND_VETH: return "veth";
    case NM_KIND_BRIDGE: return "bridge";
    case NM_KIND_VLAN: return "vlan";
    default: return "?";
    }
}

const char *nm_family_text(int family)
{
    return family == AF_INET6 ? "ipv6" : "ipv4";
}

static int kind_parse(const char *text, enum nm_kind *out)
{
    if (text == NULL) {
        return -1;
    }
    if (strcmp(text, "physical") == 0 || strcmp(text, "external") == 0) {
        *out = NM_KIND_PHYSICAL;
    } else if (strcmp(text, "dummy") == 0) {
        *out = NM_KIND_DUMMY;
    } else if (strcmp(text, "veth") == 0) {
        *out = NM_KIND_VETH;
    } else if (strcmp(text, "bridge") == 0) {
        *out = NM_KIND_BRIDGE;
    } else if (strcmp(text, "vlan") == 0) {
        *out = NM_KIND_VLAN;
    } else {
        return -1;
    }
    return 0;
}

static int valid_ifname(const char *name)
{
    size_t n;
    if (name == NULL) {
        return 0;
    }
    n = strlen(name);
    if (n == 0 || n >= IF_NAMESIZE) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.' || c == ':')) {
            return 0;
        }
    }
    if (name[0] == '-') {
        return 0;
    }
    return 1;
}

static int json_num_flex(const struct jval *obj, const char *key, long long def, long long *out)
{
    struct jval *v = jobj_get(obj, key);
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
        errno = 0;
        n = strtoll(s, &end, 0);
        if (errno == 0 && end != NULL && *end == '\0') {
            *out = n;
            return 0;
        }
    }
    return -1;
}

static const char *first_str(const struct jval *o, const char *k1, const char *k2, const char *k3)
{
    const char *s = jobj_str(o, k1, NULL);
    if (s != NULL) {
        return s;
    }
    if (k2 != NULL) {
        s = jobj_str(o, k2, NULL);
        if (s != NULL) {
            return s;
        }
    }
    if (k3 != NULL) {
        return jobj_str(o, k3, NULL);
    }
    return NULL;
}

static int host_prefix(int family)
{
    return family == AF_INET6 ? 128 : 32;
}

/* Parse "1.2.3.0/24", "1.2.3.0", "default", "::/0" into canonical form. */
static int cidr_parse(const char *text, int *family, char *dst, size_t dstsz, int *dst_len)
{
    char buf[128];
    char *slash;
    unsigned char ip[16];
    int fl = 0;
    long len = -1;

    if (text == NULL) {
        return -1;
    }
    if (strcmp(text, "default") == 0) {
        *family = AF_INET;
        dst[0] = '\0';
        *dst_len = 0;
        return 0;
    }
    if (strcmp(text, "default6") == 0) {
        *family = AF_INET6;
        dst[0] = '\0';
        *dst_len = 0;
        return 0;
    }
    if (strlen(text) >= sizeof(buf)) {
        return -1;
    }
    snprintf(buf, sizeof(buf), "%s", text);
    slash = strchr(buf, '/');
    if (slash != NULL) {
        char *end = NULL;
        *slash = '\0';
        errno = 0;
        len = strtol(slash + 1, &end, 10);
        if (errno != 0 || end == slash + 1 || *end != '\0') {
            return -1;
        }
    }
    if (nl_ip_parse(buf, &fl, ip, sizeof(ip)) < 0) {
        return -1;
    }
    if (len < 0) {
        len = host_prefix(fl);
    }
    if (len > host_prefix(fl)) {
        return -1;
    }
    if (inet_ntop(fl, ip, dst, dstsz) == NULL) {
        return -1;
    }
    *family = fl;
    *dst_len = (int)len;
    return 0;
}

static int addr_canon(const char *text, int *family, char *out, size_t outsz)
{
    unsigned char ip[16];
    int fl = 0;
    if (nl_ip_parse(text, &fl, ip, sizeof(ip)) < 0) {
        return -1;
    }
    if (inet_ntop(fl, ip, out, outsz) == NULL) {
        return -1;
    }
    *family = fl;
    return 0;
}

/* ---- link-layer addresses -------------------------------------------- */

/* Six hex octets in colon form, unicast, not all zero. A multicast or a
 * zero address is refused here rather than by the kernel: programming one is
 * never intended, and the kernel would accept the multicast case. */
int nm_mac_parse(const char *text, unsigned char out[6])
{
    unsigned v[6];
    int nonzero = 0;

    if (text == NULL || strlen(text) != 17) {
        return -1;
    }
    for (size_t i = 0; i < 5; i++) {
        if (text[i * 3 + 2] != ':') {
            return -1;
        }
    }
    if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return -1;
    }
    for (size_t i = 0; i < 6; i++) {
        if (v[i] > 0xff) {
            return -1;
        }
    }
    if ((v[0] & 0x01u) != 0) {
        return -1;              /* multicast: never a link address */
    }
    for (size_t i = 0; i < 6; i++) {
        out[i] = (unsigned char)v[i];
        nonzero |= v[i];
    }
    return nonzero == 0 ? -1 : 0;
}

int nm_mac_format(const unsigned char raw[6], char *out, size_t outsz)
{
    int n;
    if (raw == NULL || out == NULL || outsz < 18) {
        return -1;
    }
    n = snprintf(out, outsz, "%02x:%02x:%02x:%02x:%02x:%02x", raw[0], raw[1], raw[2],
                 raw[3], raw[4], raw[5]);
    return n == 17 ? 0 : -1;
}

/* Resolve "netid:<KEY>" references from an env-style file (KEY=value lines,
 * as S15netid writes /run/v5/netid.env). A reference that cannot be resolved
 * keeps its text and is reported through |warn|: the plan skips it and the
 * interface keeps the kernel's address, which is the pre-2026-11-13 behaviour
 * rather than a boot failure. */
int nm_resolve_macs(struct nm_model *m, const char *path, char *warn, size_t warnsz)
{
    FILE *fp;
    int unresolved = 0;

    if (warn != NULL && warnsz > 0) {
        warn[0] = '\0';
    }
    fp = path != NULL ? fopen(path, "r") : NULL;
    for (size_t i = 0; i < m->nlinks; i++) {
        struct nm_link *l = &m->links[i];
        char line[256];
        int done = 0;

        if (strncmp(l->mac, "netid:", 6) != 0) {
            continue;
        }
        if (fp == NULL) {
            unresolved++;
            if (warn != NULL && warnsz > 0) {
                snprintf(warn, warnsz, "%s absent; %s keeps the kernel address", path, l->name);
            }
            continue;
        }
        rewind(fp);
        while (fgets(line, sizeof(line), fp) != NULL) {
            size_t klen = strlen(l->mac + 6);
            unsigned char raw[6];
            char *eq = strchr(line, '=');
            if (eq == NULL || (size_t)(eq - line) != klen ||
                strncmp(line, l->mac + 6, klen) != 0) {
                continue;
            }
            {
                char value[64];
                size_t n;
                memcpy(value, eq + 1, sizeof(value) - 1);
                value[sizeof(value) - 1] = '\0';
                n = strlen(value);
                while (n > 0 && (value[n - 1] == '\n' || value[n - 1] == '\r' || value[n - 1] == ' ')) {
                    value[--n] = '\0';
                }
                if (nm_mac_parse(value, raw) != 0) {
                    unresolved++;
                    if (warn != NULL && warnsz > 0) {
                        snprintf(warn, warnsz, "%s: %s is not a usable MAC", l->name, l->mac + 6);
                    }
                    done = 1;
                    break;
                }
                if (nm_mac_format(raw, l->mac, sizeof(l->mac)) != 0) {
                    unresolved++;
                    done = 1;
                    break;
                }
                done = 1;
                break;
            }
        }
        if (!done) {
            unresolved++;
            if (warn != NULL && warnsz > 0) {
                snprintf(warn, warnsz, "%s: %s is not in %s", l->name, l->mac + 6, path);
            }
        }
    }
    if (fp != NULL) {
        fclose(fp);
    }
    return unresolved;
}

/* ---- parsing --------------------------------------------------------- */

static int parse_addr_entry(struct nm_model *m, const struct jval *o, const char *ctx,
                            const char *default_ifname)
{
    const char *ifname;
    const char *address;
    const char *fam_text;
    long long prefix = -1;
    struct nm_addr *a;
    int family = 0;

    if (!jis_obj(o)) {
        return nm_fail(m, "%s: expected object", ctx);
    }
    ifname = default_ifname != NULL ? default_ifname : first_str(o, "interface", "dev", "ifname");
    address = jobj_str(o, "address", NULL);
    if (ifname == NULL || address == NULL) {
        return nm_fail(m, "%s: needs interface and address", ctx);
    }
    if (m->naddrs >= NM_MAX_ADDRS) {
        return nm_fail(m, "%s: too many addresses (max %d)", ctx, NM_MAX_ADDRS);
    }
    a = &m->addrs[m->naddrs];
    memset(a, 0, sizeof(*a));
    if (!valid_ifname(ifname)) {
        return nm_fail(m, "%s: invalid interface name %s", ctx, ifname);
    }
    snprintf(a->ifname, sizeof(a->ifname), "%s", ifname);
    if (addr_canon(address, &family, a->addr, sizeof(a->addr)) != 0) {
        return nm_fail(m, "%s: invalid address %s", ctx, address);
    }
    a->family = family;
    fam_text = jobj_str(o, "family", NULL);
    if (fam_text != NULL) {
        int want = strcmp(fam_text, "ipv6") == 0 ? AF_INET6 : AF_INET;
        if (want != family) {
            return nm_fail(m, "%s: address %s does not match family %s", ctx, address, fam_text);
        }
    }
    if (json_num_flex(o, "prefix", -1, &prefix) != 0) {
        return nm_fail(m, "%s: invalid prefix", ctx);
    }
    if (prefix < 0) {
        prefix = host_prefix(family);
    }
    if (prefix > host_prefix(family)) {
        return nm_fail(m, "%s: prefix %lld out of range", ctx, prefix);
    }
    a->prefix = (int)prefix;
    a->prefix_route = jobj_bool(o, "prefix_route", 1);
    for (size_t i = 0; i < m->naddrs; i++) {
        if (strcmp(m->addrs[i].ifname, a->ifname) == 0 &&
            m->addrs[i].family == a->family &&
            strcmp(m->addrs[i].addr, a->addr) == 0) {
            return nm_fail(m, "%s: duplicate address %s on %s", ctx, a->addr, a->ifname);
        }
    }
    m->naddrs++;
    return 0;
}

static int parse_links(struct nm_model *m, const struct jval *arr)
{
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct nm_link *l;
        const char *name, *kind_text, *peer, *parent, *master, *mac;
        long long mtu = 0, vid = 0;
        char ctx[64];

        snprintf(ctx, sizeof(ctx), "interfaces[%zu]", i);
        if (!jis_obj(o)) {
            return nm_fail(m, "%s: expected object", ctx);
        }
        name = jobj_str(o, "name", NULL);
        if (name == NULL || !valid_ifname(name)) {
            return nm_fail(m, "%s: missing or invalid name", ctx);
        }
        if (m->nlinks >= NM_MAX_LINKS) {
            return nm_fail(m, "%s: too many interfaces (max %d)", ctx, NM_MAX_LINKS);
        }
        for (size_t k = 0; k < m->nlinks; k++) {
            if (strcmp(m->links[k].name, name) == 0) {
                return nm_fail(m, "%s: duplicate interface %s", ctx, name);
            }
        }
        l = &m->links[m->nlinks];
        memset(l, 0, sizeof(*l));
        snprintf(l->name, sizeof(l->name), "%s", name);
        kind_text = jobj_str(o, "kind", "physical");
        if (kind_parse(kind_text, &l->kind) != 0) {
            return nm_fail(m, "%s: unknown kind %s", ctx, kind_text);
        }
        if (json_num_flex(o, "mtu", 0, &mtu) != 0 || mtu < 0 || mtu > 65535) {
            return nm_fail(m, "%s: invalid mtu", ctx);
        }
        l->mtu = (int)mtu;
        l->up = jobj_bool(o, "up", 1);
        peer = jobj_str(o, "peer", NULL);
        parent = first_str(o, "link", "parent", NULL);
        master = jobj_str(o, "master", NULL);
        if (peer != NULL) {
            if (!valid_ifname(peer)) {
                return nm_fail(m, "%s: invalid peer name", ctx);
            }
            snprintf(l->peer, sizeof(l->peer), "%s", peer);
        }
        if (parent != NULL) {
            if (!valid_ifname(parent)) {
                return nm_fail(m, "%s: invalid parent name", ctx);
            }
            snprintf(l->parent, sizeof(l->parent), "%s", parent);
        }
        if (master != NULL) {
            if (!valid_ifname(master)) {
                return nm_fail(m, "%s: invalid master name", ctx);
            }
            snprintf(l->master, sizeof(l->master), "%s", master);
        }
        mac = jobj_str(o, "mac", NULL);
        if (mac != NULL) {
            if (strncmp(mac, "netid:", 6) == 0) {
                const char *key = mac + 6;
                size_t klen = strlen(key);
                if (klen == 0 || klen > 24) {
                    return nm_fail(m, "%s: netid key must be 1..24 characters", ctx);
                }
                for (size_t k = 0; k < klen; k++) {
                    int c = (unsigned char)key[k];
                    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
                        return nm_fail(m, "%s: netid key '%s' must be upper-case A-Z, 0-9 or _", ctx, key);
                    }
                }
                snprintf(l->mac, sizeof(l->mac), "%s", mac);
            } else {
                unsigned char raw[6];
                if (nm_mac_parse(mac, raw) != 0) {
                    return nm_fail(m, "%s: mac '%s' is not six unicast octets", ctx, mac);
                }
                (void)nm_mac_format(raw, l->mac, sizeof(l->mac));
            }
        }
        if (json_num_flex(o, "id", 0, &vid) != 0) {
            return nm_fail(m, "%s: invalid vlan id", ctx);
        }
        l->vid = (int)vid;
        if (l->kind == NM_KIND_VLAN) {
            if (l->parent[0] == '\0') {
                return nm_fail(m, "%s: vlan %s needs a parent link", ctx, name);
            }
            if (l->vid < 1 || l->vid > 4094) {
                return nm_fail(m, "%s: vlan %s id %d out of range", ctx, name, l->vid);
            }
        }
        if (l->kind == NM_KIND_VETH) {
            if (l->peer[0] == '\0') {
                return nm_fail(m, "%s: veth %s needs a peer", ctx, name);
            }
            if (strcmp(l->peer, name) == 0) {
                return nm_fail(m, "%s: veth peer equals name", ctx);
            }
        }
        if (l->kind == NM_KIND_PHYSICAL && (l->peer[0] != '\0' || l->parent[0] != '\0' || l->vid != 0)) {
            return nm_fail(m, "%s: physical interface cannot carry peer/link/id", ctx);
        }
        m->nlinks++;
        {
            const struct jval *nested = jobj_arr(o, "addresses");
            if (nested != NULL) {
                for (size_t k = 0; k < jarr_len(nested); k++) {
                    char actx[96];
                    snprintf(actx, sizeof(actx), "%s.addresses[%zu]", ctx, k);
                    if (parse_addr_entry(m, jarr_at(nested, k), actx, name) != 0) {
                        return -1;
                    }
                }
            }
        }
    }
    return 0;
}

static int parse_addrs(struct nm_model *m, const struct jval *arr)
{
    for (size_t i = 0; i < jarr_len(arr); i++) {
        char ctx[64];
        snprintf(ctx, sizeof(ctx), "addresses[%zu]", i);
        if (parse_addr_entry(m, jarr_at(arr, i), ctx, NULL) != 0) {
            return -1;
        }
    }
    return 0;
}

static int parse_routes(struct nm_model *m, const struct jval *arr)
{
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct nm_route *r;
        const char *dst_text, *gw_text, *dev_text;
        long long table = DEFAULT_TABLE, metric = DEFAULT_METRIC;
        char ctx[64];
        int family = 0;

        snprintf(ctx, sizeof(ctx), "routes[%zu]", i);
        if (!jis_obj(o)) {
            return nm_fail(m, "%s: expected object", ctx);
        }
        if (m->nroutes >= NM_MAX_ROUTES) {
            return nm_fail(m, "%s: too many routes (max %d)", ctx, NM_MAX_ROUTES);
        }
        r = &m->routes[m->nroutes];
        memset(r, 0, sizeof(*r));
        dst_text = first_str(o, "dst", "to", "destination");
        if (dst_text == NULL) {
            return nm_fail(m, "%s: missing dst", ctx);
        }
        if (cidr_parse(dst_text, &family, r->dst, sizeof(r->dst), &r->dst_len) != 0) {
            return nm_fail(m, "%s: invalid dst %s", ctx, dst_text);
        }
        r->family = family;
        gw_text = first_str(o, "gateway", "via", NULL);
        if (gw_text != NULL) {
            int gwfam = 0;
            if (addr_canon(gw_text, &gwfam, r->gw, sizeof(r->gw)) != 0) {
                return nm_fail(m, "%s: invalid gateway %s", ctx, gw_text);
            }
            if (gwfam != family) {
                return nm_fail(m, "%s: gateway family differs from dst", ctx);
            }
        }
        dev_text = first_str(o, "device", "dev", "interface");
        if (dev_text != NULL) {
            if (!valid_ifname(dev_text)) {
                return nm_fail(m, "%s: invalid device %s", ctx, dev_text);
            }
            snprintf(r->dev, sizeof(r->dev), "%s", dev_text);
        }
        if (r->gw[0] == '\0' && r->dev[0] == '\0') {
            return nm_fail(m, "%s: needs gateway or device", ctx);
        }
        if (json_num_flex(o, "table", DEFAULT_TABLE, &table) != 0 || table < 1 || table > 4294967295LL) {
            return nm_fail(m, "%s: invalid table", ctx);
        }
        if (json_num_flex(o, "metric", DEFAULT_METRIC, &metric) != 0 || metric < 0 || metric > 65535) {
            return nm_fail(m, "%s: invalid metric", ctx);
        }
        r->table = (int)table;
        r->metric = (int)metric;
        /* A gateway outside every prefix the interface holds. The modem's own
         * default is installed with it, and a route that declares it keeps it
         * across a re-set (ADR-0021: the arbiter moves a metric, never the
         * route's validity). */
        r->onlink = jobj_bool(o, "onlink", 0);
        for (size_t k = 0; k < m->nroutes; k++) {
            const struct nm_route *x = &m->routes[k];
            if (x->family == r->family && x->dst_len == r->dst_len && x->table == r->table &&
                x->metric == r->metric && strcmp(x->dst, r->dst) == 0) {
                return nm_fail(m, "%s: duplicate route %s/%d table %d metric %d", ctx,
                               r->dst, r->dst_len, r->table, r->metric);
            }
        }
        m->nroutes++;
    }
    return 0;
}

/* The model's one deliberate non-net key (2026-11-23, wedge-2026-11-23).
 *
 * The kernel prints the signal, code and instruction pointer of a process
 * that dies of a signal only when this is set. It is how the next vanished
 * SSH child leaves evidence in the ring the incident snapshot keeps. This is
 * a list, not a prefix rule: a second kernel key needs its own entry and its
 * own reason. */
static const char *const NON_NET_SYSCTLS[] = {"kernel.print-fatal-signals"};

static int sysctl_key_valid(const char *key)
{
    size_t n;
    if (key == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(NON_NET_SYSCTLS) / sizeof(NON_NET_SYSCTLS[0]); i++) {
        if (strcmp(key, NON_NET_SYSCTLS[i]) == 0) {
            return 1;
        }
    }
    if (strncmp(key, "net.", 4) != 0) {
        return 0;
    }
    n = strlen(key);
    if (n < 6 || n >= 64 || strstr(key, "..") != NULL) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char ch = key[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' ||
              ch == '-')) {
            return 0;
        }
    }
    return 1;
}

static int sysctl_value_valid(const char *value)
{
    size_t n;
    if (value == NULL) {
        return 0;
    }
    n = strlen(value);
    if (n == 0 || n >= NM_SYSCTL_VALUE) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char ch = value[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '-' || ch == '_' || ch == '.' || ch == ' ')) {
            return 0;
        }
    }
    return 1;
}

static int parse_sysctls(struct nm_model *m, const struct jval *obj)
{
    for (size_t i = 0; i < jobj_len(obj); i++) {
        const char *key = jobj_key(obj, i);
        struct jval *v = jobj_val(obj, i);
        char value[NM_SYSCTL_VALUE];
        const char *sv = NULL;
        long long nv = 0;

        if (!sysctl_key_valid(key)) {
            return nm_fail(m, "sysctls: invalid key %s (must be net.*)", key != NULL ? key : "?");
        }
        if (jstr(v, &sv) == 0) {
            snprintf(value, sizeof(value), "%s", sv);
        } else if (jint(v, &nv) == 0) {
            snprintf(value, sizeof(value), "%lld", nv);
        } else {
            return nm_fail(m, "sysctls: %s must be a string or integer", key);
        }
        if (!sysctl_value_valid(value)) {
            return nm_fail(m, "sysctls: %s has an invalid value", key);
        }
        if (m->nsysctls >= NM_MAX_SYSCTLS) {
            return nm_fail(m, "sysctls: too many entries (max %d)", NM_MAX_SYSCTLS);
        }
        snprintf(m->sysctls[m->nsysctls].key, sizeof(m->sysctls[0].key), "%s", key);
        snprintf(m->sysctls[m->nsysctls].value, sizeof(m->sysctls[0].value), "%s", value);
        m->nsysctls++;
    }
    return 0;
}

static int parse_rules(struct nm_model *m, const struct jval *arr)
{
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct nm_rule *r;
        long long priority = 0, table = 0, mark = 0, mask = 0;
        const char *fam_text;
        char ctx[64];

        snprintf(ctx, sizeof(ctx), "rules[%zu]", i);
        if (!jis_obj(o)) {
            return nm_fail(m, "%s: expected object", ctx);
        }
        if (m->nrules >= NM_MAX_RULES) {
            return nm_fail(m, "%s: too many rules (max %d)", ctx, NM_MAX_RULES);
        }
        r = &m->rules[m->nrules];
        memset(r, 0, sizeof(*r));
        if (json_num_flex(o, "priority", -1, &priority) != 0 ||
            priority < (long long)m->rule_prio_min || priority > (long long)m->rule_prio_max) {
            return nm_fail(m, "%s: priority must be within [%u,%u]", ctx, m->rule_prio_min,
                           m->rule_prio_max);
        }
        if (json_num_flex(o, "table", -1, &table) != 0 || table < 1 || table > 4294967295LL) {
            return nm_fail(m, "%s: invalid table", ctx);
        }
        if (json_num_flex(o, "fwmark", 0, &mark) != 0 || mark < 0 || mark > 4294967295LL) {
            return nm_fail(m, "%s: invalid fwmark", ctx);
        }
        if (json_num_flex(o, "fwmask", mark != 0 ? 4294967295LL : 0, &mask) != 0 ||
            mask < 0 || mask > 4294967295LL) {
            return nm_fail(m, "%s: invalid fwmask", ctx);
        }
        fam_text = jobj_str(o, "family", "ipv4");
        r->family = strcmp(fam_text, "ipv6") == 0 ? AF_INET6 : AF_INET;
        r->priority = (int)priority;
        r->table = (int)table;
        r->mark = (unsigned)mark;
        r->mask = (unsigned)mask;
        for (size_t k = 0; k < m->nrules; k++) {
            if (m->rules[k].family == r->family && m->rules[k].priority == r->priority) {
                return nm_fail(m, "%s: duplicate rule priority %d", ctx, r->priority);
            }
        }
        m->nrules++;
    }
    return 0;
}

int nm_parse(struct nm_model *m, const char *text, size_t len, const char *origin)
{
    struct jdoc *doc;
    struct jval *root;
    char jerr[256];
    const char *schema;
    long long iv = 0;
    const struct jval *o;
    char saved_err[NM_ERRLEN];

    nm_init(m);
    doc = jparse(text, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return nm_fail(m, "%s: json: %s", origin != NULL ? origin : "config", jerr);
    }
    root = jroot(doc);
    if (!jis_obj(root)) {
        jdoc_free(doc);
        return nm_fail(m, "%s: top level must be an object", origin != NULL ? origin : "config");
    }
    schema = jobj_str(root, "schema", NULL);
    if (schema != NULL) {
        /* Copy into the model first: |schema| points into the document. */
        snprintf(m->schema, sizeof(m->schema), "%s", schema);
        if (strncmp(m->schema, "v5.net.", 7) != 0) {
            jdoc_free(doc);
            return nm_fail(m, "%s: unexpected schema %s",
                           origin != NULL ? origin : "config", m->schema);
        }
    }
    snprintf(m->name, sizeof(m->name), "%s", jobj_str(root, "name", "default"));
    o = jobj_obj(root, "ownership");
    if (o != NULL) {
        m->reconcile_addresses = jobj_bool(o, "addresses", 0);
        m->delete_stale_links = jobj_bool(o, "links", 0);
    }
    if (json_num_flex(root, "reconcile_interval_ms", 15000, &iv) != 0 ||
        iv < 1000 || iv > 3600000) {
        jdoc_free(doc);
        return nm_fail(m, "reconcile_interval_ms must be within [1000,3600000]");
    }
    m->reconcile_interval_ms = (int)iv;
    if (json_num_flex(root, "op_timeout_ms", 3000, &iv) != 0 || iv < 100 || iv > 60000) {
        jdoc_free(doc);
        return nm_fail(m, "op_timeout_ms must be within [100,60000]");
    }
    m->op_timeout_ms = (int)iv;
    o = jobj_obj(root, "rule_range");
    if (o != NULL) {
        long long lo = (long long)m->rule_prio_min, hi = (long long)m->rule_prio_max;
        if (json_num_flex(o, "priority_min", lo, &lo) != 0 || lo < 1 || lo > 32765 ||
            json_num_flex(o, "priority_max", hi, &hi) != 0 || hi < 1 || hi > 32765 || hi < lo) {
            jdoc_free(doc);
            return nm_fail(m, "rule_range: invalid priority bounds");
        }
        m->rule_prio_min = (unsigned)lo;
        m->rule_prio_max = (unsigned)hi;
    }
    /* The arbiter's probe (ADR-0021). Bounded on purpose: an interval under
     * 200 ms is a flood that would compete with the traffic it is judging, and
     * a threshold above ten makes the 15 s acceptance of row 28 unreachable
     * with any interval above 1.5 s. The defaults are the shipped numbers, so
     * a model that omits the block keeps them and only "enabled" is off. */
    o = jobj_obj(root, "arbiter");
    if (o != NULL) {
        const struct jval *p = jobj_obj(o, "probe");
        long long interval = m->probe.interval_ms;
        long long timeout = m->probe.timeout_ms;
        long long fail = m->probe.fail_threshold;
        long long rise = m->probe.rise_threshold;

        if (p != NULL) {
            if (json_num_flex(p, "interval_ms", interval, &interval) != 0 ||
                interval < 200 || interval > 60000) {
                jdoc_free(doc);
                return nm_fail(m, "arbiter.probe.interval_ms must be within [200,60000]");
            }
            if (json_num_flex(p, "timeout_ms", timeout, &timeout) != 0 ||
                timeout < 50 || timeout >= interval) {
                jdoc_free(doc);
                return nm_fail(m,
                               "arbiter.probe.timeout_ms must be within [50,interval)");
            }
            if (json_num_flex(p, "fail_threshold", fail, &fail) != 0 || fail < 1 || fail > 10) {
                jdoc_free(doc);
                return nm_fail(m, "arbiter.probe.fail_threshold must be within [1,10]");
            }
            if (json_num_flex(p, "rise_threshold", rise, &rise) != 0 || rise < 1 || rise > 10) {
                jdoc_free(doc);
                return nm_fail(m, "arbiter.probe.rise_threshold must be within [1,10]");
            }
            m->probe.enabled = jobj_bool(p, "enabled", m->probe.enabled);
            m->probe.interval_ms = (int)interval;
            m->probe.timeout_ms = (int)timeout;
            m->probe.fail_threshold = (int)fail;
            m->probe.rise_threshold = (int)rise;
        }
    }
    snprintf(saved_err, sizeof(saved_err), "%s", m->err);
    if (parse_links(m, jobj_arr(root, "interfaces")) != 0 ||
        parse_addrs(m, jobj_arr(root, "addresses")) != 0 ||
        parse_routes(m, jobj_arr(root, "routes")) != 0 ||
        parse_rules(m, jobj_arr(root, "rules")) != 0 ||
        parse_sysctls(m, jobj_obj(root, "sysctls")) != 0) {
        jdoc_free(doc);
        return -1;
    }
    jdoc_free(doc);
    /* A declared veth peer is created implicitly by the veth link. */
    for (size_t i = 0; i < m->nlinks; i++) {
        if (m->links[i].kind != NM_KIND_VETH || m->links[i].peer[0] == '\0') {
            continue;
        }
        for (size_t k = 0; k < m->nlinks; k++) {
            if (strcmp(m->links[k].name, m->links[i].peer) == 0) {
                if (m->links[k].kind != NM_KIND_PHYSICAL) {
                    return nm_fail(m, "interfaces: veth peer %s must be declared as physical",
                                   m->links[k].name);
                }
                m->links[k].implicit_peer = 1;
            }
        }
    }
    /* Semantic cross-checks. */
    for (size_t i = 0; i < m->naddrs; i++) {
        int found = 0;
        for (size_t k = 0; k < m->nlinks; k++) {
            if (strcmp(m->links[k].name, m->addrs[i].ifname) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) {
            return nm_fail(m, "addresses[%zu]: interface %s is not declared", i, m->addrs[i].ifname);
        }
    }
    for (size_t i = 0; i < m->nlinks; i++) {
        const struct nm_link *l = &m->links[i];
        if (l->master[0] != '\0') {
            int found = 0;
            for (size_t k = 0; k < m->nlinks; k++) {
                if (strcmp(m->links[k].name, l->master) == 0 && m->links[k].kind == NM_KIND_BRIDGE) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                return nm_fail(m, "interfaces[%zu]: master %s is not a declared bridge", i, l->master);
            }
            if (l->kind == NM_KIND_BRIDGE) {
                return nm_fail(m, "interfaces[%zu]: a bridge cannot have a master", i);
            }
        }
        if (l->parent[0] != '\0') {
            int found = 0;
            for (size_t k = 0; k < m->nlinks; k++) {
                if (strcmp(m->links[k].name, l->parent) == 0) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                return nm_fail(m, "interfaces[%zu]: parent %s is not declared", i, l->parent);
            }
        }
    }
    for (size_t i = 0; i < m->nroutes; i++) {
        const struct nm_route *r = &m->routes[i];
        if (r->dev[0] == '\0') {
            continue;
        }
        {
            int found = 0;
            for (size_t k = 0; k < m->nlinks; k++) {
                if (strcmp(m->links[k].name, r->dev) == 0) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                return nm_fail(m, "routes[%zu]: device %s is not declared", i, r->dev);
            }
        }
    }
    return 0;
}

int nm_parse_file(struct nm_model *m, const char *path)
{
    char jerr[256];
    struct jdoc *doc = jparse_file(path, jerr, sizeof(jerr));
    if (doc == NULL) {
        nm_init(m);
        return nm_fail(m, "%s", jerr);
    }
    jdoc_free(doc);
    {
        FILE *fp = fopen(path, "rb");
        char *buf = NULL;
        size_t len = 0, cap = 0;
        int rc;
        if (fp == NULL) {
            nm_init(m);
            return nm_fail(m, "%s: %s", path, strerror(errno));
        }
        for (;;) {
            size_t n;
            if (len + 4096 + 1 > cap) {
                size_t ncap = cap ? cap * 2 : 8192;
                char *nb = realloc(buf, ncap);
                if (nb == NULL) {
                    free(buf);
                    fclose(fp);
                    nm_init(m);
                    return nm_fail(m, "out of memory");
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
            nm_init(m);
            return nm_fail(m, "%s: empty", path);
        }
        rc = nm_parse(m, buf, len, path);
        if (rc != 0) {
            char detail[NM_ERRLEN];
            snprintf(detail, sizeof(detail), "%s", m->err);
            nm_init(m);
            return nm_fail(m, "%s", detail);
        }
        free(buf);
        return 0;
    }
}

/* One merge for both plan kinds: the wan plan carries routes and rules, the
 * uplink plan may also carry the address the plugin's login produced. Two
 * readers would be two chances to disagree about a route. */
static int merge_plan(struct nm_model *m, const char *path, const char *kind, int with_addresses)
{
    char jerr[256];
    struct jdoc *doc = jparse_file(path, jerr, sizeof(jerr));
    struct jval *root, *arr;
    char origin[96];

    if (doc == NULL) {
        return nm_fail(m, "%s", jerr);
    }
    snprintf(origin, sizeof(origin), "%s %s", kind, path);
    root = jroot(doc);
    if (!jis_obj(root)) {
        jdoc_free(doc);
        return nm_fail(m, "%s: top level must be an object", origin);
    }
    if (with_addresses) {
        /* The interfaces this plan owns, whether or not it fills them. A plan
         * that withdraws an address still says its interface, so the address
         * it put there last round is reaped rather than left behind. */
        arr = jobj_arr(root, "interfaces");
        for (size_t i = 0; i < jarr_len(arr); i++) {
            const char *name = NULL;
            if (jstr(jarr_at(arr, i), &name) != 0 || name == NULL || name[0] == '\0') {
                jdoc_free(doc);
                return nm_fail(m, "%s interfaces[%zu]: not an interface name", origin, i);
            }
            nm_model_own_addrs(m, name);
        }
        /* Link facts an address plan may overlay onto a link the base model
         * already declares (ADR-0035 rule 3: the WAN port's MTU is operator
         * data that reaches the kernel through the plan, not a side write).
         * A name the base model does not declare is refused - a runtime plan
         * does not get to invent link declarations. */
        arr = jobj_arr(root, "links");
        for (size_t i = 0; i < jarr_len(arr); i++) {
            const struct jval *o = jarr_at(arr, i);
            const char *name;
            long long mtu = 0, up = -1;
            struct nm_link *l = NULL;
            char ctx[160];

            snprintf(ctx, sizeof(ctx), "%s links[%zu]", origin, i);
            if (!jis_obj(o)) {
                jdoc_free(doc);
                return nm_fail(m, "%s: not an object", ctx);
            }
            name = jobj_str(o, "name", NULL);
            if (name == NULL || !valid_ifname(name)) {
                jdoc_free(doc);
                return nm_fail(m, "%s: invalid link name", ctx);
            }
            if (json_num_flex(o, "mtu", 0, &mtu) != 0 || mtu < 0 || mtu > 65535 ||
                json_num_flex(o, "up", -1, &up) != 0 || up < -1 || up > 1) {
                jdoc_free(doc);
                return nm_fail(m, "%s: invalid mtu/up", ctx);
            }
            for (size_t k = 0; k < m->nlinks; k++) {
                if (strcmp(m->links[k].name, name) == 0) {
                    l = &m->links[k];
                    break;
                }
            }
            if (l == NULL) {
                jdoc_free(doc);
                return nm_fail(m, "%s: %s is not a declared link", ctx, name);
            }
            if (mtu > 0) {
                l->mtu = (int)mtu;
            }
            if (up == 0 || up == 1) {
                l->up = (int)up;
            }
        }
        arr = jobj_arr(root, "addresses");
        for (size_t i = 0; i < jarr_len(arr); i++) {
            const struct jval *o = jarr_at(arr, i);
            struct nm_addr *a;
            const char *ifname, *text;
            long long prefix = -1;
            int family = 0;
            char ctx[160];

            snprintf(ctx, sizeof(ctx), "%s addresses[%zu]", origin, i);
            if (!jis_obj(o) || m->naddrs >= NM_MAX_ADDRS) {
                jdoc_free(doc);
                return nm_fail(m, "%s: invalid or too many addresses", ctx);
            }
            ifname = jobj_str(o, "interface", NULL);
            text = jobj_str(o, "address", NULL);
            if (ifname == NULL || text == NULL ||
                json_num_flex(o, "prefix", -1, &prefix) != 0 || prefix < 0 || prefix > 128) {
                jdoc_free(doc);
                return nm_fail(m, "%s: an address needs interface, address and prefix", ctx);
            }
            a = &m->addrs[m->naddrs];
            memset(a, 0, sizeof(*a));
            snprintf(a->ifname, sizeof(a->ifname), "%s", ifname);
            if (addr_canon(text, &family, a->addr, sizeof(a->addr)) != 0) {
                jdoc_free(doc);
                return nm_fail(m, "%s: invalid address", ctx);
            }
            a->family = family;
            a->prefix = (int)prefix;
            a->prefix_route = jobj_bool(o, "prefix_route", 1);
            m->naddrs++;
        }
    }
    arr = jobj_arr(root, "routes");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct nm_route *r;
        const char *dst_text, *gw_text, *dev_text;
        long long table = 0, metric = 0;
        int family = 0;
        char ctx[160];

        snprintf(ctx, sizeof(ctx), "%s routes[%zu]", origin, i);
        if (!jis_obj(o) || m->nroutes >= NM_MAX_ROUTES) {
            jdoc_free(doc);
            return nm_fail(m, "%s: invalid or too many routes", ctx);
        }
        r = &m->routes[m->nroutes];
        memset(r, 0, sizeof(*r));
        dst_text = first_str(o, "dst", "to", "destination");
        gw_text = first_str(o, "gateway", "via", NULL);
        dev_text = first_str(o, "device", "dev", "interface");
        if (dst_text == NULL || cidr_parse(dst_text, &family, r->dst, sizeof(r->dst), &r->dst_len) != 0) {
            jdoc_free(doc);
            return nm_fail(m, "%s: invalid dst", ctx);
        }
        r->family = family;
        if (gw_text != NULL) {
            int gwfam = 0;
            if (addr_canon(gw_text, &gwfam, r->gw, sizeof(r->gw)) != 0 || gwfam != family) {
                jdoc_free(doc);
                return nm_fail(m, "%s: invalid gateway", ctx);
            }
        }
        if (dev_text != NULL) {
            snprintf(r->dev, sizeof(r->dev), "%s", dev_text);
        }
        if (json_num_flex(o, "table", 0, &table) != 0 || table < 1 || table > 4294967295LL ||
            json_num_flex(o, "metric", 0, &metric) != 0 || metric < 0 || metric > 65535) {
            jdoc_free(doc);
            return nm_fail(m, "%s: invalid table/metric", ctx);
        }
        r->table = (int)table;
        r->metric = (int)metric;
        r->onlink = jobj_bool(o, "onlink", 0);
        m->nroutes++;
    }
    arr = jobj_arr(root, "rules");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct nm_rule *r;
        long long priority = 0, table = 0, mark = 0, mask = 0;
        const char *fam_text;
        char ctx[160];

        snprintf(ctx, sizeof(ctx), "%s rules[%zu]", origin, i);
        if (!jis_obj(o) || m->nrules >= NM_MAX_RULES) {
            jdoc_free(doc);
            return nm_fail(m, "%s: invalid or too many rules", ctx);
        }
        r = &m->rules[m->nrules];
        memset(r, 0, sizeof(*r));
        if (json_num_flex(o, "priority", -1, &priority) != 0 || priority < 1 || priority > 32765 ||
            json_num_flex(o, "table", -1, &table) != 0 || table < 1 ||
            json_num_flex(o, "fwmark", 0, &mark) != 0 ||
            json_num_flex(o, "fwmask", mark != 0 ? 4294967295LL : 0, &mask) != 0) {
            jdoc_free(doc);
            return nm_fail(m, "%s: invalid rule fields", ctx);
        }
        fam_text = jobj_str(o, "family", "ipv4");
        r->family = strcmp(fam_text, "ipv6") == 0 ? AF_INET6 : AF_INET;
        r->priority = (int)priority;
        r->table = (int)table;
        r->mark = (unsigned)mark;
        r->mask = (unsigned)mask;
        m->nrules++;
    }
    jdoc_free(doc);
    return 0;
}

int nm_merge_wan_plan(struct nm_model *m, const char *path)
{
    return merge_plan(m, path, "wan-plan", 0);
}

int nm_merge_uplink_plan(struct nm_model *m, const char *path)
{
    return merge_plan(m, path, "uplink-plan", 1);
}

#define LINK_PLAN_SUFFIX ".plan.json"

int nm_link_plans(const char *dir, struct nm_link_plan *out, int max)
{
    DIR *d;
    struct dirent *ent;
    const size_t suffix = strlen(LINK_PLAN_SUFFIX);
    const size_t dlen = dir == NULL ? 0 : strlen(dir);
    int n = 0;

    if (dir == NULL || dir[0] == '\0' || max <= 0) {
        return 0;
    }
    d = opendir(dir);
    if (d == NULL) {
        return 0;
    }
    while ((ent = readdir(d)) != NULL && n < max) {
        struct stat st;
        char path[512];
        size_t len = strlen(ent->d_name);

        /* A writer's own temporary (a leading dot) is never a plan. */
        if (ent->d_name[0] == '.' || len <= suffix || len >= NM_LINK_PLAN_NAME ||
            strcmp(ent->d_name + len - suffix, LINK_PLAN_SUFFIX) != 0) {
            continue;
        }
        if (dlen + 1 + len >= sizeof(path)) {
            continue;
        }
        memcpy(path, dir, dlen);
        path[dlen] = '/';
        memcpy(path + dlen + 1, ent->d_name, len + 1);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        memcpy(out[n].name, ent->d_name, len + 1);
        out[n].dev = st.st_dev;
        out[n].ino = st.st_ino;
        out[n].size = st.st_size;
        out[n].mtime = st.st_mtim;
        n++;
    }
    closedir(d);
    /* By name, so the merge order is the same on every read: readdir(3)
     * promises none. */
    for (int i = 1; i < n; i++) {
        struct nm_link_plan key = out[i];
        int j = i;

        while (j > 0 && strcmp(out[j - 1].name, key.name) > 0) {
            out[j] = out[j - 1];
            j--;
        }
        out[j] = key;
    }
    return n;
}

int nm_link_plans_same(const struct nm_link_plan *a, int na,
                       const struct nm_link_plan *b, int nb)
{
    if (na != nb) {
        return 0;
    }
    for (int i = 0; i < na; i++) {
        if (strcmp(a[i].name, b[i].name) != 0 || a[i].dev != b[i].dev ||
            a[i].ino != b[i].ino || a[i].size != b[i].size ||
            a[i].mtime.tv_sec != b[i].mtime.tv_sec ||
            a[i].mtime.tv_nsec != b[i].mtime.tv_nsec) {
            return 0;
        }
    }
    return 1;
}

/* ---- plan ------------------------------------------------------------ */

struct nm_plan *nm_plan_new(void)
{
    struct nm_plan *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        return NULL;
    }
    p->ops = calloc(NM_MAX_OPS, sizeof(*p->ops));
    if (p->ops == NULL) {
        free(p);
        return NULL;
    }
    p->cap = NM_MAX_OPS;
    return p;
}

void nm_plan_free(struct nm_plan *p)
{
    if (p == NULL) {
        return;
    }
    free(p->ops);
    free(p);
}

static struct nm_op *plan_add(struct nm_plan *p, enum nm_op_kind kind, int order)
{
    struct nm_op *op;
    if (p->nops == p->cap) {
        size_t cap = p->cap == 0 ? NM_MAX_OPS
                                 : (p->cap < NM_MAX_OPS_CEILING / 2 ? p->cap * 2 : NM_MAX_OPS_CEILING);

        if (p->nops >= cap) {
            snprintf(p->err, sizeof(p->err),
                     "plan overflow (%zu ops; ceiling %d) - the kernel state needs more "
                     "reconciliation than one pass carries",
                     p->nops, NM_MAX_OPS_CEILING);
            return NULL;
        }
        {
            struct nm_op *grown = realloc(p->ops, cap * sizeof(*grown));

            if (grown == NULL) {
                snprintf(p->err, sizeof(p->err), "out of memory growing the plan to %zu ops", cap);
                return NULL;
            }
            p->ops = grown;
            p->cap = cap;
        }
    }
    op = &p->ops[p->nops++];
    memset(op, 0, sizeof(*op));
    op->kind = kind;
    op->order = order;
    switch (kind) {
    case NM_OP_LINK_ADD:
    case NM_OP_LINK_DEL:
    case NM_OP_LINK_SET:
    case NM_OP_LINK_MASTER:
    case NM_OP_LINK_MAC:
        p->adds += (kind == NM_OP_LINK_ADD);
        p->dels += (kind == NM_OP_LINK_DEL);
        p->sets += (kind == NM_OP_LINK_SET || kind == NM_OP_LINK_MASTER || kind == NM_OP_LINK_MAC);
        break;
    case NM_OP_ADDR_ADD:
    case NM_OP_ROUTE_SET:
    case NM_OP_ROUTE_MP:
    case NM_OP_RULE_ADD:
        p->adds++;
        break;
    case NM_OP_ADDR_DEL:
    case NM_OP_ROUTE_DEL:
    case NM_OP_RULE_DEL:
        p->dels++;
        break;
    }
    return op;
}

static void op_link_text(struct nm_op *op, const char *verb)
{
    snprintf(op->text, sizeof(op->text), "link.%s %s kind=%s", verb, op->link.name,
             nm_kind_name(op->link.kind));
}

static void op_addr_text(struct nm_op *op, const char *verb)
{
    snprintf(op->text, sizeof(op->text), "addr.%s %s/%d dev=%s", verb, op->addr.addr,
             op->addr.prefix, op->addr.ifname);
}

static void op_route_text(struct nm_op *op, const char *verb)
{
    char dst[96];
    if (op->route.dst_len == 0) {
        snprintf(dst, sizeof(dst), "default");
    } else {
        snprintf(dst, sizeof(dst), "%s/%d", op->route.dst, op->route.dst_len);
    }
    snprintf(op->text, sizeof(op->text), "route.%s %s table=%d dev=%s%s%s%s", verb, dst,
             op->route.table, op->route.dev,
             op->route.gw[0] != '\0' ? " via=" : "", op->route.gw,
             op->route.onlink ? " onlink" : "");
}

static void op_rule_text(struct nm_op *op, const char *verb)
{
    snprintf(op->text, sizeof(op->text), "rule.%s prio=%d table=%d fwmark=0x%x/0x%x", verb,
             op->rule.priority, op->rule.table, op->rule.mark, op->rule.mask);
}

/* The address op is ordered between the link's creation (10) and its master
 * (20), because the kernel takes a bridge's address from its lowest member
 * unless the address was SET first - "setmac then addif" is the order measured
 * on this board (wired-lan-wan-split). It is also why the apply brings the
 * link down first: IFLA_ADDRESS is refused with EBUSY while a link is
 * administratively up (measured 2026-11-13).
 *
 * An unresolved reference is skipped silently here and reported once at load
 * time by nm_resolve_macs(): it is not a model conflict, so it must not cost
 * the converged bit. */
static int plan_link_mac(struct nm_plan *p, const struct nm_link *wl, const struct nl_link *sl)
{
    unsigned char want[6], have[6];
    struct nm_op *op;

    if (wl->mac[0] == '\0') {
        return 0;
    }
    if (nm_mac_parse(wl->mac, want) != 0) {
        return 0;
    }
    if (sl != NULL && nm_mac_parse(sl->addr, have) == 0 && memcmp(want, have, 6) == 0) {
        return 0;
    }
    op = plan_add(p, NM_OP_LINK_MAC, 15);
    if (op == NULL) {
        return -1;
    }
    op->ifindex = sl != NULL ? sl->ifindex : 0;
    snprintf(op->ifname, sizeof(op->ifname), "%s", wl->name);
    op->link = *wl;
    snprintf(op->text, sizeof(op->text), "link.mac %s %s", wl->name, wl->mac);
    return 0;
}

/* A note is information the plan could not act on, not a conflict. A physical
 * device another boot script creates later (wwan0 from S30modem, usb0 from
 * S38usb, ap-mld0 from S35lan) is in the model and absent right now; counting
 * that as a conflict would hold "converged" false on every boot, a false red
 * in the one place the health plane reads. */
static int plan_note(struct nm_plan *p, const char *fmt, ...)
{
    va_list ap;
    if (p->nwarnings >= 4) {
        return 0;
    }
    va_start(ap, fmt);
    vsnprintf(p->warnings[p->nwarnings], sizeof(p->warnings[0]), fmt, ap);
    va_end(ap);
    p->nwarnings++;
    return 0;
}

static int plan_warn(struct nm_plan *p, const char *fmt, ...)
{
    va_list ap;
    if (p->nwarnings >= 4) {
        return 0;
    }
    va_start(ap, fmt);
    vsnprintf(p->warnings[p->nwarnings], sizeof(p->warnings[0]), fmt, ap);
    va_end(ap);
    p->nwarnings++;
    p->conflicts++;
    return 0;
}

/* The kernel reports a zero-length destination as "", and a model may spell it
 * "0.0.0.0", "::" or "default". The same route has to compare equal whichever
 * word arrives: measured on the box 2026-11-17, a plan's default route was
 * deleted and re-added on every pass because the model said "0.0.0.0" and the
 * dump said "", so v5netd never converged (residual_ops 2, forever). */
static int route_dst_same(const struct nm_route *want, const struct nl_route *have)
{
    if (want->family != have->family || want->dst_len != have->dst_len) {
        return 0;
    }
    if (want->dst_len == 0) {
        return 1;
    }
    return strcmp(want->dst, have->dst) == 0;
}

static int route_equal(const struct nm_route *want, const struct nl_route *have)
{
    return route_dst_same(want, have) && strcmp(want->gw, have->gw) == 0 &&
           strcmp(want->dev, have->dev) == 0 && want->table == have->table &&
           want->metric == have->metric && want->onlink == have->onlink;
}

static int addr_equal(const struct nm_addr *want, const struct nl_addr *have)
{
    return want->family == have->family && want->prefix == have->prefixlen &&
           strcmp(want->addr, have->addr) == 0 && strcmp(want->ifname, have->ifname) == 0;
}

static int link_wanted(const struct nm_model *m, const char *name)
{
    for (size_t i = 0; i < m->nlinks; i++) {
        if (strcmp(m->links[i].name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

int nm_policy_parse(const char *text, char *prefer, size_t prefersz, char *bearer,
                    size_t bearersz)
{
    struct nm_wan_policy pol;

    /* The document parser lives in wanmode.c (ADR-0032); this entry point is
     * the two-key view ADR-0020's tests and callers use, kept so the older
     * vocabulary still reads. */
    (void)nm_wan_policy_parse(text, &pol);
    if (prefer != NULL && prefersz > 0) {
        const char *word = pol.mode == NM_WAN_CELLULAR_PREFERRED
                               ? "bearer"
                               : (pol.mode == NM_WAN_ETHERNET_PREFERRED ? "wire"
                                                                       : nm_wan_mode_name(pol.mode));
        snprintf(prefer, prefersz, "%s", word);
    }
    if (bearer != NULL && bearersz > 0) {
        snprintf(bearer, bearersz, "%s", pol.bearer);
    }
    return 0;
}


void nm_model_own_addrs(struct nm_model *m, const char *ifname)
{
    if (ifname == NULL || ifname[0] == '\0' || m->nown_addrs >= 4) {
        return;
    }
    for (size_t i = 0; i < m->nown_addrs; i++) {
        if (strcmp(m->own_addrs[i], ifname) == 0) {
            return;
        }
    }
    snprintf(m->own_addrs[m->nown_addrs], sizeof(m->own_addrs[0]), "%s", ifname);
    m->nown_addrs++;
}

/* The arbiter's probe target (ADR-0021): the gateway of the default route an
 * uplink plan installed. The plan is the only writer that declares a route on
 * an interface the model does not otherwise address, so "a default route
 * whose device is in own_addrs" is exactly "the wire's next hop". It is
 * deliberately not the model's own routes: a lab model that declares a
 * default on a veth must not make the daemon ping there. */
int nm_probe_target(const struct nm_model *m, char *dev, size_t devsz, char *gw,
                    size_t gwsz)
{
    for (size_t i = 0; i < m->nroutes; i++) {
        const struct nm_route *r = &m->routes[i];
        int owned = 0;

        if (r->family != AF_INET || r->dst_len != 0 || r->gw[0] == '\0' ||
            r->dev[0] == '\0') {
            continue;
        }
        for (size_t k = 0; k < m->nown_addrs; k++) {
            if (strcmp(m->own_addrs[k], r->dev) == 0) {
                owned = 1;
                break;
            }
        }
        if (!owned) {
            continue;
        }
        if (dev != NULL && devsz > 0) {
            snprintf(dev, devsz, "%s", r->dev);
        }
        if (gw != NULL && gwsz > 0) {
            snprintf(gw, gwsz, "%s", r->gw);
        }
        return 1;
    }
    return 0;
}

static int addr_scope_declared(const struct nm_model *m, const char *ifname)
{
    for (size_t i = 0; i < m->nown_addrs; i++) {
        if (strcmp(m->own_addrs[i], ifname) == 0) {
            return 1;
        }
    }
    for (size_t i = 0; i < m->naddrs; i++) {
        if (strcmp(m->addrs[i].ifname, ifname) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Kernel-managed or link-scoped addresses are never reaped. */
static int addr_reapable(const struct nl_addr *a, int has_permanent)
{
    if (a->ifname[0] == '\0' || strcmp(a->ifname, "lo") == 0) {
        return 0;
    }
    if (a->family == AF_INET6 && a->prefixlen >= 64 && a->addr[0] == 'f' &&
        (strncmp(a->addr, "fe80", 4) == 0 || strncmp(a->addr, "fd00", 4) == 0)) {
        /* ULA is declared, not incidental; only link-local is skipped. */
        if (strncmp(a->addr, "fe80", 4) == 0) {
            return 0;
        }
    }
    if (a->family == AF_INET && strncmp(a->addr, "169.254.", 8) == 0) {
        return 0;
    }
    if (a->scope == 253 /* RT_SCOPE_LINK */) {
        return 0;
    }
    if (has_permanent && !(a->flags & IFA_F_PERMANENT)) {
        return 0;
    }
    return 1;
}

/* ---- the egress plan (ADR-0032) ---------------------------------------
 *
 * Five modes over the same two devices. The document (wanmode.c) says which
 * one; the kernel says what is there now; this function turns the difference
 * into ops. It is level-driven: every pass computes the whole answer, so a
 * route that reappeared (a redial, a boot script) is re-judged rather than
 * remembered.
 */

/* The lowest-metric IPv4 unicast default on |dev| in the main table. */
static const struct nl_route *default_on(const struct nl_state *st, const char *dev)
{
    const struct nl_route *best = NULL;

    if (dev == NULL || dev[0] == '\0') {
        return NULL;
    }
    for (size_t k = 0; k < st->nroutes; k++) {
        const struct nl_route *sr = &st->routes[k];

        if (sr->family != AF_INET || sr->dst_len != 0 || sr->table != 254 ||
            sr->type != RTN_UNICAST || sr->multipath || strcmp(sr->dev, dev) != 0) {
            continue;
        }
        if (best == NULL || sr->metric < best->metric) {
            best = sr;
        }
    }
    return best;
}

/* The split mode's own route: a default with RTA_MULTIPATH, and only ours. */
static const struct nl_route *default_mp(const struct nl_state *st)
{
    for (size_t k = 0; k < st->nroutes; k++) {
        const struct nl_route *sr = &st->routes[k];

        if (sr->family == AF_INET && sr->dst_len == 0 && sr->table == 254 &&
            sr->multipath && sr->proto == V5_RTPROT) {
            return sr;
        }
    }
    return NULL;
}

static struct nm_op *plan_del_default(struct nm_plan *p, const struct nl_route *sr)
{
    struct nm_op *op = plan_add(p, NM_OP_ROUTE_DEL, 6);

    if (op == NULL) {
        return NULL;
    }
    memset(&op->route, 0, sizeof(op->route));
    op->route.family = sr->family;
    snprintf(op->route.dst, sizeof(op->route.dst), "%s", sr->dst);
    op->route.dst_len = sr->dst_len;
    snprintf(op->route.gw, sizeof(op->route.gw), "%s", sr->gw);
    snprintf(op->route.dev, sizeof(op->route.dev), "%s", sr->dev);
    op->route.table = sr->table;
    op->route.metric = sr->metric;
    return op;
}

/* Delete every default on one device: an "only" mode removes the other path,
 * because a metric would leave the fallback that "preferred" already means. */
static int plan_suppress_dev(struct nm_plan *p, const struct nl_state *st, const char *dev)
{
    for (size_t k = 0; k < st->nroutes; k++) {
        const struct nl_route *sr = &st->routes[k];

        if (sr->family != AF_INET || sr->dst_len != 0 || sr->table != 254 ||
            sr->type != RTN_UNICAST || sr->multipath || strcmp(sr->dev, dev) != 0) {
            continue;
        }
        if (plan_del_default(p, sr) == NULL) {
            return -1;
        }
    }
    return 0;
}

/* The hop text the kernel reports ("gw/dev/weight;..."), built the same way
 * here so an installed route compares equal to the desired one instead of
 * being re-installed every reconcile. */
static void mp_text(char *out, size_t outsz, const struct nl_route *wire,
                    const struct nl_route *bearer, int wire_pct)
{
    snprintf(out, outsz, "%s/%s/%d;%s/%s/%d", wire->gw, wire->dev, wire_pct, bearer->gw,
             bearer->dev, 100 - wire_pct);
}

static int plan_wan(const struct nm_model *m, const struct nl_state *st, struct nm_plan *p)
{
    const struct nl_route *bearer = default_on(st, m->bearer_dev);
    const struct nl_route *wire = default_on(st, m->wire_dev);
    const struct nl_route *mp = default_mp(st);

    /* 1. An "only" mode removes the other side outright. The wire's route is
     *    S36wan's, not this daemon's, so deleting it is the one place this
     *    model touches a route it does not own - and the mode document is the
     *    operator's instruction to. The boot script installs it again when the
     *    mode stops asking (the control's applier re-runs S36wan for exactly
     *    that reason; see docs/archive/reference/wan-modes.md). */
    if (m->wan_suppress_wire && m->wire_dev[0] != '\0' &&
        plan_suppress_dev(p, st, m->wire_dev) != 0) {
        return -1;
    }
    if (m->wan_suppress_bearer && m->bearer_dev[0] != '\0' &&
        plan_suppress_dev(p, st, m->bearer_dev) != 0) {
        return -1;
    }

    /* 2. The bearer's default, when the arbiter owns it: the route is the
     *    modem bring-up's, so its gateway and table come from the dump. Two
     *    defaults on one device with different metrics are a race the kernel
     *    breaks by metric, not by intent, hence the reap of the others.
     *
     *    No default on the bearer means the modem has not dialled: nothing to
     *    move and nothing to copy. The one exception is a gateway this daemon
     *    saved before an "only" mode deleted the route - re-installing that is
     *    how ethernet_only hands the bearer back. */
    if (m->bearer_metric_set && m->bearer_dev[0] != '\0' && !m->wan_suppress_bearer) {
        int have_target = 0;
        char gw[64] = "";
        int onlink = 0;

        if (bearer != NULL) {
            snprintf(gw, sizeof(gw), "%s", bearer->gw);
            onlink = bearer->onlink;
        } else if (m->bearer_gw_saved[0] != '\0') {
            snprintf(gw, sizeof(gw), "%s", m->bearer_gw_saved);
            onlink = m->bearer_onlink_saved;
        }
        for (size_t k = 0; k < st->nroutes; k++) {
            const struct nl_route *sr = &st->routes[k];

            if (sr->family != AF_INET || sr->dst_len != 0 || sr->table != 254 ||
                sr->type != RTN_UNICAST || strcmp(sr->dev, m->bearer_dev) != 0) {
                continue;
            }
            if (sr->metric == m->bearer_metric) {
                have_target = 1;
                continue;
            }
            if (plan_del_default(p, sr) == NULL) {
                return -1;
            }
        }
        if (!have_target && gw[0] != '\0') {
            struct nm_op *op = plan_add(p, NM_OP_ROUTE_SET, 50);

            if (op == NULL) {
                return -1;
            }
            op->route.family = AF_INET;
            op->route.dst_len = 0;
            snprintf(op->route.dev, sizeof(op->route.dev), "%s", m->bearer_dev);
            snprintf(op->route.gw, sizeof(op->route.gw), "%s", gw);
            op->route.table = 254;
            op->route.metric = m->bearer_metric;
            op->route.onlink = onlink;
            op_route_text(op, "set");
        }
    }

    /* 3. The split: one default, two weighted next hops. The kernel hashes each
     *    flow's 5-tuple and picks a hop by weight, so both links carry traffic
     *    at the ratio the document asked for. */
    if (m->wan_split) {
        if (wire != NULL && bearer != NULL && m->wire_dev[0] != '\0') {
            char want[192];

            mp_text(want, sizeof(want), wire, bearer, m->wan.weight);
            if (mp == NULL || strcmp(mp->mp, want) != 0) {
                struct nm_op *op;

                if (mp != NULL && plan_del_default(p, mp) == NULL) {
                    return -1;
                }
                op = plan_add(p, NM_OP_ROUTE_MP, 50);
                if (op == NULL) {
                    return -1;
                }
                memset(&op->route, 0, sizeof(op->route));
                op->route.family = AF_INET;
                op->route.dst_len = 0;
                op->route.table = 254;
                op->route.metric = 0;
                op->nnh = 2;
                snprintf(op->nh[0].gw, sizeof(op->nh[0].gw), "%s", wire->gw);
                snprintf(op->nh[0].dev, sizeof(op->nh[0].dev), "%s", wire->dev);
                op->nh[0].weight = m->wan.weight;
                op->nh[0].onlink = wire->onlink;
                snprintf(op->nh[1].gw, sizeof(op->nh[1].gw), "%s", bearer->gw);
                snprintf(op->nh[1].dev, sizeof(op->nh[1].dev), "%s", bearer->dev);
                op->nh[1].weight = 100 - m->wan.weight;
                op->nh[1].onlink = bearer->onlink;
                op_route_text(op, "split");
            }
        }
    } else if (mp != NULL) {
        /* The mode stopped splitting: the multipath route goes, and the two
         * device defaults it sat beside carry on. */
        if (plan_del_default(p, mp) == NULL) {
            return -1;
        }
    }
    return 0;
}


int nm_plan_build(const struct nm_model *m, const struct nl_state *st, struct nm_plan *p)
{
    memset(p->ops, 0, p->cap * sizeof(*p->ops));
    p->nops = 0;
    p->adds = p->dels = p->sets = p->conflicts = 0;
    p->nwarnings = 0;
    p->err[0] = '\0';

    /* Stale links first (admin down happens with delete). */
    if (m->delete_stale_links) {
        for (size_t i = 0; i < st->nlinks; i++) {
            const struct nl_link *sl = &st->links[i];
            struct nm_op *op;
            if (link_wanted(m, sl->name)) {
                continue;
            }
            if (strcmp(sl->kind, "dummy") != 0 && strcmp(sl->kind, "veth") != 0 &&
                strcmp(sl->kind, "bridge") != 0 && strcmp(sl->kind, "vlan") != 0) {
                continue;
            }
            op = plan_add(p, NM_OP_LINK_DEL, 8);
            if (op == NULL) {
                return -1;
            }
            op->ifindex = sl->ifindex;
            snprintf(op->ifname, sizeof(op->ifname), "%s", sl->name);
            snprintf(op->link.name, sizeof(op->link.name), "%s", sl->name);
            op->link.kind = NM_KIND_DUMMY;
            op_link_text(op, "del");
        }
    }

    /* Desired links: create, then bring up / set mtu / enslave. */
    for (size_t i = 0; i < m->nlinks; i++) {
        const struct nm_link *wl = &m->links[i];
        const struct nl_link *sl = nl_find_link(st, wl->name);
        struct nm_op *op;

        if (sl != NULL) {
            const char *want_kind = nm_kind_name(wl->kind);
            if (wl->kind != NM_KIND_PHYSICAL && strcmp(sl->kind, want_kind) != 0) {
                plan_warn(p, "%s: kind %s but kernel has %s", wl->name, want_kind, sl->kind);
                continue;
            }
            if (wl->kind == NM_KIND_PHYSICAL) {
                if (sl->flags == 0 && !wl->up) {
                    /* nothing */
                }
            }
            if ((wl->mtu > 0 && sl->mtu != wl->mtu) || (wl->up && !(sl->flags & IFF_UP))) {
                op = plan_add(p, NM_OP_LINK_SET, 30);
                if (op == NULL) {
                    return -1;
                }
                op->ifindex = sl->ifindex;
                snprintf(op->ifname, sizeof(op->ifname), "%s", wl->name);
                op->link = *wl;
                snprintf(op->text, sizeof(op->text), "link.set %s up=%d mtu=%d", wl->name, wl->up,
                         wl->mtu > 0 ? wl->mtu : sl->mtu);
            }
            if (plan_link_mac(p, wl, sl) != 0) {
                return -1;
            }
            if (wl->master[0] != '\0' && strcmp(sl->master_name, wl->master) != 0) {
                op = plan_add(p, NM_OP_LINK_MASTER, 20);
                if (op == NULL) {
                    return -1;
                }
                op->ifindex = sl->ifindex;
                snprintf(op->ifname, sizeof(op->ifname), "%s", wl->name);
                op->link = *wl;
                snprintf(op->text, sizeof(op->text), "link.master %s master=%s", wl->name, wl->master);
            }
            continue;
        }
        if (wl->kind == NM_KIND_PHYSICAL) {
            if (!wl->implicit_peer) {
                plan_note(p, "%s: physical device is absent", wl->name);
                continue;
            }
            /* veth peer: comes up with the veth link, still needs up/mtu. */
            if (wl->up || wl->mtu > 0) {
                op = plan_add(p, NM_OP_LINK_SET, 30);
                if (op == NULL) {
                    return -1;
                }
                op->link = *wl;
                snprintf(op->text, sizeof(op->text), "link.set %s up=%d mtu=%d (veth peer)",
                         wl->name, wl->up, wl->mtu);
            }
            continue;
        }
        op = plan_add(p, NM_OP_LINK_ADD, 10);
        if (op == NULL) {
            return -1;
        }
        op->link = *wl;
        op_link_text(op, "add");
        if (plan_link_mac(p, wl, NULL) != 0) {
            return -1;
        }
        if (wl->up || wl->mtu > 0) {
            op = plan_add(p, NM_OP_LINK_SET, 30);
            if (op == NULL) {
                return -1;
            }
            op->link = *wl;
            snprintf(op->text, sizeof(op->text), "link.set %s up=%d mtu=%d", wl->name, wl->up, wl->mtu);
        }
        if (wl->master[0] != '\0') {
            op = plan_add(p, NM_OP_LINK_MASTER, 20);
            if (op == NULL) {
                return -1;
            }
            op->link = *wl;
            snprintf(op->text, sizeof(op->text), "link.master %s master=%s", wl->name, wl->master);
        }
    }

    /* Addresses: desired adds. */
    for (size_t i = 0; i < m->naddrs; i++) {
        const struct nm_addr *wa = &m->addrs[i];
        int found = 0, prefix_mismatch = 0;
        struct nm_op *op;

        for (size_t k = 0; k < st->naddrs; k++) {
            const struct nl_addr *sa = &st->addrs[k];
            if (strcmp(sa->ifname, wa->ifname) != 0) {
                continue;
            }
            if (sa->family != wa->family || strcmp(sa->addr, wa->addr) != 0) {
                continue;
            }
            if (sa->prefixlen == wa->prefix) {
                found = 1;
                break;
            }
            prefix_mismatch = 1;
        }
        if (found) {
            continue;
        }
        if (prefix_mismatch) {
            op = plan_add(p, NM_OP_ADDR_DEL, 7);
            if (op == NULL) {
                return -1;
            }
            op->addr = *wa;
            op_addr_text(op, "del");
        }
        op = plan_add(p, NM_OP_ADDR_ADD, 40);
        if (op == NULL) {
            return -1;
        }
        op->addr = *wa;
        op_addr_text(op, "add");
    }

    /* Addresses: reap stale declared-scope addresses. */
    if (m->reconcile_addresses) {
        for (size_t k = 0; k < st->naddrs; k++) {
            const struct nl_addr *sa = &st->addrs[k];
            int wanted = 0;
            struct nm_op *op;

            if (!addr_scope_declared(m, sa->ifname)) {
                continue;
            }
            for (size_t i = 0; i < m->naddrs; i++) {
                if (addr_equal(&m->addrs[i], sa)) {
                    wanted = 1;
                    break;
                }
            }
            if (wanted || !addr_reapable(sa, 1)) {
                continue;
            }
            op = plan_add(p, NM_OP_ADDR_DEL, 7);
            if (op == NULL) {
                return -1;
            }
            memset(&op->addr, 0, sizeof(op->addr));
            snprintf(op->addr.ifname, sizeof(op->addr.ifname), "%s", sa->ifname);
            snprintf(op->addr.addr, sizeof(op->addr.addr), "%s", sa->addr);
            op->addr.family = sa->family;
            op->addr.prefix = sa->prefixlen;
            op_addr_text(op, "del");
        }
    }

    /* Routes: desired upserts. */
    for (size_t i = 0; i < m->nroutes; i++) {
        const struct nm_route *wr = &m->routes[i];
        int found = 0;
        struct nm_op *op;

        for (size_t k = 0; k < st->nroutes; k++) {
            const struct nl_route *sr = &st->routes[k];
            if (route_equal(wr, sr) && sr->proto == V5_RTPROT) {
                found = 1;
                break;
            }
        }
        if (found) {
            continue;
        }
        op = plan_add(p, NM_OP_ROUTE_SET, 50);
        if (op == NULL) {
            return -1;
        }
        op->route = *wr;
        op_route_text(op, "set");
    }

    /* Routes: reap stale v5-managed routes. */
    for (size_t k = 0; k < st->nroutes; k++) {
        const struct nl_route *sr = &st->routes[k];
        int wanted = 0;
        struct nm_op *op;

        if (sr->proto != V5_RTPROT || sr->table == 255 || sr->type != RTN_UNICAST) {
            continue;
        }
        /* The split mode's multipath default is installed outside the route
         * list on purpose (its key is "default" with no device or gateway),
         * so the reaper must not read it as stale: it is judged by plan_wan
         * against the hop list, not by membership in the model. */
        if (sr->multipath) {
            continue;
        }
        /* The arbiter's route is not a stale v5 route. It is installed with
         * this daemon's protocol and moves between metrics, so the reaper would
         * delete it on the next pass (it is not in the model's route list) and
         * the arbiter would re-add it - a flap every reconcile, and once the
         * delete won there was no incumbent left to copy a gateway from, so the
         * bearer lost its default for good. Measured on alpha.27.dev.14. */
        if (m->bearer_metric_set && strcmp(sr->dev, m->bearer_dev) == 0) {
            continue;
        }
        for (size_t i = 0; i < m->nroutes; i++) {
            const struct nm_route *wr = &m->routes[i];
            if (route_dst_same(wr, sr) && wr->table == sr->table &&
                wr->metric == sr->metric) {
                wanted = 1;
                break;
            }
        }
        if (wanted) {
            continue;
        }
        op = plan_add(p, NM_OP_ROUTE_DEL, 6);
        if (op == NULL) {
            return -1;
        }
        memset(&op->route, 0, sizeof(op->route));
        op->route.family = sr->family;
        snprintf(op->route.dst, sizeof(op->route.dst), "%s", sr->dst);
        op->route.dst_len = sr->dst_len;
        snprintf(op->route.gw, sizeof(op->route.gw), "%s", sr->gw);
        snprintf(op->route.dev, sizeof(op->route.dev), "%s", sr->dev);
        op->route.table = sr->table;
        op->route.metric = sr->metric;
        op_route_text(op, "del");
    }


    /* (the default-path block this used to hold is plan_wan, above) */
    if (plan_wan(m, st, p) != 0) {
        return -1;
    }

    /* Rules: desired upserts (delete+add when the slot is occupied differently). */
    for (size_t i = 0; i < m->nrules; i++) {
        const struct nm_rule *wr = &m->rules[i];
        const struct nl_rule *occupied = NULL;
        int converged = 0;
        struct nm_op *op;

        for (size_t k = 0; k < st->nrules; k++) {
            const struct nl_rule *sr = &st->rules[k];
            if (sr->family != wr->family || sr->priority != wr->priority) {
                continue;
            }
            if (sr->table == wr->table && sr->mark == wr->mark && sr->mask == wr->mask) {
                converged = 1;
                break;
            }
            occupied = sr;
        }
        if (converged) {
            continue;
        }
        if (occupied != NULL) {
            op = plan_add(p, NM_OP_RULE_DEL, 5);
            if (op == NULL) {
                return -1;
            }
            op->rule = *wr;
            op_rule_text(op, "del");
        }
        op = plan_add(p, NM_OP_RULE_ADD, 60);
        if (op == NULL) {
            return -1;
        }
        op->rule = *wr;
        op_rule_text(op, "add");
    }

    /* Rules: reap stale v5-range rules. */
    for (size_t k = 0; k < st->nrules; k++) {
        const struct nl_rule *sr = &st->rules[k];
        int wanted = 0;
        struct nm_op *op;

        if (sr->priority < (int)m->rule_prio_min || sr->priority > (int)m->rule_prio_max) {
            continue;
        }
        for (size_t i = 0; i < m->nrules; i++) {
            if (m->rules[i].family == sr->family && m->rules[i].priority == sr->priority) {
                wanted = 1;
                break;
            }
        }
        if (wanted) {
            continue;
        }
        op = plan_add(p, NM_OP_RULE_DEL, 5);
        if (op == NULL) {
            return -1;
        }
        memset(&op->rule, 0, sizeof(op->rule));
        op->rule.family = sr->family;
        op->rule.priority = sr->priority;
        op->rule.table = sr->table;
        op->rule.mark = sr->mark;
        op->rule.mask = sr->mask;
        op_rule_text(op, "del");
    }

    /* Stable insertion sort by execution order. */
    for (size_t i = 1; i < p->nops; i++) {
        struct nm_op tmp = p->ops[i];
        size_t j = i;
        while (j > 0 && p->ops[j - 1].order > tmp.order) {
            p->ops[j] = p->ops[j - 1];
            j--;
        }
        p->ops[j] = tmp;
    }
    return 0;
}

/* ---- JSON emitters --------------------------------------------------- */

static int op_json(const struct nm_op *op, struct jbuf *b)
{
    const char *name = "?";
    switch (op->kind) {
    case NM_OP_LINK_ADD: name = "link.add"; break;
    case NM_OP_LINK_DEL: name = "link.del"; break;
    case NM_OP_LINK_SET: name = "link.set"; break;
    case NM_OP_LINK_MASTER: name = "link.master"; break;
    case NM_OP_LINK_MAC: name = "link.mac"; break;
    case NM_OP_ADDR_ADD: name = "addr.add"; break;
    case NM_OP_ADDR_DEL: name = "addr.del"; break;
    case NM_OP_ROUTE_SET: name = "route.set"; break;
    case NM_OP_ROUTE_DEL: name = "route.del"; break;
    case NM_OP_ROUTE_MP: name = "route.split"; break;
    case NM_OP_RULE_ADD: name = "rule.add"; break;
    case NM_OP_RULE_DEL: name = "rule.del"; break;
    }
    if (jb_obj(b) != 0) {
        return -1;
    }
    if (jb_kv_str(b, "op", name) != 0 || jb_kv_str(b, "text", op->text) != 0) {
        return -1;
    }
    switch (op->kind) {
    case NM_OP_LINK_ADD:
    case NM_OP_LINK_DEL:
    case NM_OP_LINK_SET:
    case NM_OP_LINK_MASTER:
    case NM_OP_LINK_MAC:
        if (jb_kv_str(b, "device", op->link.name) != 0 ||
            jb_kv_str(b, "kind", nm_kind_name(op->link.kind)) != 0 ||
            jb_kv_bool(b, "up", op->link.up) != 0 ||
            jb_kv_int(b, "mtu", op->link.mtu) != 0) {
            return -1;
        }
        if (op->link.master[0] != '\0' && jb_kv_str(b, "master", op->link.master) != 0) {
            return -1;
        }
        if (op->link.mac[0] != '\0' && jb_kv_str(b, "mac", op->link.mac) != 0) {
            return -1;
        }
        break;
    case NM_OP_ADDR_ADD:
    case NM_OP_ADDR_DEL:
        if (jb_kv_str(b, "device", op->addr.ifname) != 0 ||
            jb_kv_str(b, "address", op->addr.addr) != 0 ||
            jb_kv_int(b, "prefix", op->addr.prefix) != 0 ||
            jb_kv_str(b, "family", nm_family_text(op->addr.family)) != 0) {
            return -1;
        }
        break;
    case NM_OP_ROUTE_SET:
    case NM_OP_ROUTE_DEL:
        if (jb_kv_str(b, "device", op->route.dev) != 0 ||
            jb_kv_str(b, "dst", op->route.dst_len > 0 ? op->route.dst : "default") != 0 ||
            jb_kv_int(b, "prefix", op->route.dst_len) != 0 ||
            jb_kv_str(b, "gateway", op->route.gw) != 0 ||
            jb_kv_int(b, "table", op->route.table) != 0 ||
            jb_kv_int(b, "metric", op->route.metric) != 0 ||
            jb_kv_str(b, "family", nm_family_text(op->route.family)) != 0) {
            return -1;
        }
        break;
    case NM_OP_ROUTE_MP:
        if (jb_kv_str(b, "dst", "default") != 0 ||
            jb_kv_int(b, "table", op->route.table) != 0 ||
            jb_kv_int(b, "metric", op->route.metric) != 0 ||
            jb_key(b, "hops") != 0 || jb_arr(b) != 0) {
            return -1;
        }
        for (int i = 0; i < op->nnh; i++) {
            if (jb_comma(b) != 0 || jb_obj(b) != 0 ||
                jb_kv_str(b, "device", op->nh[i].dev) != 0 ||
                jb_kv_str(b, "gateway", op->nh[i].gw) != 0 ||
                jb_kv_int(b, "weight", op->nh[i].weight) != 0 ||
                jb_kv_bool(b, "onlink", op->nh[i].onlink) != 0 || jb_obj_end(b) != 0) {
                return -1;
            }
        }
        if (jb_arr_end(b) != 0) {
            return -1;
        }
        break;
    case NM_OP_RULE_ADD:
    case NM_OP_RULE_DEL:
        if (jb_kv_int(b, "priority", op->rule.priority) != 0 ||
            jb_kv_int(b, "table", op->rule.table) != 0 ||
            jb_kv_int(b, "fwmark", (long long)op->rule.mark) != 0 ||
            jb_kv_int(b, "fwmask", (long long)op->rule.mask) != 0 ||
            jb_kv_str(b, "family", nm_family_text(op->rule.family)) != 0) {
            return -1;
        }
        break;
    }
    return jb_obj_end(b);
}

int nm_plan_json(const struct nm_plan *p, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.net.plan.v1") != 0 ||
        jb_kv_bool(&b, "converged", p->nops == 0 && p->conflicts == 0) != 0 ||
        jb_key(&b, "ops") != 0 || jb_arr(&b) != 0) {
        rc = -1;
    }
    for (size_t i = 0; rc == 0 && i < p->nops; i++) {
        if (jb_comma(&b) != 0 || op_json(&p->ops[i], &b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_arr_end(&b) != 0) {
        rc = -1;
    }
    if (rc == 0 &&
        (jb_kv_int(&b, "adds", (long long)p->adds) != 0 ||
         jb_kv_int(&b, "dels", (long long)p->dels) != 0 ||
         jb_kv_int(&b, "sets", (long long)p->sets) != 0 ||
         jb_kv_int(&b, "conflicts", (long long)p->conflicts) != 0)) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "warnings") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < p->nwarnings; i++) {
            if (jb_comma(&b) != 0 || jb_str(&b, p->warnings[i]) != 0) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && p->err[0] != '\0' && jb_kv_str(&b, "error", p->err) != 0) {
        rc = -1;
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

int nm_model_json(const struct nm_model *m, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.net.model.v1") != 0 ||
        jb_kv_str(&b, "name", m->name) != 0 ||
        jb_kv_bool(&b, "reconcile_addresses", m->reconcile_addresses) != 0 ||
        jb_kv_bool(&b, "delete_stale_links", m->delete_stale_links) != 0 ||
        jb_kv_int(&b, "reconcile_interval_ms", m->reconcile_interval_ms) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "sysctls") == 0 && jb_obj(&b) == 0) {
        for (size_t i = 0; i < m->nsysctls; i++) {
            if (jb_kv_str(&b, m->sysctls[i].key, m->sysctls[i].value) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_obj_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "interfaces") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < m->nlinks; i++) {
            const struct nm_link *l = &m->links[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "name", l->name) != 0 ||
                jb_kv_str(&b, "kind", nm_kind_name(l->kind)) != 0 ||
                jb_kv_bool(&b, "up", l->up) != 0 ||
                jb_kv_int(&b, "mtu", l->mtu) != 0) {
                rc = -1;
                break;
            }
            if (l->peer[0] != '\0' && jb_kv_str(&b, "peer", l->peer) != 0) {
                rc = -1;
            }
            if (l->parent[0] != '\0' && jb_kv_str(&b, "link", l->parent) != 0) {
                rc = -1;
            }
            if (l->vid != 0 && jb_kv_int(&b, "id", l->vid) != 0) {
                rc = -1;
            }
            if (l->master[0] != '\0' && jb_kv_str(&b, "master", l->master) != 0) {
                rc = -1;
            }
            if (l->mac[0] != '\0' && jb_kv_str(&b, "mac", l->mac) != 0) {
                rc = -1;
            }
            if (jb_obj_end(&b) != 0) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "addresses") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < m->naddrs; i++) {
            const struct nm_addr *a = &m->addrs[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "interface", a->ifname) != 0 ||
                jb_kv_str(&b, "address", a->addr) != 0 ||
                jb_kv_int(&b, "prefix", a->prefix) != 0 ||
                jb_kv_str(&b, "family", nm_family_text(a->family)) != 0 ||
                jb_kv_bool(&b, "prefix_route", a->prefix_route) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "routes") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < m->nroutes; i++) {
            const struct nm_route *r = &m->routes[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "dst", r->dst_len > 0 ? r->dst : "default") != 0 ||
                jb_kv_int(&b, "prefix", r->dst_len) != 0 ||
                jb_kv_str(&b, "gateway", r->gw) != 0 ||
                jb_kv_str(&b, "device", r->dev) != 0 ||
                jb_kv_int(&b, "table", r->table) != 0 ||
                jb_kv_int(&b, "metric", r->metric) != 0 ||
                jb_kv_str(&b, "family", nm_family_text(r->family)) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "rules") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < m->nrules; i++) {
            const struct nm_rule *r = &m->rules[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_int(&b, "priority", r->priority) != 0 ||
                jb_kv_int(&b, "table", r->table) != 0 ||
                jb_kv_int(&b, "fwmark", (long long)r->mark) != 0 ||
                jb_kv_int(&b, "fwmask", (long long)r->mask) != 0 ||
                jb_kv_str(&b, "family", nm_family_text(r->family)) != 0 ||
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

int nm_state_json(const struct nl_state *st, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 || jb_kv_str(&b, "schema", "v5.net.state.v1") != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "links") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < st->nlinks; i++) {
            const struct nl_link *l = &st->links[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "name", l->name) != 0 ||
                jb_kv_int(&b, "ifindex", l->ifindex) != 0 ||
                jb_kv_str(&b, "kind", l->kind) != 0 ||
                jb_kv_bool(&b, "up", (l->flags & IFF_UP) != 0) != 0 ||
                jb_kv_int(&b, "mtu", l->mtu) != 0 ||
                jb_kv_str(&b, "operstate", l->operstate) != 0 ||
                jb_kv_str(&b, "mac", l->addr) != 0 ||
                jb_kv_str(&b, "master", l->master_name) != 0 ||
                jb_kv_int(&b, "vlan_id", l->vlan_id) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "addresses") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < st->naddrs; i++) {
            const struct nl_addr *a = &st->addrs[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "interface", a->ifname) != 0 ||
                jb_kv_str(&b, "address", a->addr) != 0 ||
                jb_kv_int(&b, "prefix", a->prefixlen) != 0 ||
                jb_kv_str(&b, "family", nm_family_text(a->family)) != 0 ||
                jb_kv_bool(&b, "permanent", (a->flags & IFA_F_PERMANENT) != 0) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "routes") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < st->nroutes; i++) {
            const struct nl_route *r = &st->routes[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "dst", r->dst_len > 0 ? r->dst : "default") != 0 ||
                jb_kv_int(&b, "prefix", r->dst_len) != 0 ||
                jb_kv_str(&b, "gateway", r->gw) != 0 ||
                jb_kv_str(&b, "device", r->dev) != 0 ||
                jb_kv_int(&b, "table", r->table) != 0 ||
                jb_kv_int(&b, "metric", r->metric) != 0 ||
                jb_kv_int(&b, "protocol", (long long)r->proto) != 0 ||
                jb_kv_str(&b, "family", nm_family_text(r->family)) != 0) {
                rc = -1;
                break;
            }
            /* The split mode's route: a reader (and the dump) must be able to
             * see that a default is a multipath and what its hops are, or the
             * only visible fact is "default, no device, metric 0". */
            if (r->multipath && (jb_kv_bool(&b, "multipath", 1) != 0 ||
                                 jb_kv_str(&b, "hops", r->mp) != 0)) {
                rc = -1;
                break;
            }
            if (jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "rules") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < st->nrules; i++) {
            const struct nl_rule *r = &st->rules[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_int(&b, "priority", r->priority) != 0 ||
                jb_kv_int(&b, "table", r->table) != 0 ||
                jb_kv_int(&b, "fwmark", (long long)r->mark) != 0 ||
                jb_kv_int(&b, "fwmask", (long long)r->mask) != 0 ||
                jb_kv_str(&b, "family", nm_family_text(r->family)) != 0 ||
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

/* ---- sysctls ---------------------------------------------------------- */

int nm_sysctl_path(const char *key, const char *root, char *out, size_t outsz)
{
    char tmp[128];
    size_t n;
    if (!sysctl_key_valid(key) || root == NULL) {
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s", key);
    n = strlen(tmp);
    for (size_t i = 0; i < n; i++) {
        if (tmp[i] == '.') {
            tmp[i] = '/';
        }
    }
    if (snprintf(out, outsz, "%s/%s", root, tmp) >= (int)outsz) {
        return -1;
    }
    return 0;
}

int nm_sysctl_read(const char *root, const char *key, char *out, size_t outsz)
{
    char path[320];
    FILE *fp;
    size_t n;

    if (nm_sysctl_path(key, root, path, sizeof(path)) != 0) {
        return -1;
    }
    fp = fopen(path, "r");
    if (fp == NULL) {
        return -1;
    }
    if (fgets(out, (int)outsz, fp) == NULL) {
        fclose(fp);
        out[0] = '\0';
        return -1;
    }
    fclose(fp);
    n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ' ||
                     out[n - 1] == '\t')) {
        out[--n] = '\0';
    }
    return 0;
}

static int sysctl_write(const char *root, const char *key, const char *value)
{
    char path[320];
    int fd;
    char data[NM_SYSCTL_VALUE + 4];

    if (nm_sysctl_path(key, root, path, sizeof(path)) != 0) {
        return -1;
    }
    snprintf(data, sizeof(data), "%s\n", value);
    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (write(fd, data, strlen(data)) != (ssize_t)strlen(data)) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

int nm_sysctl_apply(const struct nm_model *m, const char *root, int dry_run,
                    struct nm_sysctl_result *res, char *err, size_t errsz)
{
    memset(res, 0, sizeof(*res));
    res->total = (int)m->nsysctls;
    for (size_t i = 0; i < m->nsysctls; i++) {
        const struct nm_sysctl *s = &m->sysctls[i];
        char current[NM_SYSCTL_VALUE * 2];
        char path[320];

        if (nm_sysctl_read(root, s->key, current, sizeof(current)) != 0) {
            res->failed++;
            if (res->failed <= 2 && err != NULL && errsz > 0) {
                (void)nm_sysctl_path(s->key, root, path, sizeof(path));
                snprintf(res->errors[res->failed - 1], sizeof(res->errors[0]), "%.80s: read %.120s",
                         s->key, path);
            }
            continue;
        }
        if (strcmp(current, s->value) == 0) {
            continue;
        }
        res->drift++;
        if (dry_run) {
            continue;
        }
        if (sysctl_write(root, s->key, s->value) != 0 ||
            nm_sysctl_read(root, s->key, current, sizeof(current)) != 0 ||
            strcmp(current, s->value) != 0) {
            res->failed++;
            if (res->failed <= 2 && err != NULL && errsz > 0) {
                snprintf(res->errors[res->failed - 1], sizeof(res->errors[0]),
                         "%.80s: write %s failed", s->key, s->value);
            }
            continue;
        }
        res->applied++;
    }
    if (res->failed > 0 && err != NULL && errsz > 0) {
        snprintf(err, errsz, "%.180s", res->errors[0]);
    }
    return res->failed == 0 ? 0 : -1;
}
