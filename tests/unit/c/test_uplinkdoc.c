/* Host test for uplinkdoc: the link document, v5.uplink.doc.v1.
 *
 * These are the rules of the link design's section 3 as code (ADR-0054,
 * ADR-0055): one document, one link this round, an address and a login per
 * link; every refusal names its rule. The same three halves the box runs are
 * judged here without a file system - parse and check, render the two files
 * the boot chain sources, and adopt the N-1 files - so a device boot tests
 * the operator's document and not V5's parser.
 */
#include "uplinkdoc.h"

#include <stdio.h>
#include <string.h>

static int checks, failures;

#define CHECK(cond, ...) do {                       \
        checks++;                                   \
        if (!(cond)) {                              \
            failures++;                             \
            printf("FAIL line %d: ", __LINE__);     \
            printf(__VA_ARGS__);                    \
            printf("\n");                           \
        }                                           \
    } while (0)

static const struct uplink_env ENV = {
    .device = "eth1",
    .bearer_device = "wwan0",
    .lan_cidr = "192.168.9.0/24",
    .bearer_cidr = "10.35.131.88/28",
};

static int parse(const char *text, struct uplink_doc *d, char *err, size_t errsz)
{
    return uplink_doc_parse(d, text, strlen(text), &ENV, err, errsz);
}

/* A refusal is only a rule when it says which one: the checker's answer is
 * its stderr, and the control plane shows that text to the operator. */
static int refuses(const char *text, const char *rule)
{
    struct uplink_doc d;
    char err[UPLINK_ERRLEN];

    err[0] = '\0';
    if (parse(text, &d, err, sizeof(err)) == 0) {
        printf("FAIL: accepted a document that breaks \"%s\": %s\n", rule, text);
        checks++;
        failures++;
        return 0;
    }
    checks++;
    if (strstr(err, rule) == NULL) {
        failures++;
        printf("FAIL line %d: refusal [%s] does not name the rule [%s]\n", __LINE__, err, rule);
        return 0;
    }
    return 1;
}

static const char SMALLEST[] = "{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{}}}";

static const char STATIC[] =
    "{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{"
    "\"address\":{\"mode\":\"static\",\"address\":\"203.0.113.28\",\"prefix\":25,"
    "\"gateway\":\"203.0.113.126\",\"dns\":[\"203.0.113.53\",\"198.51.100.53\"],"
    "\"mtu\":1400,\"metric\":250},"
    "\"login\":{\"mode\":\"plugin\",\"plugin\":\"portal-example\",\"interval_s\":600,"
    "\"settings\":{\"username\":\"alice\",\"session_ttl_s\":600}}}}}";

static const char PLUGIN[] =
    "{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{"
    "\"address\":{\"mode\":\"dhcp\"},"
    "\"login\":{\"mode\":\"plugin\",\"plugin\":\"eap-md5\",\"interval_s\":180}}}}";

static const char HOOK[] =
    "{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{"
    "\"address\":{\"mode\":\"none\"},"
    "\"login\":{\"mode\":\"hook\",\"cmd\":\"uplink-authd\",\"interval_s\":300}}}}";

static int has(const char *text, const char *needle)
{
    return strstr(text, needle) != NULL;
}

static void test_accepts(void)
{
    struct uplink_doc d;
    char err[UPLINK_ERRLEN];
    const struct uplink_link *l;

    CHECK(parse(SMALLEST, &d, err, sizeof(err)) == 0, "the smallest document: %s", err);
    CHECK(d.nlinks == 1, "the smallest document carries one link, got %d", d.nlinks);
    l = uplink_doc_get(&d, "wan");
    CHECK(l != NULL, "the link is wan");
    if (l != NULL) {
        CHECK(l->enable == 1, "enable defaults to true");
        CHECK(l->address.mode == UPLINK_ADDR_NONE, "an address defaults to none");
        CHECK(l->login.mode == UPLINK_LOGIN_NONE, "a login defaults to none");
        CHECK(strcmp(l->login.settings, "{}") == 0, "settings default to {}");
    }
    CHECK(uplink_doc_get(&d, "wifi") == NULL, "there is no wifi link this round");
    CHECK(uplink_doc_get(&d, "") == NULL, "the empty name is no link");

    CHECK(parse(STATIC, &d, err, sizeof(err)) == 0, "the static document: %s", err);
    l = uplink_doc_get(&d, "wan");
    if (l != NULL) {
        CHECK(l->address.mode == UPLINK_ADDR_STATIC, "the address mode is static");
        CHECK(strcmp(l->address.address, "203.0.113.28") == 0, "the address");
        CHECK(l->address.prefix == 25, "the prefix");
        CHECK(strcmp(l->address.gateway, "203.0.113.126") == 0, "the gateway");
        CHECK(l->address.ndns == 2, "two resolvers, got %d", l->address.ndns);
        CHECK(l->address.ndns > 0 && strcmp(l->address.dns[1], "198.51.100.53") == 0,
              "the second resolver");
        CHECK(l->address.mtu == 1400, "the mtu");
        CHECK(l->address.metric == 250, "the metric");
        CHECK(l->login.mode == UPLINK_LOGIN_PLUGIN, "the login mode is plugin");
        CHECK(strcmp(l->login.plugin, "portal-example") == 0, "the plugin id");
        CHECK(l->login.interval_s == 600, "the interval");
        CHECK(has(l->login.settings, "\"username\":\"alice\"") &&
              has(l->login.settings, "\"session_ttl_s\":600"), "the settings, as JSON");
    }

    CHECK(parse(PLUGIN, &d, err, sizeof(err)) == 0, "the plugin document: %s", err);
    l = uplink_doc_get(&d, "wan");
    if (l != NULL) {
        CHECK(l->address.mode == UPLINK_ADDR_DHCP, "the address mode is dhcp");
        CHECK(l->address.metric == UPLINK_METRIC_DEF, "the metric defaults to 100");
        CHECK(l->login.interval_s == 180, "the interval");
    }

    CHECK(parse(HOOK, &d, err, sizeof(err)) != 0, "the retired hook mode is refused");
    CHECK(has(err, "login.mode"), "the refusal names the mode: %s", err);
}

static void test_refuses(void)
{
    /* One entry per rule of the link design's section 3: the document, and
     * the rule its refusal must name. */
    static const struct {
        const char *text;
        const char *rule;
    } bad[] = {
        {"{\"links\":{\"wan\":{}}}", "schema"},
        {"{\"schema\":\"v5.uplink.doc.v0\",\"links\":{\"wan\":{}}}", "schema"},
        {"[]", "object"},
        {"not json", "JSON"},
        {"{\"schema\":\"v5.uplink.doc.v1\"}", "links"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{}}", "empty"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{}},\"x\":1}", "unknown key"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":[]}", "links"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wifi\":{}}}", "no such link"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":1}}", "object"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"x\":1}}}", "unknown key"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"enable\":1}}}", "boolean"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":0}}}", "object"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"pppoe\"}}}}",
         "address.mode"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\"}}}}",
         "address"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\"}}}}", "prefix"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25}}}}", "gateway"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"198.51.100.1\"}}}}", "gateway"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":7,\"gateway\":\"203.0.113.1\"}}}}", "prefix"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":31,\"gateway\":\"203.0.113.29\"}}}}", "prefix"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"203.0.113.28\"}}}}", "gateway"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.0\",\"prefix\":25,\"gateway\":\"203.0.113.1\"}}}}", "address"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"192.168.9.77\",\"prefix\":24,\"gateway\":\"192.168.9.1\"}}}}", "LAN"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"10.35.131.90\",\"prefix\":28,\"gateway\":\"10.35.131.89\"}}}}", "bearer"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"203.0.113.1\","
         "\"dns\":\"203.0.113.53\"}}}}", "dns"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"203.0.113.1\","
         "\"dns\":[\"1.1.1.1\",\"1.0.0.1\",\"8.8.8.8\",\"9.9.9.9\"]}}}}", "dns"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"203.0.113.1\","
         "\"dns\":[\"1.1.1.1\",\"1.0.0.1\",\"8.8.8.8\",\"9.9.9.9\",\"208.67.222.222\",\"208.67.220.220\"]}}}}", "dns"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"203.0.113.1\","
         "\"dns\":[\"resolver.example\"]}}}}", "dns"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"203.0.113.1\","
         "\"mtu\":9001}}}}", "mtu"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"203.0.113.1\","
         "\"metric\":0}}}}", "metric"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"static\","
         "\"address\":\"203.0.113.28\",\"prefix\":25,\"gateway\":\"203.0.113.1\","
         "\"x\":1}}}}", "unknown key"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"none\","
         "\"mtu\":1400}}}}", "mtu"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"dhcp\","
         "\"gateway\":\"203.0.113.1\"}}}}", "gateway"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"none\","
         "\"metric\":100}}}}", "metric"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":[]}}}", "login"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"radius\"}}}}",
         "login.mode"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"none\","
         "\"plugin\":\"x\"}}}}", "unknown key"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\"}}}}",
         "plugin"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"Portal\"}}}}", "plugin"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"a\"}}}}", "plugin"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"a-very-long-plugin-id-indeed\"}}}}", "plugin"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"ab\",\"interval_s\":29}}}}", "interval_s"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"ab\",\"interval_s\":3601}}}}", "interval_s"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"ab\",\"interval_s\":1.5}}}}", "interval_s"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"ab\",\"settings\":[]}}}}", "settings"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"ab\",\"settings\":{\"User\":\"x\"}}}}}", "settings"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"ab\",\"settings\":{\"n\":1.5}}}}}", "settings"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"plugin\","
         "\"plugin\":\"ab\",\"settings\":{\"n\":[1]}}}}}", "settings"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"hook\"}}}}",
         "login.mode"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"hook\","
         "\"cmd\":\"../../etc/passwd\"}}}}", "login.mode"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"hook\",\"cmd\":\"a b\"}}}}",
         "login.mode"},
        {"{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"login\":{\"mode\":\"hook\","
         "\"cmd\":\"x\",\"plugin\":\"y\"}}}}", "login.mode"},
    };
    int seen[sizeof(bad) / sizeof(bad[0])];

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        seen[i] = refuses(bad[i].text, bad[i].rule);
    }
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(seen[i] == 1, "case %zu was not refused with its rule", i);
    }
}

static void test_render(void)
{
    struct uplink_doc d;
    char err[UPLINK_ERRLEN];
    char wan[UPLINK_ENV_MAX];
    char up[UPLINK_ENV_MAX];
    const char *old;

    CHECK(parse(STATIC, &d, err, sizeof(err)) == 0, "parse static: %s", err);
    old = "# the operator's notes\n"
          "WAN_ADDR=198.51.100.9/24\n"
          "WAN_PREFER=wire\n";
    CHECK(uplink_doc_render(&d, old, wan, sizeof(wan), up, sizeof(up), err, sizeof(err)) == 0,
          "render static: %s", err);
    CHECK(has(wan, "\nWAN_ENABLE=1\n"), "wan.env enables the port");
    CHECK(has(wan, "\nWAN_MODE=static\n"), "wan.env names static");
    CHECK(has(wan, "\nWAN_ADDR=203.0.113.28/25\n"), "wan.env carries the address and prefix");
    CHECK(has(wan, "\nWAN_GW=203.0.113.126\n"), "wan.env carries the gateway");
    CHECK(has(wan, "\nWAN_DNS=\"203.0.113.53 198.51.100.53\"\n"), "wan.env carries the resolvers");
    CHECK(has(wan, "\nWAN_MTU=1400\n"), "wan.env carries the mtu");
    CHECK(has(wan, "\nWAN_METRIC=250\n"), "wan.env carries the metric");
    CHECK(has(wan, "# the operator's notes\n"), "a comment of the old file survives");
    CHECK(has(wan, "\nWAN_PREFER=wire\n"), "a key the document does not own survives");
    CHECK(!has(wan, "198.51.100.9"), "an owned key's old value does not survive");
    CHECK(has(up, "\nUPLINK_ENABLE=1\n"), "uplink.env enables the login");
    CHECK(has(up, "\nUPLINK_PLUGIN=portal-example\n"), "uplink.env names the plugin");
    CHECK(has(up, "\nUPLINK_INTERVAL=600\n"), "uplink.env carries the interval");

    /* dhcp: no static fact of the old file is left for the boot script to read. */
    CHECK(parse(PLUGIN, &d, err, sizeof(err)) == 0, "parse plugin: %s", err);
    CHECK(uplink_doc_render(&d, old, wan, sizeof(wan), up, sizeof(up), err, sizeof(err)) == 0,
          "render dhcp: %s", err);
    CHECK(has(wan, "\nWAN_MODE=dhcp\n"), "wan.env names dhcp");
    CHECK(has(wan, "\nWAN_METRIC=100\n"), "the default metric is written");
    CHECK(!has(wan, "WAN_ADDR=") && !has(wan, "WAN_GW=") && !has(wan, "WAN_DNS=") &&
          !has(wan, "WAN_MTU="), "dhcp carries no static fact");
    CHECK(has(wan, "\nWAN_PREFER=wire\n"), "the foreign key survives in dhcp too");
    CHECK(has(up, "\nUPLINK_PLUGIN=eap-md5\n"), "uplink.env names the plugin");
    CHECK(has(up, "\nUPLINK_INTERVAL=180\n"), "uplink.env carries the interval");

    /* none and no login, with no old file at all. */
    CHECK(parse(SMALLEST, &d, err, sizeof(err)) == 0, "parse smallest: %s", err);
    CHECK(uplink_doc_render(&d, NULL, wan, sizeof(wan), up, sizeof(up), err, sizeof(err)) == 0,
          "render none: %s", err);
    CHECK(has(wan, "\nWAN_MODE=none\n"), "wan.env names none");
    CHECK(has(up, "\nUPLINK_ENABLE=0\n"), "uplink.env disables the login");
    CHECK(!has(up, "UPLINK_PLUGIN="), "no plugin is named when the login is none");
    CHECK(has(up, "\nUPLINK_INTERVAL=300\n"), "the default interval is written");

    /* a link switched off: the port stays up and unaddressed, and no login runs. */
    {
        struct uplink_doc off;

        CHECK(parse(STATIC, &off, err, sizeof(err)) == 0, "parse static again: %s", err);
        off.links[0].enable = 0;
        CHECK(uplink_doc_render(&off, NULL, wan, sizeof(wan), up, sizeof(up), err, sizeof(err)) == 0,
              "render off: %s", err);
        CHECK(has(wan, "\nWAN_ENABLE=0\n"), "wan.env disables the port");
        CHECK(has(up, "\nUPLINK_ENABLE=0\n"), "uplink.env disables the login");
    }

    /* a buffer too small is refused, never truncated. */
    CHECK(uplink_doc_render(&d, NULL, wan, 16, up, sizeof(up), err, sizeof(err)) != 0,
          "a 16-byte wan.env buffer is refused");
}

static void test_adopt(void)
{
    struct uplink_doc d;
    char err[UPLINK_ERRLEN];
    const char *wan =
        "# wan.env - written by hand\n"
        "WAN_ENABLE=1\n"
        "WAN_MODE=static\n"
        "WAN_ADDR=\"203.0.113.28/25\"\n"
        "WAN_GW=203.0.113.126\r\n"
        "WAN_DNS=\"203.0.113.53 198.51.100.53\"\n"
        "WAN_MTU=1400\n"
        "WAN_METRIC=250\n"
        "WAN_PREFER=wire\n";
    const char *conf =
        "# uplink.conf\n"
        "AUTHD_CMD=uplink-authd\n"
        "UPLINK_INTERVAL=600\n"
        "AUTH_USER=somebody\n"
        "AUTH_PASS=not-read\n";
    const struct uplink_link *l;

    CHECK(uplink_doc_adopt(wan, conf, &ENV, &d, err, sizeof(err)) == 0, "adopt both files: %s", err);
    l = uplink_doc_get(&d, "wan");
    CHECK(l != NULL, "the adopted link is wan");
    if (l != NULL) {
        CHECK(l->enable == 1, "enable adopted");
        CHECK(l->address.mode == UPLINK_ADDR_STATIC, "the mode came from wan.env");
        CHECK(strcmp(l->address.address, "203.0.113.28") == 0, "the address came from wan.env");
        CHECK(l->address.prefix == 25, "the prefix came from wan.env");
        CHECK(strcmp(l->address.gateway, "203.0.113.126") == 0,
              "the gateway came from wan.env, CR and all");
        CHECK(l->address.ndns == 2, "the resolvers came from wan.env");
        CHECK(l->address.mtu == 1400, "the mtu came from wan.env");
        CHECK(l->address.metric == 250, "the metric came from wan.env");
        CHECK(l->login.mode == UPLINK_LOGIN_NONE, "AUTHD_CMD is not adopted");
        CHECK(l->login.plugin[0] == '\0', "no program name crossed");
        CHECK(l->login.interval_s == UPLINK_INTERVAL_DEF, "the old cadence is not read");
    }

    /* what the document writes is what the checker reads back: the adopted
     * baseline is a document like any other. */
    {
        char json[UPLINK_DOC_MAX];
        struct uplink_doc back;

        CHECK(uplink_doc_json(&d, json, sizeof(json)) == 0, "render the adopted document");
        CHECK(!has(json, "not-read") && !has(json, "somebody"),
              "the hook's own keys never cross into the document");
        CHECK(parse(json, &back, err, sizeof(err)) == 0, "the adopted document parses: %s", err);
        CHECK(back.links[0].address.mode == UPLINK_ADDR_STATIC &&
              strcmp(back.links[0].address.address, "203.0.113.28") == 0 &&
              back.links[0].address.prefix == 25 &&
              strcmp(back.links[0].address.gateway, "203.0.113.126") == 0 &&
              back.links[0].address.ndns == 2 && back.links[0].address.mtu == 1400 &&
              back.links[0].address.metric == 250 &&
              back.links[0].login.mode == UPLINK_LOGIN_NONE, "the baseline round-trips without a login");
    }

    /* no uplink.conf: the address is adopted and there is no login. */
    CHECK(uplink_doc_adopt(wan, NULL, &ENV, &d, err, sizeof(err)) == 0, "adopt wan.env alone: %s", err);
    l = uplink_doc_get(&d, "wan");
    CHECK(l != NULL && l->login.mode == UPLINK_LOGIN_NONE, "no uplink.conf, no login");
    CHECK(l != NULL && l->address.mode == UPLINK_ADDR_STATIC, "the address is still adopted");

    /* a login switched off in the old file is a link with no login. */
    CHECK(uplink_doc_adopt(wan, "AUTHD_CMD=uplink-authd\nUPLINK_ENABLE=0\n", &ENV, &d, err,
                           sizeof(err)) == 0, "adopt a disabled login: %s", err);
    l = uplink_doc_get(&d, "wan");
    CHECK(l != NULL && l->login.mode == UPLINK_LOGIN_NONE, "UPLINK_ENABLE=0 is login none");
    CHECK(l != NULL && l->enable == 1, "UPLINK_ENABLE=0 leaves the link enabled");

    /* no wan.env at all: the image's own state, port up and unaddressed. */
    CHECK(uplink_doc_adopt(NULL, "AUTHD_CMD=x\n", &ENV, &d, err, sizeof(err)) == 0,
          "adopt with no wan.env: %s", err);
    l = uplink_doc_get(&d, "wan");
    CHECK(l != NULL && l->address.mode == UPLINK_ADDR_NONE, "no wan.env, no address mode");
    CHECK(l != NULL && l->login.mode == UPLINK_LOGIN_NONE, "no old program crosses");

    /* dhcp and none cross as themselves. */
    CHECK(uplink_doc_adopt("WAN_MODE=dhcp\n", NULL, &ENV, &d, err, sizeof(err)) == 0,
          "adopt dhcp: %s", err);
    l = uplink_doc_get(&d, "wan");
    CHECK(l != NULL && l->address.mode == UPLINK_ADDR_DHCP, "dhcp crossed");
    CHECK(uplink_doc_adopt("WAN_ENABLE=0\nWAN_MODE=none\n", NULL, &ENV, &d, err, sizeof(err)) == 0,
          "adopt none: %s", err);
    l = uplink_doc_get(&d, "wan");
    CHECK(l != NULL && l->address.mode == UPLINK_ADDR_NONE && l->enable == 0,
          "none crossed, and the port was left disabled");

    /* the old cadence is not a package's cadence. */
    CHECK(uplink_doc_adopt(NULL, "AUTHD_CMD=x\nUPLINK_INTERVAL=15\n", &ENV, &d, err, sizeof(err)) == 0,
          "adopt an old interval: %s", err);
    l = uplink_doc_get(&d, "wan");
    CHECK(l != NULL && l->login.interval_s == UPLINK_INTERVAL_DEF,
          "the old interval is not adopted");

    /* what the document cannot say is refused with the key's name, and then
     * nothing is adopted: the old files stay and the boot chain reads them. */
    CHECK(uplink_doc_adopt("WAN_MODE=static\nWAN_ADDR=203.0.113.28\n", NULL, &ENV, &d, err,
                           sizeof(err)) != 0, "an address with no prefix is not adopted");
    CHECK(has(err, "WAN_ADDR"), "the refusal names the key: %s", err);
    CHECK(uplink_doc_adopt("WAN_MODE=static\nWAN_ADDR=203.0.113.28/32\nWAN_GW=203.0.113.1\n", NULL,
                           &ENV, &d, err, sizeof(err)) != 0, "a /32 is not adopted");
    CHECK(uplink_doc_adopt("WAN_MODE=static\nWAN_ADDR=192.168.9.5/24\nWAN_GW=192.168.9.1\n", NULL, &ENV, &d,
                           err, sizeof(err)) != 0, "an address inside the LAN is not adopted");
    CHECK(uplink_doc_adopt("WAN_MODE=static\nWAN_ADDR=203.0.113.28/24\nWAN_GW=198.51.100.1\n", NULL,
                           &ENV, &d, err, sizeof(err)) != 0, "a gateway off the subnet is not adopted");
}

int main(void)
{
    test_accepts();
    test_refuses();
    test_render();
    test_adopt();
    printf("test_uplinkdoc: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
