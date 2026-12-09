/* uplinkdoc - the link document, v5.uplink.doc.v1.
 *
 * The rules are the link design's section 3 (ADR-0054, ADR-0055): one object
 * per link and `wan` the only one the image takes; an address by dhcp, by
 * hand or none; a login by a plugin or none; every other key refused. The two address rules that
 * matter to the kernel are uplinkplan's, so they have one owner.
 * Original code, MIT.
 */
#define _GNU_SOURCE
#include "uplinkdoc.h"

#include "netjson.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DOC_PATH "links." UPLINK_LINK "."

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

const char *uplink_addr_mode_name(int mode)
{
    switch (mode) {
    case UPLINK_ADDR_NONE: return "none";
    case UPLINK_ADDR_DHCP: return "dhcp";
    case UPLINK_ADDR_STATIC: return "static";
    default: return "?";
    }
}

const char *uplink_login_mode_name(int mode)
{
    switch (mode) {
    case UPLINK_LOGIN_NONE: return "none";
    case UPLINK_LOGIN_PLUGIN: return "plugin";
    default: return "?";
    }
}

static int addr_mode_parse(const char *name)
{
    if (strcmp(name, "none") == 0) {
        return UPLINK_ADDR_NONE;
    }
    if (strcmp(name, "dhcp") == 0) {
        return UPLINK_ADDR_DHCP;
    }
    if (strcmp(name, "static") == 0) {
        return UPLINK_ADDR_STATIC;
    }
    return -1;
}

static int login_mode_parse(const char *name)
{
    if (strcmp(name, "none") == 0) {
        return UPLINK_LOGIN_NONE;
    }
    if (strcmp(name, "plugin") == 0) {
        return UPLINK_LOGIN_PLUGIN;
    }
    return -1;
}

int uplink_plugin_id_ok(const char *id)
{
    size_t n;

    if (id == NULL || id[0] < 'a' || id[0] > 'z') {
        return 0;
    }
    for (n = 1; id[n] != '\0'; n++) {
        char c = id[n];

        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return 0;
        }
    }
    return n >= 2 && n < UPLINK_PLUGIN_ID_MAX;
}

static int setting_key_ok(const char *key)
{
    size_t n;

    if (key == NULL || key[0] < 'a' || key[0] > 'z') {
        return 0;
    }
    for (n = 1; key[n] != '\0'; n++) {
        char c = key[n];

        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
            return 0;
        }
    }
    return n <= 24;
}

void uplink_doc_default(struct uplink_doc *doc)
{
    memset(doc, 0, sizeof(*doc));
    snprintf(doc->links[0].name, sizeof(doc->links[0].name), "%s", UPLINK_LINK);
    doc->links[0].enable = 1;
    doc->links[0].address.metric = UPLINK_METRIC_DEF;
    doc->links[0].login.interval_s = UPLINK_INTERVAL_DEF;
    snprintf(doc->links[0].login.settings, sizeof(doc->links[0].login.settings), "{}");
    doc->nlinks = 1;
}

const struct uplink_link *uplink_doc_get(const struct uplink_doc *doc, const char *link)
{
    if (doc == NULL || link == NULL) {
        return NULL;
    }
    for (int i = 0; i < doc->nlinks; i++) {
        if (strcmp(doc->links[i].name, link) == 0) {
            return &doc->links[i];
        }
    }
    return NULL;
}

/* ---- the address, judged ------------------------------------------------ */

/* Which rule a static address broke. The caller names the keys, because the
 * document says links.wan.address.prefix and the N-1 file says WAN_ADDR. */
enum addr_rule {
    ADDR_OK = 0,
    ADDR_RULE_ADDRESS,
    ADDR_RULE_PREFIX,
    ADDR_RULE_GATEWAY,
    ADDR_RULE_OFFSUBNET,
    ADDR_RULE_SELF,
    ADDR_RULE_LAN,
    ADDR_RULE_BEARER,
    ADDR_RULE_DNS,
    ADDR_RULE_MTU,
    ADDR_RULE_METRIC
};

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

static int ip_literal_ok(const char *text)
{
    unsigned char buf[16];

    return text != NULL && (inet_pton(AF_INET, text, buf) == 1 ||
                            inet_pton(AF_INET6, text, buf) == 1);
}

static enum addr_rule address_check(const struct uplink_address *a, const struct uplink_env *env)
{
    unsigned addr = 0, gw = 0, mask, hosts;

    if (a->metric < UPLINK_METRIC_MIN || a->metric > UPLINK_METRIC_MAX) {
        return ADDR_RULE_METRIC;
    }
    if (a->mode != UPLINK_ADDR_STATIC) {
        return ADDR_OK;
    }
    if (uplink_ipv4_host(a->address, &addr) != 0) {
        return ADDR_RULE_ADDRESS;
    }
    if (a->prefix < UPLINK_PREFIX_MIN || a->prefix > UPLINK_PREFIX_MAX) {
        return ADDR_RULE_PREFIX;
    }
    mask = prefix_mask(a->prefix);
    hosts = ~mask;
    /* The network's own address and its broadcast are not addresses of a host. */
    if ((addr & hosts) == 0 || (addr & hosts) == hosts) {
        return ADDR_RULE_ADDRESS;
    }
    if (uplink_ipv4_host(a->gateway, &gw) != 0 || (gw & hosts) == 0 || (gw & hosts) == hosts) {
        return ADDR_RULE_GATEWAY;
    }
    if ((gw & mask) != (addr & mask)) {
        return ADDR_RULE_OFFSUBNET;
    }
    if (gw == addr) {
        return ADDR_RULE_SELF;
    }
    if (env != NULL && uplink_ipv4_in_cidr(env->lan_cidr, addr, a->prefix)) {
        return ADDR_RULE_LAN;
    }
    if (env != NULL && uplink_ipv4_in_cidr(env->bearer_cidr, addr, a->prefix)) {
        return ADDR_RULE_BEARER;
    }
    if (a->ndns > UPLINK_DNS_MAX) {
        return ADDR_RULE_DNS;
    }
    for (int i = 0; i < a->ndns; i++) {
        if (!ip_literal_ok(a->dns[i])) {
            return ADDR_RULE_DNS;
        }
    }
    if (a->mtu != 0 && (a->mtu < UPLINK_MTU_MIN || a->mtu > UPLINK_MTU_MAX)) {
        return ADDR_RULE_MTU;
    }
    return ADDR_OK;
}

/* The keys as the caller's file spells them: the document says
 * links.wan.address.prefix, the N-1 file folds the prefix into WAN_ADDR. */
struct addr_keys {
    const char *address;
    const char *prefix;
    const char *gateway;
    const char *dns;
    const char *mtu;
    const char *metric;
};

static const struct addr_keys k_doc_keys = {
    DOC_PATH "address.address", DOC_PATH "address.prefix", DOC_PATH "address.gateway",
    DOC_PATH "address.dns", DOC_PATH "address.mtu", DOC_PATH "address.metric",
};

static const struct addr_keys k_env_keys = {
    "WAN_ADDR", "WAN_ADDR", "WAN_GW", "WAN_DNS", "WAN_MTU", "WAN_METRIC",
};

static int address_fail(char *err, size_t errsz, enum addr_rule r, const struct addr_keys *k)
{
    switch (r) {
    case ADDR_RULE_ADDRESS:
        return fail(err, errsz, "%s: not a usable IPv4 host address", k->address);
    case ADDR_RULE_PREFIX:
        return fail(err, errsz, "%s: the prefix is outside %d..%d", k->prefix, UPLINK_PREFIX_MIN,
                    UPLINK_PREFIX_MAX);
    case ADDR_RULE_GATEWAY:
        return fail(err, errsz, "%s: not a usable IPv4 host address", k->gateway);
    case ADDR_RULE_OFFSUBNET:
        return fail(err, errsz, "%s: not inside the address's subnet", k->gateway);
    case ADDR_RULE_SELF:
        return fail(err, errsz, "%s: the link's own address is not a gateway", k->gateway);
    case ADDR_RULE_LAN:
        return fail(err, errsz, "%s: overlaps the LAN", k->address);
    case ADDR_RULE_BEARER:
        return fail(err, errsz, "%s: overlaps the bearer's subnet", k->address);
    case ADDR_RULE_DNS:
        return fail(err, errsz, "%s: one to three IP addresses", k->dns);
    case ADDR_RULE_MTU:
        return fail(err, errsz, "%s: outside %d..%d", k->mtu, UPLINK_MTU_MIN, UPLINK_MTU_MAX);
    case ADDR_RULE_METRIC:
        return fail(err, errsz, "%s: outside %d..%d", k->metric, UPLINK_METRIC_MIN,
                    UPLINK_METRIC_MAX);
    case ADDR_OK:
        break;
    }
    return fail(err, errsz, "%s: refused", k->address);
}

/* ---- parse -------------------------------------------------------------- */

static int key_known(const char *key, const char *const *known, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (strcmp(key, known[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/* 1 when the key is there, 0 when it is not, -1 when it is there and is not
 * what the caller wants. */
static int get_str(struct jval *obj, const char *key, const char **out)
{
    struct jval *v = jobj_get(obj, key);

    if (v == NULL) {
        return 0;
    }
    return jstr(v, out) == 0 ? 1 : -1;
}

static int get_int(struct jval *obj, const char *key, long long *out)
{
    struct jval *v = jobj_get(obj, key);

    if (v == NULL) {
        return 0;
    }
    return jis_int(v) && jint(v, out) == 0 ? 1 : -1;
}

static int copy_bounded(char *dst, size_t dstsz, const char *src, size_t max)
{
    size_t n = src != NULL ? strlen(src) : 0;

    if (n > max || n + 1 > dstsz) {
        return -1;
    }
    memcpy(dst, src != NULL ? src : "", n);
    dst[n] = '\0';
    return 0;
}

static int parse_address(struct uplink_address *a, struct jval *obj, const struct uplink_env *env,
                         char *err, size_t errsz)
{
    static const char *const known[] = {"mode", "address", "prefix", "gateway", "dns", "mtu",
                                        "metric"};
    static const char *const only_static[] = {"address", "prefix", "gateway", "dns", "mtu"};
    const char *path = DOC_PATH "address.";
    const char *s;
    long long num;
    enum addr_rule rule;

    memset(a, 0, sizeof(*a));
    a->metric = UPLINK_METRIC_DEF;
    if (!jis_obj(obj)) {
        return fail(err, errsz, DOC_PATH "address: must be an object");
    }
    for (size_t i = 0; i < jobj_len(obj); i++) {
        const char *key = jobj_key(obj, i);

        if (key == NULL || !key_known(key, known, sizeof(known) / sizeof(known[0]))) {
            return fail(err, errsz, "%sunknown key \"%s\"", path, key != NULL ? key : "?");
        }
    }
    switch (get_str(obj, "mode", &s)) {
    case -1:
        return fail(err, errsz, "%smode: must be a string", path);
    case 0:
        s = "none";
        break;
    default:
        break;
    }
    a->mode = addr_mode_parse(s);
    if (a->mode < 0) {
        return fail(err, errsz, "%smode: \"%s\" is not dhcp, static or none", path, s);
    }
    if (a->mode != UPLINK_ADDR_STATIC) {
        for (size_t i = 0; i < sizeof(only_static) / sizeof(only_static[0]); i++) {
            if (jobj_get(obj, only_static[i]) != NULL) {
                return fail(err, errsz, "%s%s: belongs to a static address, and the mode is %s",
                            path, only_static[i], s);
            }
        }
        if (a->mode == UPLINK_ADDR_NONE && jobj_get(obj, "metric") != NULL) {
            return fail(err, errsz, "%smetric: a link with no address carries no route", path);
        }
    } else {
        switch (get_str(obj, "address", &s)) {
        case -1:
            return fail(err, errsz, "%saddress: must be a string", path);
        case 0:
            return fail(err, errsz, "%saddress: required when the address mode is static", path);
        default:
            break;
        }
        if (copy_bounded(a->address, sizeof(a->address), s, 15) != 0) {
            return fail(err, errsz, "%saddress: not an IPv4 address", path);
        }
        switch (get_int(obj, "prefix", &num)) {
        case -1:
            return fail(err, errsz, "%sprefix: must be an integer", path);
        case 0:
            return fail(err, errsz, "%sprefix: required when the address mode is static", path);
        default:
            break;
        }
        a->prefix = num > 0 && num <= 128 ? (int)num : -1;
        switch (get_str(obj, "gateway", &s)) {
        case -1:
            return fail(err, errsz, "%sgateway: must be a string", path);
        case 0:
            return fail(err, errsz, "%sgateway: required when the address mode is static", path);
        default:
            break;
        }
        if (copy_bounded(a->gateway, sizeof(a->gateway), s, 15) != 0) {
            return fail(err, errsz, "%sgateway: not an IPv4 address", path);
        }
        if (jobj_get(obj, "dns") != NULL) {
            struct jval *arr = jobj_get(obj, "dns");

            if (!jis_arr(arr)) {
                return fail(err, errsz, "%sdns: an array of one to three IP addresses", path);
            }
            if (jarr_len(arr) > UPLINK_DNS_MAX) {
                return fail(err, errsz, "%sdns: at most %d servers", path, UPLINK_DNS_MAX);
            }
            for (size_t i = 0; i < jarr_len(arr); i++) {
                const char *d;
                struct jval *item = jarr_at(arr, i);

                if (a->ndns >= UPLINK_DNS_MAX) {
                    return fail(err, errsz, "%sdns: at most %d servers", path, UPLINK_DNS_MAX);
                }
                if (jstr(item, &d) != 0 || copy_bounded(a->dns[a->ndns], UPLINK_DNS_LEN, d, 45) != 0) {
                    return fail(err, errsz, "%sdns: an array of one to three IP addresses", path);
                }
                a->ndns++;
            }
        }
    }
    switch (get_int(obj, "mtu", &num)) {
    case -1:
        return fail(err, errsz, "%smtu: must be an integer", path);
    case 1:
        a->mtu = num > 0 && num <= 100000 ? (int)num : -1;
        break;
    default:
        break;
    }
    switch (get_int(obj, "metric", &num)) {
    case -1:
        return fail(err, errsz, "%smetric: must be an integer", path);
    case 1:
        a->metric = num > 0 && num <= 100000 ? (int)num : -1;
        break;
    default:
        break;
    }
    rule = address_check(a, env);
    if (rule != ADDR_OK) {
        return address_fail(err, errsz, rule, &k_doc_keys);
    }
    return 0;
}

static int settings_copy(struct uplink_login *l, struct jval *obj, char *err, size_t errsz)
{
    const char *path = DOC_PATH "login.settings";
    struct jbuf b;
    int rc = 0;

    if (!jis_obj(obj)) {
        return fail(err, errsz, "%s: must be an object", path);
    }
    if (jobj_len(obj) > UPLINK_FIELDS_MAX) {
        return fail(err, errsz, "%s: at most %d fields", path, UPLINK_FIELDS_MAX);
    }
    jb_init(&b);
    jb_obj(&b);
    for (size_t i = 0; i < jobj_len(obj) && rc == 0; i++) {
        const char *key = jobj_key(obj, i);
        struct jval *v = jobj_val(obj, i);
        const char *s;
        long long num;
        int bv;

        if (!setting_key_ok(key)) {
            rc = fail(err, errsz, "%s: a field key is [a-z][a-z0-9_]{0,23}, not \"%s\"", path,
                      key != NULL ? key : "?");
            break;
        }
        jb_key(&b, key);
        if (jstr(v, &s) == 0) {
            if (strlen(s) > 256) {
                rc = fail(err, errsz, "%s.%s: at most 256 bytes", path, key);
            } else {
                for (const char *p = s; *p != '\0'; p++) {
                    if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7F) {
                        rc = fail(err, errsz, "%s.%s: no control character", path, key);
                        break;
                    }
                }
            }
            if (rc == 0) {
                jb_str(&b, s);
            }
        } else if (jis_int(v) && jint(v, &num) == 0) {
            jb_int(&b, num);
        } else if (jbool(v, &bv) == 0) {
            jb_bool(&b, bv);
        } else {
            rc = fail(err, errsz, "%s.%s: a setting is a string, an integer or a boolean", path, key);
        }
    }
    if (rc == 0) {
        jb_obj_end(&b);
        if (b.err || strlen(jb_cstr(&b)) >= UPLINK_SETTINGS_MAX) {
            rc = fail(err, errsz, "%s: larger than %d bytes", path, UPLINK_SETTINGS_MAX - 1);
        } else {
            snprintf(l->settings, sizeof(l->settings), "%s", jb_cstr(&b));
        }
    }
    jb_free(&b);
    return rc;
}

static int parse_login(struct uplink_login *l, struct jval *obj, char *err, size_t errsz)
{
    static const char *const common[] = {"mode", "interval_s"};
    static const char *const with_plugin[] = {"plugin", "settings"};
    const char *path = DOC_PATH "login.";
    const char *s;
    long long num;

    memset(l, 0, sizeof(*l));
    l->interval_s = UPLINK_INTERVAL_DEF;
    snprintf(l->settings, sizeof(l->settings), "{}");
    if (!jis_obj(obj)) {
        return fail(err, errsz, DOC_PATH "login: must be an object");
    }
    switch (get_str(obj, "mode", &s)) {
    case -1:
        return fail(err, errsz, "%smode: must be a string", path);
    case 0:
        s = "none";
        break;
    default:
        break;
    }
    l->mode = login_mode_parse(s);
    if (l->mode < 0) {
        return fail(err, errsz, "%smode: \"%s\" is not plugin or none", path, s);
    }
    for (size_t i = 0; i < jobj_len(obj); i++) {
        const char *key = jobj_key(obj, i);
        int ok = key != NULL && key_known(key, common, sizeof(common) / sizeof(common[0]));

        if (!ok && l->mode == UPLINK_LOGIN_PLUGIN) {
            ok = key != NULL && key_known(key, with_plugin, sizeof(with_plugin) / sizeof(with_plugin[0]));
        }
        if (!ok) {
            return fail(err, errsz, "%s: unknown key \"%s\" when the login mode is %s", path,
                        key != NULL ? key : "?", s);
        }
    }
    switch (get_int(obj, "interval_s", &num)) {
    case -1:
        return fail(err, errsz, "%sinterval_s: must be an integer", path);
    case 1:
        if (num < UPLINK_INTERVAL_MIN || num > UPLINK_INTERVAL_MAX) {
            return fail(err, errsz, "%sinterval_s: outside %d..%d", path, UPLINK_INTERVAL_MIN,
                        UPLINK_INTERVAL_MAX);
        }
        l->interval_s = (int)num;
        break;
    default:
        break;
    }
    if (l->mode == UPLINK_LOGIN_PLUGIN) {
        switch (get_str(obj, "plugin", &s)) {
        case -1:
            return fail(err, errsz, "%splugin: must be a string", path);
        case 0:
            return fail(err, errsz, "%splugin: required when the login mode is plugin", path);
        default:
            break;
        }
        if (!uplink_plugin_id_ok(s)) {
            return fail(err, errsz, "%splugin: \"%s\" is not a plugin id, [a-z][a-z0-9-]{1,23}",
                        path, s);
        }
        snprintf(l->plugin, sizeof(l->plugin), "%s", s);
        if (jobj_get(obj, "settings") != NULL &&
            settings_copy(l, jobj_get(obj, "settings"), err, errsz) != 0) {
            return -1;
        }
    }
    return 0;
}

static int parse_link(struct uplink_link *l, struct jval *obj, const struct uplink_env *env,
                      char *err, size_t errsz)
{
    static const char *const known[] = {"enable", "address", "login"};
    struct jval *v;

    memset(l, 0, sizeof(*l));
    snprintf(l->name, sizeof(l->name), "%s", UPLINK_LINK);
    l->enable = 1;
    l->address.metric = UPLINK_METRIC_DEF;
    l->login.interval_s = UPLINK_INTERVAL_DEF;
    snprintf(l->login.settings, sizeof(l->login.settings), "{}");
    if (!jis_obj(obj)) {
        return fail(err, errsz, DOC_PATH ": must be an object");
    }
    for (size_t i = 0; i < jobj_len(obj); i++) {
        const char *key = jobj_key(obj, i);

        if (key == NULL || !key_known(key, known, sizeof(known) / sizeof(known[0]))) {
            return fail(err, errsz, DOC_PATH ": unknown key \"%s\"", key != NULL ? key : "?");
        }
    }
    v = jobj_get(obj, "enable");
    if (v != NULL && jbool(v, &l->enable) != 0) {
        return fail(err, errsz, DOC_PATH "enable: must be a boolean");
    }
    v = jobj_get(obj, "address");
    if (v != NULL && parse_address(&l->address, v, env, err, errsz) != 0) {
        return -1;
    }
    v = jobj_get(obj, "login");
    if (v != NULL && parse_login(&l->login, v, err, errsz) != 0) {
        return -1;
    }
    return 0;
}

int uplink_doc_parse(struct uplink_doc *doc, const char *text, size_t len,
                     const struct uplink_env *env, char *err, size_t errsz)
{
    static const char *const known[] = {"schema", "links"};
    struct jdoc *jd;
    struct jval *root, *links;
    char jerr[192];
    const char *schema;

    if (doc == NULL || text == NULL) {
        return fail(err, errsz, "internal: no document to parse");
    }
    uplink_doc_default(doc);
    doc->nlinks = 0;
    if (len == 0) {
        return fail(err, errsz, "the document: empty");
    }
    if (len > UPLINK_DOC_MAX) {
        return fail(err, errsz, "the document: %zu bytes, over the %d-byte cap", len,
                    UPLINK_DOC_MAX);
    }
    jd = jparse(text, len, jerr, sizeof(jerr));
    if (jd == NULL) {
        return fail(err, errsz, "not JSON: %s", jerr);
    }
    root = jroot(jd);
    if (!jis_obj(root)) {
        jdoc_free(jd);
        return fail(err, errsz, "the document: must be an object");
    }
    for (size_t i = 0; i < jobj_len(root); i++) {
        const char *key = jobj_key(root, i);

        if (key == NULL || !key_known(key, known, sizeof(known) / sizeof(known[0]))) {
            jdoc_free(jd);
            return fail(err, errsz, "the document: unknown key \"%s\"", key != NULL ? key : "?");
        }
    }
    schema = jobj_str(root, "schema", "");
    if (strcmp(schema, UPLINK_DOC_SCHEMA) != 0) {
        jdoc_free(jd);
        return fail(err, errsz, "schema \"%s\" is not \"%s\"", schema, UPLINK_DOC_SCHEMA);
    }
    links = jobj_get(root, "links");
    if (links == NULL) {
        jdoc_free(jd);
        return fail(err, errsz, "links: required - one object per link");
    }
    if (!jis_obj(links)) {
        jdoc_free(jd);
        return fail(err, errsz, "links: must be an object");
    }
    if (jobj_len(links) == 0) {
        jdoc_free(jd);
        return fail(err, errsz, "links: empty - at least one link");
    }
    for (size_t i = 0; i < jobj_len(links); i++) {
        const char *key = jobj_key(links, i);

        if (key == NULL || strcmp(key, UPLINK_LINK) != 0) {
            jdoc_free(jd);
            return fail(err, errsz, "links.%s: no such link - the image has \"%s\" only",
                        key != NULL ? key : "?", UPLINK_LINK);
        }
    }
    if (parse_link(&doc->links[0], jobj_get(links, UPLINK_LINK), env, err, errsz) != 0) {
        jdoc_free(jd);
        doc->nlinks = 0;
        return -1;
    }
    doc->nlinks = 1;
    jdoc_free(jd);
    return 0;
}

/* ---- write -------------------------------------------------------------- */

int uplink_doc_json(const struct uplink_doc *doc, char *out, size_t outsz)
{
    struct jbuf b;
    const struct uplink_link *l;
    int rc = 0;

    if (doc == NULL || out == NULL || outsz == 0 || doc->nlinks != 1) {
        return -1;
    }
    l = &doc->links[0];
    jb_init(&b);
    jb_obj(&b);
    jb_kv_str(&b, "schema", UPLINK_DOC_SCHEMA);
    jb_key(&b, "links");
    jb_obj(&b);
    jb_key(&b, l->name);
    jb_obj(&b);
    jb_kv_bool(&b, "enable", l->enable);
    jb_key(&b, "address");
    jb_obj(&b);
    jb_kv_str(&b, "mode", uplink_addr_mode_name(l->address.mode));
    if (l->address.mode == UPLINK_ADDR_STATIC) {
        jb_kv_str(&b, "address", l->address.address);
        jb_kv_int(&b, "prefix", l->address.prefix);
        jb_kv_str(&b, "gateway", l->address.gateway);
        if (l->address.ndns > 0) {
            jb_key(&b, "dns");
            jb_arr(&b);
            for (int i = 0; i < l->address.ndns; i++) {
                jb_str(&b, l->address.dns[i]);
            }
            jb_arr_end(&b);
        }
        if (l->address.mtu != 0) {
            jb_kv_int(&b, "mtu", l->address.mtu);
        }
    }
    if (l->address.mode != UPLINK_ADDR_NONE) {
        jb_kv_int(&b, "metric", l->address.metric);
    }
    jb_obj_end(&b);
    jb_key(&b, "login");
    jb_obj(&b);
    jb_kv_str(&b, "mode", uplink_login_mode_name(l->login.mode));
    if (l->login.mode != UPLINK_LOGIN_NONE) {
        jb_kv_str(&b, "plugin", l->login.plugin);
        jb_kv_int(&b, "interval_s", l->login.interval_s);
        if (l->login.mode == UPLINK_LOGIN_PLUGIN) {
            jb_key(&b, "settings");
            jb_raw(&b, l->login.settings, strlen(l->login.settings));
        }
    }
    jb_obj_end(&b);
    jb_obj_end(&b);
    jb_obj_end(&b);
    jb_obj_end(&b);
    if (b.err || strlen(jb_cstr(&b)) + 1 > outsz) {
        rc = -1;
    } else {
        memcpy(out, jb_cstr(&b), strlen(jb_cstr(&b)) + 1);
    }
    jb_free(&b);
    return rc;
}

/* ---- render ------------------------------------------------------------- */

struct envbuf {
    char text[UPLINK_ENV_MAX];
    size_t len;
    int over;
};

static void eb_put(struct envbuf *e, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (e->over) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(e->text + e->len, sizeof(e->text) - e->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(e->text) - e->len) {
        e->over = 1;
        return;
    }
    e->len += (size_t)n;
}

/* The seven keys the document owns in wan.env; every other line is carried. */
static int wan_key_owned(const char *line)
{
    static const char *const owned[] = {"WAN_ENABLE", "WAN_MODE", "WAN_ADDR", "WAN_GW",
                                        "WAN_DNS", "WAN_MTU", "WAN_METRIC"};
    size_t n = strcspn(line, "= \t");

    for (size_t i = 0; i < sizeof(owned) / sizeof(owned[0]); i++) {
        if (strlen(owned[i]) == n && strncmp(line, owned[i], n) == 0) {
            return 1;
        }
    }
    return 0;
}

static void carry_lines(struct envbuf *e, const char *old)
{
    const char *p = old;

    while (p != NULL && *p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t n = nl != NULL ? (size_t)(nl - p) : strlen(p);
        char line[512];
        const char *start;

        if (n >= sizeof(line)) {
            n = sizeof(line) - 1;
        }
        memcpy(line, p, n);
        line[n] = '\0';
        if (n > 0 && line[n - 1] == '\r') {
            line[n - 1] = '\0';
        }
        start = line;
        while (*start == ' ' || *start == '\t') {
            start++;
        }
        if (*start != '\0' && !wan_key_owned(start) &&
            strncmp(start, "# wan.env - ", 12) != 0 &&
            strncmp(start, "# Do not edit by hand", 21) != 0) {
            eb_put(e, "%s\n", start);
        }
        p = nl != NULL ? nl + 1 : NULL;
    }
}

int uplink_doc_render(const struct uplink_doc *doc, const char *old_wan,
                      char *wan_env, size_t wansz, char *uplink_env, size_t upsz,
                      char *err, size_t errsz)
{
    struct envbuf wan, up;
    const struct uplink_link *l;
    int login_on;

    if (doc == NULL || wan_env == NULL || uplink_env == NULL || doc->nlinks != 1) {
        return fail(err, errsz, "internal: nothing to render");
    }
    l = &doc->links[0];
    memset(&wan, 0, sizeof(wan));
    memset(&up, 0, sizeof(up));
    eb_put(&wan, "# wan.env - rendered from uplink.json (%s) by v5uplink.\n", UPLINK_DOC_SCHEMA);
    eb_put(&wan, "# Do not edit by hand: a hand edit lasts until the next render.\n");
    eb_put(&wan, "WAN_ENABLE=%d\n", l->enable ? 1 : 0);
    eb_put(&wan, "WAN_MODE=%s\n", uplink_addr_mode_name(l->address.mode));
    if (l->address.mode == UPLINK_ADDR_STATIC) {
        eb_put(&wan, "WAN_ADDR=%s/%d\n", l->address.address, l->address.prefix);
        eb_put(&wan, "WAN_GW=%s\n", l->address.gateway);
        if (l->address.ndns > 0) {
            eb_put(&wan, "WAN_DNS=\"%s", l->address.dns[0]);
            for (int i = 1; i < l->address.ndns; i++) {
                eb_put(&wan, " %s", l->address.dns[i]);
            }
            eb_put(&wan, "\"\n");
        }
        if (l->address.mtu != 0) {
            eb_put(&wan, "WAN_MTU=%d\n", l->address.mtu);
        }
    }
    eb_put(&wan, "WAN_METRIC=%d\n", l->address.metric);
    carry_lines(&wan, old_wan);

    login_on = l->enable && l->login.mode != UPLINK_LOGIN_NONE;
    eb_put(&up, "# uplink.env - rendered from uplink.json (%s) by v5uplink.\n", UPLINK_DOC_SCHEMA);
    eb_put(&up, "# Do not edit by hand: a hand edit lasts until the next render.\n");
    eb_put(&up, "UPLINK_ENABLE=%d\n", login_on ? 1 : 0);
    if (login_on) {
        eb_put(&up, "UPLINK_PLUGIN=%s\n", l->login.plugin);
    }
    eb_put(&up, "UPLINK_INTERVAL=%d\n", l->login.interval_s);

    if (wan.over || up.over) {
        return fail(err, errsz, "a rendered file is larger than %d bytes", UPLINK_ENV_MAX - 1);
    }
    if (wan.len + 1 > wansz) {
        return fail(err, errsz, "wan.env is %zu bytes, over the %zu given", wan.len + 1, wansz);
    }
    if (up.len + 1 > upsz) {
        return fail(err, errsz, "uplink.env is %zu bytes, over the %zu given", up.len + 1, upsz);
    }
    memcpy(wan_env, wan.text, wan.len + 1);
    memcpy(uplink_env, up.text, up.len + 1);
    return 0;
}

/* ---- adopt -------------------------------------------------------------- */

/* One value out of a key=value file the box sources: never evaluated, one
 * layer of matching quotes taken off, CR and comments tolerated. */
static void env_get(const char *text, const char *key, char *out, size_t outsz)
{
    const char *p = text;

    out[0] = '\0';
    while (p != NULL && *p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t n = nl != NULL ? (size_t)(nl - p) : strlen(p);
        char line[512];
        char *eq, *k, *v, *end;

        if (n >= sizeof(line)) {
            n = sizeof(line) - 1;
        }
        memcpy(line, p, n);
        line[n] = '\0';
        p = nl != NULL ? nl + 1 : NULL;
        if (n > 0 && line[n - 1] == '\r') {
            line[n - 1] = '\0';
        }
        k = line;
        while (*k == ' ' || *k == '\t') {
            k++;
        }
        if (*k == '#' || *k == ';' || *k == '\0') {
            continue;
        }
        eq = strchr(k, '=');
        if (eq == NULL) {
            continue;
        }
        *eq = '\0';
        end = eq;
        while (end > k && (end[-1] == ' ' || end[-1] == '\t')) {
            *--end = '\0';
        }
        if (strcmp(k, key) != 0) {
            continue;
        }
        v = eq + 1;
        while (*v == ' ' || *v == '\t') {
            v++;
        }
        end = v + strlen(v);
        while (end > v && (end[-1] == ' ' || end[-1] == '\t')) {
            *--end = '\0';
        }
        if (strlen(v) >= 2 && (v[0] == '"' || v[0] == '\'') && v[strlen(v) - 1] == v[0]) {
            v[strlen(v) - 1] = '\0';
            v++;
        }
        snprintf(out, outsz, "%s", v);
    }
}

static int digits_value(const char *text, long *out)
{
    char *end = NULL;
    long v;

    if (text == NULL || text[0] == '\0') {
        return -1;
    }
    v = strtol(text, &end, 10);
    if (end == NULL || *end != '\0' || end == text) {
        return -1;
    }
    *out = v;
    return 0;
}

int uplink_doc_adopt(const char *wan_env, const char *uplink_conf,
                     const struct uplink_env *env, struct uplink_doc *doc,
                     char *err, size_t errsz)
{
    char enable[16] = "", mode[16] = "", addr[96] = "", gw[16] = "", dns[256] = "";
    char mtu[16] = "", metric[16] = "";
    struct uplink_link *l;
    struct uplink_address *a;
    long num;
    enum addr_rule rule;

    if (doc == NULL) {
        return fail(err, errsz, "internal: no document to adopt into");
    }
    uplink_doc_default(doc);
    l = &doc->links[0];
    a = &l->address;
    if (wan_env != NULL) {
        env_get(wan_env, "WAN_ENABLE", enable, sizeof(enable));
        env_get(wan_env, "WAN_MODE", mode, sizeof(mode));
        env_get(wan_env, "WAN_ADDR", addr, sizeof(addr));
        env_get(wan_env, "WAN_GW", gw, sizeof(gw));
        env_get(wan_env, "WAN_DNS", dns, sizeof(dns));
        env_get(wan_env, "WAN_MTU", mtu, sizeof(mtu));
        env_get(wan_env, "WAN_METRIC", metric, sizeof(metric));
        if (strcmp(enable, "0") == 0) {
            l->enable = 0;
        }
        if (mode[0] != '\0') {
            a->mode = addr_mode_parse(mode);
            if (a->mode < 0) {
                return fail(err, errsz, "WAN_MODE: \"%s\" is not static, dhcp or none", mode);
            }
        }
        if (a->mode == UPLINK_ADDR_STATIC) {
            char *slash = strchr(addr, '/');

            if (addr[0] == '\0' || slash == NULL) {
                return fail(err, errsz, "WAN_ADDR: a static address is a.b.c.d/prefix (got \"%s\")",
                            addr);
            }
            *slash = '\0';
            if (copy_bounded(a->address, sizeof(a->address), addr, 15) != 0) {
                return address_fail(err, errsz, ADDR_RULE_ADDRESS, &k_env_keys);
            }
            if (digits_value(slash + 1, &num) != 0) {
                return fail(err, errsz, "WAN_ADDR: the prefix is not a number (got \"%s\")",
                            slash + 1);
            }
            a->prefix = (int)num;
            if (gw[0] == '\0') {
                return fail(err, errsz, "WAN_GW: required when WAN_MODE is static");
            }
            if (copy_bounded(a->gateway, sizeof(a->gateway), gw, 15) != 0) {
                return address_fail(err, errsz, ADDR_RULE_GATEWAY, &k_env_keys);
            }
            /* The resolvers, whitespace separated inside the quotes. */
            {
                char *save = NULL, *d;

                for (d = strtok_r(dns, " \t", &save); d != NULL; d = strtok_r(NULL, " \t", &save)) {
                    if (a->ndns >= UPLINK_DNS_MAX) {
                        return address_fail(err, errsz, ADDR_RULE_DNS, &k_env_keys);
                    }
                    if (copy_bounded(a->dns[a->ndns], UPLINK_DNS_LEN, d, 45) != 0) {
                        return address_fail(err, errsz, ADDR_RULE_DNS, &k_env_keys);
                    }
                    a->ndns++;
                }
            }
            if (mtu[0] != '\0' && (digits_value(mtu, &num) != 0 || num <= 0 || num > 100000)) {
                return fail(err, errsz, "WAN_MTU: \"%s\" is not a number", mtu);
            }
            a->mtu = mtu[0] != '\0' ? (int)num : 0;
        }
        if (metric[0] != '\0') {
            if (digits_value(metric, &num) != 0 || num <= 0 || num > 100000) {
                return fail(err, errsz, "WAN_METRIC: \"%s\" is not a number", metric);
            }
            a->metric = (int)num;
        }
        rule = address_check(a, env);
        if (rule != ADDR_OK) {
            return address_fail(err, errsz, rule, &k_env_keys);
        }
    }
    if (uplink_conf != NULL) {
    }
    return 0;
}
