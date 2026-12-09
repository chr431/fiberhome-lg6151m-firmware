/* uplinkplan - what V5 accepts from an uplink plugin, and nothing more.
 *
 * The rules are ADR-0019's: the plugin describes an address, a gateway and a
 * metric; V5 decides whether that is a thing this box may have. Everything a
 * plan could ask for that is not in this file is refused, so a plugin cannot
 * reach the firewall, the LAN or another interface by asking nicely.
 * Original code, MIT.
 */
#define _GNU_SOURCE
#include "uplinkplan.h"

#include "netjson.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail(char *err, size_t errsz, const char *fmt, ...)
{
    va_list ap;

    if (err != NULL && errsz > 0) {
        va_start(ap, fmt);
        vsnprintf(err, errsz, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static int ipv4_parse(const char *text, unsigned *out)
{
    struct in_addr a;

    if (text == NULL || text[0] == '\0') {
        return -1;
    }
    if (inet_pton(AF_INET, text, &a) != 1) {
        return -1;
    }
    *out = ntohl(a.s_addr);
    return 0;
}

static unsigned prefix_mask(int prefix)
{
    if (prefix <= 0) {
        return 0u;
    }
    if (prefix >= 32) {
        return 0xFFFFFFFFu;
    }
    return 0xFFFFFFFFu << (32 - prefix);
}

static int same_network(unsigned a, unsigned b, int prefix)
{
    unsigned mask = prefix_mask(prefix);

    return (a & mask) == (b & mask);
}

static int cidr_parse(const char *text, unsigned *net, int *prefix)
{
    char buf[64];
    const char *slash;
    size_t len;
    char *end = NULL;
    long value;

    if (text == NULL || text[0] == '\0') {
        return -1;
    }
    slash = strchr(text, '/');
    if (slash == NULL) {
        return -1;
    }
    len = (size_t)(slash - text);
    if (len == 0 || len >= sizeof(buf)) {
        return -1;
    }
    memcpy(buf, text, len);
    buf[len] = '\0';
    if (ipv4_parse(buf, net) != 0) {
        return -1;
    }
    value = strtol(slash + 1, &end, 10);
    if (end == NULL || *end != '\0' || value < 0 || value > 32) {
        return -1;
    }
    *prefix = (int)value;
    return 0;
}

/* Does addr/prefix share a network with the CIDR? Used to keep a plan off the
 * LAN and off the bearer's own subnet, where a host route would hijack it. */
static int overlaps_cidr(const char *cidr, unsigned addr, int prefix)
{
    unsigned net = 0;
    int net_prefix = 32;
    int narrower;

    if (cidr == NULL || cidr[0] == '\0') {
        return 0;
    }
    if (cidr_parse(cidr, &net, &net_prefix) != 0) {
        return 1;               /* an unparsable guard must not become a hole */
    }
    narrower = prefix < net_prefix ? prefix : net_prefix;
    return same_network(addr, net, narrower);
}

static int usable_host(unsigned addr)
{
    if ((addr & 0xFF000000u) == 0x00000000u) {      /* 0.0.0.0/8 */
        return 0;
    }
    if ((addr & 0xFF000000u) == 0x7F000000u) {      /* loopback */
        return 0;
    }
    if ((addr & 0xF0000000u) == 0xE0000000u) {      /* multicast */
        return 0;
    }
    if (addr == 0xFFFFFFFFu) {                      /* limited broadcast */
        return 0;
    }
    return 1;
}

static int key_known(const char *key)
{
    static const char *const known[] = {
        "schema", "device", "address", "prefix", "gateway", "metric", "ttl_s", "note"
    };

    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(key, known[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static void copy_note(char *dst, size_t dstsz, const char *src)
{
    size_t n = 0;

    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    for (; src[n] != '\0' && n + 1 < dstsz; n++) {
        unsigned char ch = (unsigned char)src[n];
        dst[n] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : ' ';
    }
    dst[n] = '\0';
}

int uplink_ipv4_host(const char *text, unsigned *out)
{
    return ipv4_parse(text, out) == 0 && usable_host(*out) ? 0 : -1;
}

int uplink_ipv4_in_cidr(const char *cidr, unsigned addr, int prefix)
{
    return overlaps_cidr(cidr, addr, prefix);
}

int uplink_plan_parse(struct uplink_plan *p, const char *text, size_t len,
                      const struct uplink_env *env, char *err, size_t errsz)
{
    struct jdoc *doc;
    struct jval *root;
    char jerr[192];
    const char *schema, *device, *address, *gateway;
    unsigned addr = 0, gw = 0;
    long long prefix, metric, ttl;

    if (p == NULL || env == NULL || env->device == NULL) {
        return fail(err, errsz, "internal: no plan or no environment");
    }
    memset(p, 0, sizeof(*p));
    if (len == 0) {
        return fail(err, errsz, "the plugin printed nothing");
    }
    if (len > UPLINK_OUTPUT_MAX) {
        return fail(err, errsz, "the plugin printed %zu bytes, over the %d-byte cap",
                    len, UPLINK_OUTPUT_MAX);
    }
    doc = jparse(text, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return fail(err, errsz, "stdout is not one JSON object: %s", jerr);
    }
    root = jroot(doc);
    if (!jis_obj(root)) {
        jdoc_free(doc);
        return fail(err, errsz, "the plan must be a JSON object");
    }
    for (size_t i = 0; i < jobj_len(root); i++) {
        const char *key = jobj_key(root, i);
        if (key == NULL || !key_known(key)) {
            char copy[64];
            snprintf(copy, sizeof(copy), "%s", key != NULL ? key : "?");
            jdoc_free(doc);
            return fail(err, errsz,
                        "unknown field \"%s\": a plan says address, gateway and metric only",
                        copy);
        }
    }
    schema = jobj_str(root, "schema", "");
    if (strcmp(schema, UPLINK_SCHEMA) != 0) {
        jdoc_free(doc);
        return fail(err, errsz, "schema \"%s\" is not \"%s\"", schema, UPLINK_SCHEMA);
    }
    device = jobj_str(root, "device", env->device);
    if (strcmp(device, env->device) != 0) {
        char copy[32];
        snprintf(copy, sizeof(copy), "%s", device);
        jdoc_free(doc);
        return fail(err, errsz, "device \"%s\": the plan owns %s only", copy, env->device);
    }
    gateway = jobj_str(root, "gateway", NULL);
    address = jobj_str(root, "address", NULL);
    prefix = jobj_int(root, "prefix", 0);
    metric = jobj_int(root, "metric", -1);
    ttl = jobj_int(root, "ttl_s", 0);
    if (gateway == NULL) {
        /* Session plan: the plugin authenticated and has nothing to install. */
        if (ttl == 0) {
            jdoc_free(doc);
            return fail(err, errsz, "a plan must name a gateway, or a ttl_s for a session login");
        }
        if (address != NULL || prefix != 0 || metric != -1) {
            jdoc_free(doc);
            return fail(err, errsz, "a session plan (ttl_s) takes no address, prefix or metric");
        }
        if (ttl < 1 || ttl > 3600) {
            jdoc_free(doc);
            return fail(err, errsz, "a session plan needs ttl_s in 1..3600 (got %lld)", ttl);
        }
    } else if (ipv4_parse(gateway, &gw) != 0 || !usable_host(gw)) {
        jdoc_free(doc);
        return fail(err, errsz, "gateway \"%s\" is not a usable IPv4 address", gateway);
    } else if (ttl != 0) {
        jdoc_free(doc);
        return fail(err, errsz, "a network plan takes no ttl_s: it either installs or only asserts");
    }
    if (address == NULL) {
        if (prefix != 0) {
            jdoc_free(doc);
            return fail(err, errsz, "prefix without address");
        }
    } else {
        if (ipv4_parse(address, &addr) != 0 || !usable_host(addr)) {
            jdoc_free(doc);
            return fail(err, errsz, "address \"%s\" is not a usable IPv4 host address", address);
        }
        if (prefix < 1 || prefix > 32) {
            jdoc_free(doc);
            return fail(err, errsz, "a plan address needs prefix 1..32 (got %lld)", prefix);
        }
        if (!same_network(addr, gw, (int)prefix)) {
            jdoc_free(doc);
            return fail(err, errsz, "gateway %s is not inside %s/%lld", gateway, address, prefix);
        }
        if (overlaps_cidr(env->lan_cidr, addr, (int)prefix)) {
            jdoc_free(doc);
            return fail(err, errsz, "address %s/%lld overlaps the LAN %s", address, prefix,
                        env->lan_cidr != NULL ? env->lan_cidr : "?");
        }
        if (overlaps_cidr(env->bearer_cidr, addr, (int)prefix)) {
            jdoc_free(doc);
            return fail(err, errsz, "address %s/%lld overlaps the bearer %s", address, prefix,
                        env->bearer_cidr);
        }
    }
    if (gateway != NULL && (metric < 1 || metric > 1000)) {
        jdoc_free(doc);
        return fail(err, errsz, "metric %lld is outside 1..1000", metric);
    }
    snprintf(p->device, sizeof(p->device), "%s", device);
    snprintf(p->address, sizeof(p->address), "%s", address != NULL ? address : "");
    p->prefix = address != NULL ? (int)prefix : 0;
    snprintf(p->gateway, sizeof(p->gateway), "%s", gateway != NULL ? gateway : "");
    p->metric = gateway != NULL ? (int)metric : 0;
    p->ttl_s = gateway != NULL ? 0 : (int)ttl;
    copy_note(p->note, sizeof(p->note), jobj_str(root, "note", ""));
    jdoc_free(doc);
    return 0;
}

int uplink_plan_render_withdraw(const struct uplink_env *env, const char *plugin,
                                const char *generated_at, char *out, size_t outsz,
                                char *err, size_t errsz)
{
    struct jbuf b;
    int rc = 0;

    if (env == NULL || env->device == NULL || out == NULL || outsz == 0) {
        return fail(err, errsz, "internal: nothing to withdraw");
    }
    out[0] = '\0';
    jb_init(&b);
    jb_obj(&b);
    jb_kv_str(&b, "schema", UPLINK_NETD_SCHEMA);
    jb_kv_str(&b, "source", "v5uplink");
    jb_kv_str(&b, "plugin", plugin != NULL ? plugin : "");
    jb_kv_str(&b, "generated_at", generated_at != NULL ? generated_at : "");
    jb_kv_str(&b, "withdrawn", "the login produced no plan");
    jb_key(&b, "interfaces");
    jb_arr(&b);
    jb_str(&b, env->device);
    jb_arr_end(&b);
    jb_key(&b, "addresses");
    jb_arr(&b);
    jb_arr_end(&b);
    jb_key(&b, "routes");
    jb_arr(&b);
    jb_arr_end(&b);
    jb_obj_end(&b);
    if (b.err) {
        rc = fail(err, errsz, "could not render the withdrawal");
    } else {
        const char *text = jb_cstr(&b);
        if (strlen(text) + 1 > outsz) {
            rc = fail(err, errsz, "rendered withdrawal is %zu bytes, over %zu", strlen(text), outsz);
        } else {
            snprintf(out, outsz, "%s", text);
        }
    }
    jb_free(&b);
    return rc;
}

int uplink_plan_render(const struct uplink_plan *p, const struct uplink_env *env,
                       const char *plugin, const char *generated_at,
                       char *out, size_t outsz, char *err, size_t errsz)
{
    struct jbuf b;
    int rc = 0;

    if (p == NULL || env == NULL || out == NULL || outsz == 0) {
        return fail(err, errsz, "internal: nothing to render");
    }
    if (p->gateway[0] == '\0') {
        return fail(err, errsz, "a session plan puts nothing in the route table");
    }
    out[0] = '\0';
    jb_init(&b);
    jb_obj(&b);
    jb_kv_str(&b, "schema", UPLINK_NETD_SCHEMA);
    jb_kv_str(&b, "source", "v5uplink");
    jb_kv_str(&b, "plugin", plugin != NULL ? plugin : "");
    jb_kv_str(&b, "generated_at", generated_at != NULL ? generated_at : "");
    jb_key(&b, "interfaces");
    jb_arr(&b);
    jb_str(&b, p->device);
    jb_arr_end(&b);
    jb_key(&b, "addresses");
    jb_arr(&b);
    if (p->prefix > 0) {
        jb_obj(&b);
        jb_kv_str(&b, "interface", p->device);
        jb_kv_str(&b, "address", p->address);
        jb_kv_int(&b, "prefix", p->prefix);
        /* The gateway has to be on-link, so this address keeps its prefix
         * route; v5netd's declared routes are the default one below. */
        jb_kv_bool(&b, "prefix_route", 1);
        jb_obj_end(&b);
    }
    jb_arr_end(&b);
    jb_key(&b, "routes");
    jb_arr(&b);
    jb_obj(&b);
    jb_kv_str(&b, "dst", "0.0.0.0/0");
    jb_kv_str(&b, "gateway", p->gateway);
    jb_kv_str(&b, "device", p->device);
    jb_kv_int(&b, "metric", p->metric);
    jb_kv_int(&b, "table", UPLINK_TABLE);
    jb_obj_end(&b);
    jb_arr_end(&b);
    jb_obj_end(&b);
    if (b.err) {
        rc = fail(err, errsz, "could not render the plan");
    } else {
        const char *text = jb_cstr(&b);
        if (strlen(text) + 1 > outsz) {
            rc = fail(err, errsz, "rendered plan is %zu bytes, over %zu", strlen(text), outsz);
        } else {
            snprintf(out, outsz, "%s", text);
        }
    }
    jb_free(&b);
    return rc;
}

int uplink_next_wake(int interval_s, int ttl_s)
{
    int next = interval_s;

    if (next < UPLINK_WAKE_MIN || next > UPLINK_WAKE_MAX) {
        next = UPLINK_WAKE_DEF;
    }
    if (ttl_s > 0) {
        next = ttl_s / 2;
        if (next < UPLINK_WAKE_MIN) {
            next = UPLINK_WAKE_MIN;
        }
        if (next > UPLINK_WAKE_MAX) {
            next = UPLINK_WAKE_MAX;
        }
    }
    return next;
}
