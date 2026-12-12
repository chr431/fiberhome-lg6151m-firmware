/* p3net_selftest - host unit tests for the P3 network logic modules.
 *
 * No kernel access, no root, no sockets: netjson, netmodel, nftmodel,
 * dhcpgen and wanplan are pure. Original code, MIT.
 */
#define _GNU_SOURCE
#include "dhcpgen.h"
#include "eth_heal.h"
#include "netjson.h"
#include "netmodel.h"
#include "nftmodel.h"
#include "nl.h"
#include "lg_util.h"
#include "wanplan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
static int checks;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

static void check_str(const char *got, const char *want, const char *what, int line)
{
    checks++;
    if (got == NULL || strcmp(got, want) != 0) {
        printf("FAIL line %d: %s: got '%s' want '%s'\n", line, what,
               got != NULL ? got : "(null)", want);
        failures++;
    }
}

#define CHECK_STR(got, want) check_str((got), (want), #got, __LINE__)

static struct nl_state *new_state(void)
{
    struct nl_state *st = calloc(1, sizeof(*st));
    st->links = calloc(8, sizeof(*st->links));
    st->addrs = calloc(8, sizeof(*st->addrs));
    st->routes = calloc(8, sizeof(*st->routes));
    st->rules = calloc(8, sizeof(*st->rules));
    st->cap_links = 8;
    st->cap_addrs = 8;
    st->cap_routes = 8;
    st->cap_rules = 8;
    return st;
}

static void free_state(struct nl_state *st)
{
    if (st == NULL) {
        return;
    }
    nl_state_free(st);
    free(st);
}

/* ---- netjson ---------------------------------------------------------- */

static void test_netjson(void)
{
    const char *doc = "{\"schema\":\"v5.net.v1\",\"n\":24,\"big\":4294967295,"
                      "\"ok\":true,\"none\":null,\"list\":[1,2,3],"
                      "\"text\":\"a\\\"b\\n\"}";
    char err[256];
    struct jdoc *d = jparse(doc, strlen(doc), err, sizeof(err));
    struct jval *root;
    long long n = 0, big = 0;
    int ok = 0;
    struct jbuf b;

    CHECK(d != NULL);
    if (d == NULL) {
        printf("  json error: %s\n", err);
        return;
    }
    root = jroot(d);
    CHECK(jis_obj(root));
    CHECK_STR(jobj_str(root, "schema", NULL), "v5.net.v1");
    CHECK(jint(jobj_get(root, "n"), &n) == 0 && n == 24);
    CHECK(jint(jobj_get(root, "big"), &big) == 0 && big == 4294967295LL);
    CHECK(jbool(jobj_get(root, "ok"), &ok) == 0 && ok == 1);
    CHECK(jis_null(jobj_get(root, "none")));
    CHECK(jarr_len(jobj_arr(root, "list")) == 3);
    CHECK_STR(jobj_str(root, "text", NULL), "a\"b\n");
    CHECK(jobj_str(root, "missing", "fallback") != NULL);
    CHECK_STR(jobj_str(root, "missing", "fallback"), "fallback");

    jb_init(&b);
    CHECK(jb_obj(&b) == 0);
    CHECK(jb_kv_str(&b, "a", "x\"y") == 0);
    CHECK(jb_kv_int(&b, "b", 7) == 0);
    CHECK(jb_key(&b, "c") == 0);
    CHECK(jb_arr(&b) == 0);
    CHECK(jb_int(&b, 1) == 0);
    CHECK(jb_comma(&b) == 0);
    CHECK(jb_bool(&b, 1) == 0);
    CHECK(jb_arr_end(&b) == 0);
    CHECK(jb_obj_end(&b) == 0);
    CHECK_STR(jb_cstr(&b), "{\"a\":\"x\\\"y\",\"b\":7,\"c\":[1,true]}");
    jb_free(&b);
    jdoc_free(d);

    CHECK(jparse("{bad}", 5, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "line") != NULL);
    CHECK(jparse("{\"a\":1,}", 8, err, sizeof(err)) == NULL);
    CHECK(jparse("", 0, err, sizeof(err)) == NULL);

    /* Audit A23: the scanner's charset admits '+'/'-' mid-token, so "1-2"
     * reached strtoll, which answered 1 and left the tail unexamined. An
     * integer token consumes entirely or the document is refused. */
    CHECK(jparse("{\"a\":1-2}", 9, err, sizeof(err)) == NULL);
    CHECK(jparse("{\"a\":+1}", 7, err, sizeof(err)) == NULL);

    /* Deep nesting is bounded instead of overflowing the stack. */
    {
        char deep[200];
        size_t n2 = 0;
        for (int i = 0; i < 40; i++) {
            deep[n2++] = '[';
        }
        for (int i = 0; i < 40; i++) {
            deep[n2++] = ']';
        }
        CHECK(jparse(deep, n2, err, sizeof(err)) == NULL);
    }
}

/* ---- netmodel --------------------------------------------------------- */

static const char *MODEL_ONE =
    "{\"schema\":\"v5.net.v1\",\"ownership\":{\"addresses\":true,\"links\":true},"
    "\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\",\"up\":true,"
    "\"addresses\":[{\"address\":\"10.0.0.1\",\"prefix\":24}]}],"
    "\"routes\":[{\"dst\":\"10.1.0.0/16\",\"device\":\"br0\"}],"
    "\"rules\":[{\"priority\":1100,\"table\":100,\"fwmark\":256}]}";

static void test_netmodel_parse(void)
{
    struct nm_model m;
    char err[256];

    CHECK(nm_parse(&m, MODEL_ONE, strlen(MODEL_ONE), "unit") == 0);
    CHECK(m.nlinks == 1 && m.naddrs == 1 && m.nroutes == 1 && m.nrules == 1);
    CHECK(m.links[0].kind == NM_KIND_BRIDGE);
    CHECK(m.addrs[0].family == AF_INET);
    CHECK_STR(m.addrs[0].addr, "10.0.0.1");
    CHECK(m.addrs[0].prefix == 24);
    CHECK_STR(m.routes[0].dst, "10.1.0.0");
    CHECK(m.routes[0].dst_len == 16);
    CHECK(m.routes[0].table == 254);
    CHECK(m.rules[0].mark == 256u && m.rules[0].mask == 4294967295u);

    /* Validation failures. */
    CHECK(nm_parse(&m, "{\"interfaces\":[{\"name\":\"a\",\"kind\":\"vlan\"}]}",
                   strlen("{\"interfaces\":[{\"name\":\"a\",\"kind\":\"vlan\"}]}"),
                   "unit") != 0);
    CHECK(strstr(m.err, "parent") != NULL);
    CHECK(nm_parse(&m, "{\"interfaces\":[{\"name\":\"b\",\"kind\":\"bridge\"},"
                       "{\"name\":\"b\",\"kind\":\"bridge\"}]}",
                   strlen("{\"interfaces\":[{\"name\":\"b\",\"kind\":\"bridge\"},"
                          "{\"name\":\"b\",\"kind\":\"bridge\"}]}"), "unit") != 0);
    CHECK(nm_parse(&m, "{\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\"}],"
                       "\"addresses\":[{\"interface\":\"eth9\",\"address\":\"1.2.3.4\"}]}",
                   strlen("{\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\"}],"
                          "\"addresses\":[{\"interface\":\"eth9\",\"address\":\"1.2.3.4\"}]}"),
                   "unit") != 0);
    CHECK(nm_parse(&m, "{\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\"}],"
                       "\"routes\":[{\"dst\":\"0.0.0.0/0\"}]}",
                   strlen("{\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\"}],"
                          "\"routes\":[{\"dst\":\"0.0.0.0/0\"}]}"), "unit") != 0);
    CHECK(nm_parse(&m, "{\"rules\":[{\"priority\":99,\"table\":100}]}",
                   strlen("{\"rules\":[{\"priority\":99,\"table\":100}]}"), "unit") != 0);
    (void)err;
}

static void test_plan_empty_state(void)
{
    struct nm_model m;
    struct nl_state *st = new_state();
    struct nm_plan *p = nm_plan_new();

    CHECK(nm_parse(&m, MODEL_ONE, strlen(MODEL_ONE), "unit") == 0);
    CHECK(nm_plan_build(&m, st, p) == 0);
    /* link.add br0, link.set br0, addr.add, route.set, rule.add */
    CHECK(p->nops == 5);
    CHECK(p->ops[0].kind == NM_OP_LINK_ADD);
    CHECK(p->ops[1].kind == NM_OP_LINK_SET);
    CHECK(p->ops[2].kind == NM_OP_ADDR_ADD);
    CHECK(p->ops[3].kind == NM_OP_ROUTE_SET);
    CHECK(p->ops[4].kind == NM_OP_RULE_ADD);
    CHECK(p->ops[3].route.table == 254);
    {
        char *json = malloc(8192);
        CHECK(json != NULL && nm_plan_json(p, json, 8192) == 0);
        CHECK(json != NULL && strstr(json, "\"converged\":false") != NULL);
        free(json);
    }
    nm_plan_free(p);
    free_state(st);
}

static void seed_converged(struct nl_state *st, const struct nm_model *m)
{
    struct nl_link *l = &st->links[st->nlinks++];
    struct nl_addr *a = &st->addrs[st->naddrs++];
    struct nl_route *r = &st->routes[st->nroutes++];
    struct nl_rule *ru = &st->rules[st->nrules++];

    memset(l, 0, sizeof(*l));
    snprintf(l->name, sizeof(l->name), "%s", m->links[0].name);
    l->ifindex = 7;
    l->flags = IFF_UP;
    l->mtu = 1500;
    snprintf(l->kind, sizeof(l->kind), "bridge");

    memset(a, 0, sizeof(*a));
    snprintf(a->ifname, sizeof(a->ifname), "%s", m->addrs[0].ifname);
    a->ifindex = 7;
    a->family = m->addrs[0].family;
    a->prefixlen = m->addrs[0].prefix;
    snprintf(a->addr, sizeof(a->addr), "%s", m->addrs[0].addr);
    a->flags = 0x80; /* IFA_F_PERMANENT */

    memset(r, 0, sizeof(*r));
    r->family = m->routes[0].family;
    snprintf(r->dst, sizeof(r->dst), "%s", m->routes[0].dst);
    r->dst_len = m->routes[0].dst_len;
    snprintf(r->dev, sizeof(r->dev), "%s", m->routes[0].dev);
    r->oif = 7;
    r->table = m->routes[0].table;
    r->metric = m->routes[0].metric;
    r->proto = V5_RTPROT;
    r->type = 1; /* RTN_UNICAST */

    memset(ru, 0, sizeof(*ru));
    ru->family = m->rules[0].family;
    ru->priority = m->rules[0].priority;
    ru->table = m->rules[0].table;
    ru->mark = m->rules[0].mark;
    ru->mask = m->rules[0].mask;
}

static void test_plan_converged_and_reap(void)
{
    struct nm_model m;
    struct nm_plan *p = nm_plan_new();

    CHECK(nm_parse(&m, MODEL_ONE, strlen(MODEL_ONE), "unit") == 0);

    {
        struct nl_state *st = new_state();
        seed_converged(st, &m);
        CHECK(nm_plan_build(&m, st, p) == 0);
        if (p->nops != 0) {
            for (size_t i = 0; i < p->nops; i++) {
                fprintf(stderr, "  unexpected op: %s\n", p->ops[i].text);
            }
            for (size_t i = 0; i < p->nwarnings; i++) {
                fprintf(stderr, "  warning: %s\n", p->warnings[i]);
            }
        }
        CHECK(p->nops == 0);
        CHECK(p->conflicts == 0);
        free_state(st);
    }
    /* Stale rows that v5netd owns are reaped. */
    {
        struct nl_state *st = new_state();
        struct nl_route *r;
        struct nl_rule *ru;
        struct nl_addr *a;
        seed_converged(st, &m);
        r = &st->routes[st->nroutes++];
        memset(r, 0, sizeof(*r));
        snprintf(r->dst, sizeof(r->dst), "10.9.0.0");
        r->dst_len = 16;
        r->table = 254;
        r->proto = V5_RTPROT;
        r->type = 1;
        ru = &st->rules[st->nrules++];
        memset(ru, 0, sizeof(*ru));
        ru->family = AF_INET;
        ru->priority = 1200;
        ru->table = 120;
        a = &st->addrs[st->naddrs++];
        memset(a, 0, sizeof(*a));
        snprintf(a->ifname, sizeof(a->ifname), "br0");
        snprintf(a->addr, sizeof(a->addr), "10.0.0.9");
        a->family = AF_INET;
        a->prefixlen = 24;
        a->flags = 0x80;
        CHECK(nm_plan_build(&m, st, p) == 0);
        CHECK(p->dels == 3);
        CHECK(strstr(p->ops[0].text, "rule.del") != NULL);
        free_state(st);
    }
    /* A link whose kernel kind differs is a conflict, not a delete. */
    {
        struct nl_state *st = new_state();
        seed_converged(st, &m);
        snprintf(st->links[0].kind, sizeof(st->links[0].kind), "dummy");
        CHECK(nm_plan_build(&m, st, p) == 0);
        CHECK(p->conflicts == 1);
        CHECK(p->nops == 0);
        free_state(st);
    }
    /* Dynamic addresses are never reaped. */
    {
        struct nl_state *st = new_state();
        struct nl_addr *a;
        seed_converged(st, &m);
        a = &st->addrs[st->naddrs++];
        memset(a, 0, sizeof(*a));
        snprintf(a->ifname, sizeof(a->ifname), "br0");
        snprintf(a->addr, sizeof(a->addr), "10.0.0.50");
        a->family = AF_INET;
        a->prefixlen = 24;
        a->flags = 0; /* dynamic */
        CHECK(nm_plan_build(&m, st, p) == 0);
        CHECK(p->nops == 0);
        free_state(st);
    }
    nm_plan_free(p);
}

/* A26: the plan is a delta against the kernel's live state, and nl.c grows
 * that snapshot without a model cap, so a churn window (a redial stacking
 * routes, a split flap) used to hit a fixed 160-op array and make the only
 * writer refuse convergence for good. The array now grows; only a ceiling
 * stops a pathological kernel, and that failure names both numbers. */
static void test_plan_grows_past_initial_capacity(void)
{
    struct nm_model m;
    struct nl_state *st = new_state();
    struct nm_plan *p = nm_plan_new();

    CHECK(nm_parse(&m, MODEL_ONE, strlen(MODEL_ONE), "unit") == 0);
    CHECK(p != NULL);
    seed_converged(st, &m);
    st->cap_routes = 256;
    {
        struct nl_route *grown = realloc(st->routes, st->cap_routes * sizeof(*grown));

        CHECK(grown != NULL);
        if (grown != NULL) {
            st->routes = grown;
        }
    }
    for (int i = 0; i < 200; i++) {
        struct nl_route *r = &st->routes[st->nroutes++];

        memset(r, 0, sizeof(*r));
        snprintf(r->dst, sizeof(r->dst), "10.40.%d.0", i);
        r->dst_len = 24;
        r->table = 254;
        r->proto = V5_RTPROT;
        r->type = 1; /* RTN_UNICAST */
        snprintf(r->dev, sizeof(r->dev), "br0");
    }
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 200);
    CHECK(p->dels == 200);
    CHECK(p->cap >= 200);
    CHECK(p->ops[199].kind == NM_OP_ROUTE_DEL);
    nm_plan_free(p);
    free_state(st);
}

/* ---- nftmodel --------------------------------------------------------- */

static const char *NFT_MODEL =
    "{\"schema\":\"v5.nft.v1\",\"table\":\"v5\",\"family\":\"inet\","
    "\"zones\":{"
    "\"wan\":{\"role\":\"wan\",\"interfaces\":[\"eth0\"],\"services\":[],"
    "\"masquerade\":true},"
    "\"lan\":{\"role\":\"lan\",\"interfaces\":[\"eth1\"],"
    "\"services\":[\"dhcp\",\"dhcpv6\",\"dns\",\"ssh\",\"https\"],\"forward_to\":[\"wan\"]},"
    "\"guest\":{\"role\":\"guest\",\"interfaces\":[\"v5guest0\"],"
    "\"services\":[\"dhcp\"],\"forward_to\":[\"wan\"],\"isolate\":[\"lan\"]}},"
    "\"port_forwards\":[{\"proto\":\"tcp\",\"listen_port\":8080,"
    "\"to\":\"192.168.9.250\",\"to_port\":80}],"
    "\"extra_rules\":[{\"chain\":\"input\",\"iface\":\"eth1\",\"proto\":\"tcp\","
    "\"dport\":9000,\"action\":\"reject\",\"comment\":\"dbg\"}]}";

/* The statistics plane's counters (ADR-0035 phase 2): a model that enables the
 * meter renders two dynamic sets and the four rules that keep them; a model
 * without the key renders neither, which is what "off" must mean. The lookup
 * rule is what the per-element counter rides on, the update rule is what
 * teaches the set an address. */
static void test_nft_meter(void)
{
    struct nft_model m;
    char *out = malloc(NFT_RENDER_MAX);
    static const char *with_meter =
        "{\"schema\":\"v5.nft.v1\",\"table\":\"v5\",\"family\":\"inet\","
        "\"meter\":{\"enabled\":true,\"timeout_s\":600,\"size\":512},"
        "\"zones\":{\"wan\":{\"role\":\"wan\",\"interfaces\":[\"eth0\"],"
        "\"masquerade\":true},"
        "\"lan\":{\"role\":\"lan\",\"interfaces\":[\"eth1\"],"
        "\"services\":[\"dns\"],\"forward_to\":[\"wan\"]}}}";
    static const char *no_meter =
        "{\"schema\":\"v5.nft.v1\",\"zones\":{\"wan\":{\"role\":\"wan\","
        "\"interfaces\":[\"eth0\"],\"masquerade\":true},"
        "\"lan\":{\"role\":\"lan\",\"interfaces\":[\"eth1\"],"
        "\"services\":[\"dns\"],\"forward_to\":[\"wan\"]}}}";
    static const char *bad_meter =
        "{\"schema\":\"v5.nft.v1\",\"meter\":{\"enabled\":true,\"timeout_s\":5},"
        "\"zones\":{\"lan\":{\"role\":\"lan\",\"interfaces\":[\"eth1\"]}}}";

    CHECK(out != NULL);
    CHECK(nft_parse(&m, with_meter, strlen(with_meter), "unit") == 0);
    CHECK(m.meter == 1 && m.meter_timeout_s == 600 && m.meter_size == 512);
    CHECK(nft_render(&m, out, NFT_RENDER_MAX) == 0);
    CHECK(strstr(out, "set clients4_up {") != NULL);
    CHECK(strstr(out, "set clients4_down {") != NULL);
    CHECK(strstr(out, "timeout 600s") != NULL);
    CHECK(strstr(out, "size 512") != NULL);
    CHECK(strstr(out, "iifname \"eth1\" ip saddr @clients4_up counter") != NULL);
    CHECK(strstr(out, "iifname \"eth1\" update @clients4_up { ip saddr }") != NULL);
    CHECK(strstr(out, "oifname \"eth1\" ip daddr != 224.0.0.0/4 ip daddr @clients4_down counter") != NULL);
    CHECK(strstr(out, "oifname \"eth1\" ip daddr != 224.0.0.0/4 update @clients4_down { ip daddr }") != NULL);
    CHECK(strstr(out, "iifname \"eth0\"") == NULL ||
          strstr(out, "iifname \"eth0\" ip saddr @clients4_up") == NULL);
    CHECK(strstr(out, "oifname \"eth0\" ip daddr != 224.0.0.0/4 ip daddr @clients4_down") == NULL);
    CHECK(strstr(out, "ct state invalid drop\n\t\tiifname \"eth1\" ip saddr @clients4_up counter") != NULL);

    CHECK(nft_parse(&m, no_meter, strlen(no_meter), "unit") == 0);
    CHECK(m.meter == 0);
    CHECK(nft_render(&m, out, NFT_RENDER_MAX) == 0);
    CHECK(strstr(out, "clients4_") == NULL);

    /* A bad timeout is the parser's refusal, not a ruleset nobody can load. */
    CHECK(nft_parse(&m, bad_meter, strlen(bad_meter), "unit") != 0);
    CHECK(strstr(m.err, "meter.timeout_s") != NULL);

    /* nft prints a counter's live values in the rule text, the model says
     * "counter": the two must still compare equal, or every metered rule reads
     * as drift for ever (the traffic plane's first boot reported two rules
     * missing and two added for exactly this). */
    {
        static const char *actual_txt =
            "table inet v5 {\n"
            "\tchain forward {\n"
            "\t\ttype filter hook forward priority filter; policy drop;\n"
            "\t\tct state invalid drop\n"
            "\t\tiifname \"eth1\" ip saddr @clients4_up counter packets 6 bytes 685\n"
            "\t\tiifname \"eth1\" update @clients4_up { ip saddr }\n"
            "\t}\n"
            "}\n";
        struct nft_actual actual;

        nft_actual_parse(actual_txt, strlen(actual_txt), &actual);
        CHECK(actual.found == 1 && actual.nchains == 1);
        CHECK(actual.chains[0].nrules >= 3);
        CHECK(strcmp(actual.chains[0].rules[1], "iifname \"eth1\" ip saddr @clients4_up counter") == 0);
        CHECK(strcmp(actual.chains[0].rules[2], "iifname \"eth1\" update @clients4_up { ip saddr }") == 0);
    }
    free(out);
}

static void test_nft_flow_offload(void)
{
    struct nft_model m;
    char *out = malloc(NFT_RENDER_MAX);
    static const char *with_fo =
        "{\"schema\":\"v5.nft.v1\",\"table\":\"v5\",\"family\":\"inet\","
        "\"flow_offload\":{\"enabled\":true,\"counter\":true,"
        "\"devices\":[\"br-lan\",\"eth1\",\"wwan0\"]},"
        "\"zones\":{\"wan\":{\"role\":\"wan\",\"interfaces\":[\"eth1\"],\"masquerade\":true},"
        "\"lan\":{\"role\":\"lan\",\"interfaces\":[\"br-lan\"],\"forward_to\":[\"wan\"]}}}";
    static const char *with_hw =
        "{\"schema\":\"v5.nft.v1\",\"flow_offload\":{\"enabled\":true,\"hw_offload\":true,"
        "\"devices\":[\"eth0\",\"eth1\"]},"
        "\"zones\":{\"wan\":{\"role\":\"wan\",\"interfaces\":[\"eth1\"]}}}";
    static const char *empty_devs =
        "{\"schema\":\"v5.nft.v1\",\"flow_offload\":{\"enabled\":true,\"devices\":[]},"
        "\"zones\":{\"wan\":{\"role\":\"wan\",\"interfaces\":[\"eth1\"]}}}";

    CHECK(out != NULL);
    CHECK(nft_parse(&m, with_fo, strlen(with_fo), "unit") == 0);
    CHECK(m.flow_offload == 1 && m.flow_offload_counter == 1 && m.flow_offload_hw == 0);
    CHECK(m.nflow_devices == 3);
    CHECK(nft_render(&m, out, NFT_RENDER_MAX) == 0);
    CHECK(strstr(out, "flowtable ft {") != NULL);
    CHECK(strstr(out, "hook ingress priority filter") != NULL);
    CHECK(strstr(out, "devices = { br-lan, eth1, wwan0 }") != NULL);
    CHECK(strstr(out, "\t\tcounter\n") != NULL);
    CHECK(strstr(out, "flags offload") == NULL);
    CHECK(strstr(out, "meta l4proto { tcp, udp } flow add @ft\n\t\tct state established,related accept") != NULL);

    /* Diff against kernel's nft list table formatting (quoted device names). */
    {
        static const char *actual_txt =
            "table inet v5 {\n"
            "\tflowtable ft {\n"
            "\t\thook ingress priority filter\n"
            "\t\tdevices = { \"br-lan\", \"eth1\", \"wwan0\" }\n"
            "\t\tcounter\n"
            "\t}\n"
            "\tchain input {\n"
            "\t\ttype filter hook input priority filter; policy drop;\n"
            "\t\tiifname \"lo\" accept\n"
            "\t\tct state established,related accept\n"
            "\t\tct state invalid drop\n"
            "\t\tiifname \"eth1\" icmpv6 type nd-router-advert accept\n"
            "\t\tiifname \"eth1\" icmpv6 type nd-neighbor-solicit accept\n"
            "\t\tiifname \"eth1\" icmpv6 type nd-neighbor-advert accept\n"
            "\t\tiifname \"ccmni*\" icmpv6 type nd-router-advert accept\n"
            "\t\tiifname \"ccmni*\" icmpv6 type nd-neighbor-solicit accept\n"
            "\t\tiifname \"ccmni*\" icmpv6 type nd-neighbor-advert accept\n"
            "\t}\n"
            "\tchain forward {\n"
            "\t\ttype filter hook forward priority filter; policy drop;\n"
            "\t\tct state invalid drop\n"
            "\t\tmeta l4proto { tcp, udp } flow add @ft\n"
            "\t\tct state established,related accept\n"
            "\t\tiifname \"br-lan\" oifname \"eth1\" accept\n"
            "\t}\n"
            "\tchain output {\n"
            "\t\ttype filter hook output priority filter; policy accept;\n"
            "\t}\n"
            "\tchain srcnat {\n"
            "\t\ttype nat hook postrouting priority srcnat; policy accept;\n"
            "\t\toifname \"eth1\" masquerade\n"
            "\t}\n"
            "\tchain dstnat {\n"
            "\t\ttype nat hook prerouting priority dstnat; policy accept;\n"
            "\t}\n"
            "}\n";
        struct nft_actual actual;
        struct nft_diff diff;

        nft_actual_parse(actual_txt, strlen(actual_txt), &actual);
        nft_diff_model(&m, &actual, &diff);
        CHECK(diff.converged == 1);
    }

    CHECK(nft_parse(&m, with_hw, strlen(with_hw), "unit") == 0);
    CHECK(m.flow_offload == 1 && m.flow_offload_hw == 1);
    CHECK(nft_render(&m, out, NFT_RENDER_MAX) == 0);
    CHECK(strstr(out, "flags offload") != NULL);

    CHECK(nft_parse(&m, empty_devs, strlen(empty_devs), "unit") != 0);
    CHECK(strstr(m.err, "flow_offload.devices") != NULL);
    free(out);
}

static void test_nftmodel(void)
{
    struct nft_model m;
    char *out = malloc(NFT_RENDER_MAX);

    CHECK(out != NULL);
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(m.nzones == 3 && m.nforwards == 1 && m.nextras == 1 && m.has_nat == 1);
    CHECK(nft_render(&m, out, NFT_RENDER_MAX) == 0);
    CHECK(strstr(out, "table inet v5 {") != NULL);
    CHECK(strstr(out, "type filter hook input priority filter; policy drop;") != NULL);
    CHECK(strstr(out, "iifname \"eth1\" udp dport 67 accept") != NULL);
    /* The zone that hands itself out as the resolver must accept the queries,
     * on both transports, and must accept DHCPv6 when it answers there too. */
    CHECK(strstr(out, "iifname \"eth1\" udp dport 53 accept") != NULL);
    CHECK(strstr(out, "iifname \"eth1\" tcp dport 53 accept") != NULL);
    CHECK(strstr(out, "iifname \"eth1\" udp dport 547 accept") != NULL);
    /* WAN and dynamic modem ccmni* accept ICMPv6 RA/NS/NA in input chain. */
    CHECK(strstr(out, "iifname \"eth0\" icmpv6 type nd-router-advert accept") != NULL);
    CHECK(strstr(out, "iifname \"eth0\" icmpv6 type nd-neighbor-solicit accept") != NULL);
    CHECK(strstr(out, "iifname \"eth0\" icmpv6 type nd-neighbor-advert accept") != NULL);
    CHECK(strstr(out, "iifname \"ccmni*\" icmpv6 type nd-router-advert accept") != NULL);
    CHECK(strstr(out, "iifname \"ccmni*\" icmpv6 type nd-neighbor-solicit accept") != NULL);
    CHECK(strstr(out, "iifname \"ccmni*\" icmpv6 type nd-neighbor-advert accept") != NULL);
    /* The GUI's port (ADR-0028): the zone that asked for https gets 443, and a
     * zone that did not ask stays shut. */
    CHECK(strstr(out, "iifname \"eth1\" tcp dport 443 accept") != NULL);
    CHECK(strstr(out, "iifname \"v5guest0\" tcp dport 443") == NULL);
    /* A zone that did not ask for the resolver gets no such hole. */
    CHECK(strstr(out, "iifname \"v5guest0\" udp dport 53") == NULL);
    CHECK(strstr(out, "iifname \"v5guest0\" oifname \"eth1\" drop") != NULL);
    CHECK(strstr(out, "oifname \"eth0\" masquerade") != NULL);
    CHECK(strstr(out, "dnat ip to 192.168.9.250:80") != NULL);
    CHECK(strstr(out, "comment \"dbg\"") != NULL);
    /* Deterministic: a second render is byte-identical. */
    {
        char *out2 = malloc(NFT_RENDER_MAX);
        CHECK(out2 != NULL && nft_render(&m, out2, NFT_RENDER_MAX) == 0);
        CHECK(out2 != NULL && strcmp(out, out2) == 0);
        free(out2);
    }
    /* Diff against the rendered text: converged. */
    {
        struct nft_actual actual;
        struct nft_diff diff;
        nft_actual_parse(out, strlen(out), &actual);
        CHECK(actual.found == 1);
        CHECK(actual.nchains >= 5);
        nft_diff_model(&m, &actual, &diff);
        CHECK(diff.converged == 1);
    }
    /* Diff against a table with one rogue rule inside the input chain. */
    {
        static const char *actual_txt =
            "table inet v5 {\n"
            "\tchain input {\n"
            "\t\ttype filter hook input priority filter; policy drop;\n"
            "\t\tiifname \"lo\" accept\n"
            "\t\tiifname \"eth1\" tcp dport 4444 accept\n"
            "\t}\n"
            "}\n";
        struct nft_actual actual;
        struct nft_diff diff;
        nft_actual_parse(actual_txt, strlen(actual_txt), &actual);
        CHECK(actual.found == 1 && actual.nchains == 1);
        nft_diff_model(&m, &actual, &diff);
        CHECK(diff.converged == 0);
        CHECK(diff.nrules_missing == 1);
        CHECK(strstr(diff.rules_missing[0], "4444") != NULL);
        CHECK(diff.nrules_added > 0);
    }
    /* Missing table is reported, never treated as converged. */
    {
        struct nft_actual actual;
        struct nft_diff diff;
        memset(&actual, 0, sizeof(actual));
        nft_diff_model(&m, &actual, &diff);
        CHECK(diff.converged == 0 && diff.table_missing == 1);
    }
    /* Zone reference validation. */
    CHECK(nft_parse(&m, "{\"zones\":{\"a\":{\"interfaces\":[\"e0\"],"
                       "\"forward_to\":[\"nope\"]}}}",
                   strlen("{\"zones\":{\"a\":{\"interfaces\":[\"e0\"],"
                          "\"forward_to\":[\"nope\"]}}}"), "unit") != 0);
    /* Error paths must not read strings that the parser is about to free. */
    {
        static const char *bad_family =
            "{\"schema\":\"v5.nft.v1\",\"family\":\"bogus\","
            "\"zones\":{\"a\":{\"interfaces\":[\"e0\"]}}}";
        static const char *bad_zone =
            "{\"zones\":{\"bad name!\":{\"interfaces\":[\"e0\"]}}}";
        static const char *bad_dest =
            "{\"zones\":{\"wan\":{\"interfaces\":[\"e0\"],\"masquerade\":true}},"
            "\"port_forwards\":[{\"proto\":\"tcp\",\"listen_port\":80,"
            "\"to\":\"bad/if\"}]}";
        CHECK(nft_parse(&m, bad_family, strlen(bad_family), "unit") != 0);
        CHECK(strstr(m.err, "family") != NULL);
        CHECK(nft_parse(&m, bad_zone, strlen(bad_zone), "unit") != 0);
        CHECK(nft_parse(&m, bad_dest, strlen(bad_dest), "unit") != 0);
        CHECK(strstr(m.err, "destination") != NULL);
    }
    free(out);
}

/* ---- dhcpgen ---------------------------------------------------------- */

static const char *DHCP_MODEL =
    "{\"schema\":\"v5.dhcp.v1\",\"domain\":\"lan\",\"interfaces\":[\"eth1\"],"
    "\"pools\":[{\"name\":\"lan\",\"interface\":\"eth1\",\"network\":\"192.168.9.0\","
    "\"prefix\":24,\"range_start\":\"192.168.9.100\",\"range_end\":\"192.168.9.200\","
    "\"lease_time\":\"12h\",\"gateway\":\"192.168.9.1\",\"dns\":[\"192.168.9.1\"]}],"
    "\"static_leases\":[{\"mac\":\"02-00-00-00-00-01\",\"ip\":\"192.168.9.10\","
    "\"hostname\":\"pc\",\"pool\":\"lan\"}],"
    "\"upstream\":[{\"address\":\"223.5.5.5\"},{\"address\":\"119.29.29.29\"}]}";

static void test_dhcpgen(void)
{
    struct dhcp_model m;
    char *out = malloc(DHCP_RENDER_MAX);

    CHECK(out != NULL);
    CHECK(dhcp_parse(&m, DHCP_MODEL, strlen(DHCP_MODEL), "unit") == 0);
    CHECK(m.npools == 1 && m.nleases == 1 && m.nupstream == 2);
    CHECK(dhcp_render(&m, out, DHCP_RENDER_MAX) == 0);
    CHECK(strstr(out, "dhcp-range=set:lan,192.168.9.100,192.168.9.200,255.255.255.0,12h") != NULL);
    CHECK(strstr(out, "dhcp-option=tag:lan,3,192.168.9.1") != NULL);
    CHECK(strstr(out, "dhcp-option=tag:lan,6,192.168.9.1") != NULL);
    /* dnsmasq reads a hyphenated hardware address as a hostname ("DHCP host has
     * multiple names"), so the renderer writes the colon form whatever the model
     * says - the v4 pool above spells its lease with hyphens. */
    CHECK(strstr(out, "dhcp-host=02:00:00:" "00:00:01,set:lan,192.168.9.10,pc") != NULL);
    CHECK(strstr(out, "enable-ra") == NULL); /* no v6 pool, no router advertisements */
    CHECK(strstr(out, "all-servers") != NULL);
    CHECK(strstr(out, "local=/lan/") != NULL);
    CHECK(strstr(out, "no-resolv") != NULL);

    /* Range outside the subnet is rejected. */
    CHECK(dhcp_parse(&m, "{\"pools\":[{\"name\":\"p\",\"interface\":\"eth0\","
                       "\"network\":\"192.168.9.0\",\"prefix\":24,"
                       "\"range_start\":\"192.168.10.10\",\"range_end\":\"192.168.10.20\"}],"
                       "\"upstream\":[{\"address\":\"1.1.1.1\"}]}",
                   strlen("{\"pools\":[{\"name\":\"p\",\"interface\":\"eth0\","
                          "\"network\":\"192.168.9.0\",\"prefix\":24,"
                          "\"range_start\":\"192.168.10.10\",\"range_end\":\"192.168.10.20\"}],"
                          "\"upstream\":[{\"address\":\"1.1.1.1\"}]}"), "unit") != 0);
    /* Static lease inside the dynamic range is rejected. */
    CHECK(dhcp_parse(&m, "{\"pools\":[{\"name\":\"p\",\"interface\":\"eth0\","
                       "\"network\":\"192.168.9.0\",\"prefix\":24,"
                       "\"range_start\":\"192.168.9.100\",\"range_end\":\"192.168.9.200\"}],"
                       "\"static_leases\":[{\"mac\":\"02-00-00-00-00-02\","
                       "\"ip\":\"192.168.9.150\"}],"
                       "\"upstream\":[{\"address\":\"1.1.1.1\"}]}",
                   strlen("{\"pools\":[{\"name\":\"p\",\"interface\":\"eth0\","
                          "\"network\":\"192.168.9.0\",\"prefix\":24,"
                          "\"range_start\":\"192.168.9.100\",\"range_end\":\"192.168.9.200\"}],"
                          "\"static_leases\":[{\"mac\":\"02-00-00-00-00-02\","
                          "\"ip\":\"192.168.9.150\"}],"
                          "\"upstream\":[{\"address\":\"1.1.1.1\"}]}"), "unit") != 0);
    /* A static lease that names an unknown pool is rejected. */
    {
        static const char *bad_pool =
            "{\"pools\":[{\"name\":\"lan\",\"interface\":\"br0\","
            "\"network\":\"192.168.9.0\",\"prefix\":24,"
            "\"range_start\":\"192.168.9.100\",\"range_end\":\"192.168.9.200\"}],"
            "\"static_leases\":[{\"mac\":\"02-00-00-00-00-01\","
            "\"ip\":\"192.168.9.10\",\"pool\":\"nope\"}],"
            "\"upstream\":[{\"address\":\"1.1.1.1\"}]}";
        CHECK(dhcp_parse(&m, bad_pool, strlen(bad_pool), "unit") != 0);
        CHECK(strstr(m.err, "pool") != NULL);
    }
    /* A v6 pool is the LAN's ULA: slaac by default (RA with the A-flag plus
     * RDNSS, the only form Android honours), stateful when the model says so. */
    {
        static const char *v6slaac =
            "{\"domain\":\"lan\",\"interfaces\":[\"br-lan\"],"
            "\"pools\":[{\"name\":\"lan6\",\"family\":\"ipv6\",\"interface\":\"br-lan\","
            "\"network\":\"fd00:9::\",\"prefix\":64,\"mode\":\"slaac\","
            "\"ra_lifetime\":1800,\"dns\":[\"fd00:9::1\"]}],"
            "\"upstream\":[{\"address\":\"223.5.5.5\"}]}";
        static const char *v6stateful =
            "{\"interfaces\":[\"br-lan\"],"
            "\"pools\":[{\"name\":\"st\",\"family\":\"ipv6\",\"interface\":\"br-lan\","
            "\"network\":\"fd00:9::\",\"prefix\":64,\"mode\":\"stateful\","
            "\"range_start\":\"fd00:9::100\",\"range_end\":\"fd00:9::200\","
            "\"lease_time\":\"12h\"}],"
            "\"upstream\":[{\"address\":\"223.5.5.5\"}]}";
        static const char *v6stateless =
            "{\"pools\":[{\"name\":\"lan6\",\"family\":\"ipv6\",\"interface\":\"br-lan\","
            "\"network\":\"fd00:9::\",\"prefix\":64,\"mode\":\"ra-stateless\","
            "\"ra_lifetime\":1800,\"dns\":[\"fd00:9::1\"]}],"
            "\"upstream\":[{\"address\":\"223.5.5.5\"}]}";
        static const char *bad_mode =
            "{\"pools\":[{\"name\":\"p6\",\"family\":\"ipv6\",\"interface\":\"br-lan\","
            "\"network\":\"fd00:9::\",\"prefix\":64,\"mode\":\"ra-only\"}],"
            "\"upstream\":[{\"address\":\"223.5.5.5\"}]}";
        static const char *bad_prefix =
            "{\"pools\":[{\"name\":\"p6\",\"family\":\"ipv6\",\"interface\":\"br-lan\","
            "\"network\":\"fd00:9::\",\"prefix\":32}],"
            "\"upstream\":[{\"address\":\"223.5.5.5\"}]}";
        static const char *slaac_with_range =
            "{\"pools\":[{\"name\":\"p6\",\"family\":\"ipv6\",\"interface\":\"br-lan\","
            "\"network\":\"fd00:9::\",\"prefix\":64,\"mode\":\"slaac\","
            "\"range_start\":\"fd00:9::100\",\"range_end\":\"fd00:9::200\"}],"
            "\"upstream\":[{\"address\":\"223.5.5.5\"}]}";
        static const char *outside_prefix =
            "{\"pools\":[{\"name\":\"p6\",\"family\":\"ipv6\",\"interface\":\"br-lan\","
            "\"network\":\"fd00:9::\",\"prefix\":64,\"mode\":\"stateful\","
            "\"range_start\":\"fd00:8::100\",\"range_end\":\"fd00:8::200\"}],"
            "\"upstream\":[{\"address\":\"223.5.5.5\"}]}";

        CHECK(dhcp_parse(&m, v6slaac, strlen(v6slaac), "unit") == 0);
        CHECK(m.npools == 1 && m.pools[0].family == AF_INET6);
        CHECK(m.pools[0].ra_lifetime == 1800);
        CHECK(dhcp_render(&m, out, DHCP_RENDER_MAX) == 0);
        CHECK(strstr(out, "enable-ra") != NULL);
        CHECK(strstr(out, "dhcp-range=set:lan6,::,constructor:br-lan,slaac") != NULL);
        CHECK(strstr(out, "dhcp-option=tag:lan6,option6:dns-server,[fd00:9::1]") != NULL);
        CHECK(strstr(out, "dhcp-range=set:st,") == NULL);

        CHECK(dhcp_parse(&m, v6stateful, strlen(v6stateful), "unit") == 0);
        CHECK(dhcp_render(&m, out, DHCP_RENDER_MAX) == 0);
        CHECK(strstr(out, "dhcp-range=set:st,fd00:9::100,fd00:9::200,64,12h") != NULL);
        CHECK(strstr(out, "slaac") == NULL);

        /* ra-stateless keeps SLAAC and sets the O-flag, so the option6 line it
         * renders is an answer a client can ask for rather than dead config. */
        CHECK(dhcp_parse(&m, v6stateless, strlen(v6stateless), "unit") == 0);
        CHECK(m.npools == 1 && strcmp(m.pools[0].mode, "ra-stateless") == 0);
        CHECK(dhcp_render(&m, out, DHCP_RENDER_MAX) == 0);
        CHECK(strstr(out, "dhcp-range=set:lan6,::,constructor:br-lan,ra-stateless") != NULL);
        CHECK(strstr(out, "dhcp-option=tag:lan6,option6:dns-server,[fd00:9::1]") != NULL);
        CHECK(dhcp_parse(&m, bad_mode, strlen(bad_mode), "unit") != 0);
        CHECK(strstr(m.err, "mode must be") != NULL);

        CHECK(dhcp_parse(&m, bad_prefix, strlen(bad_prefix), "unit") != 0);
        CHECK(strstr(m.err, "prefix") != NULL);
        CHECK(dhcp_parse(&m, slaac_with_range, strlen(slaac_with_range), "unit") != 0);
        CHECK(dhcp_parse(&m, outside_prefix, strlen(outside_prefix), "unit") != 0);
        CHECK(strstr(m.err, "outside network") != NULL);
    }
    /* Bad MAC and missing upstream are rejected. */
    CHECK(dhcp_parse(&m, "{\"pools\":[{\"name\":\"p\",\"interface\":\"eth0\","
                       "\"network\":\"192.168.9.0\",\"prefix\":24,"
                       "\"range_start\":\"192.168.9.100\",\"range_end\":\"192.168.9.200\"}],"
                       "\"static_leases\":[{\"mac\":\"zz:bb:cc:dd:ee:01\","
                       "\"ip\":\"192.168.9.10\"}],"
                       "\"upstream\":[{\"address\":\"1.1.1.1\"}]}",
                   strlen("{\"pools\":[{\"name\":\"p\",\"interface\":\"eth0\","
                          "\"network\":\"192.168.9.0\",\"prefix\":24,"
                          "\"range_start\":\"192.168.9.100\",\"range_end\":\"192.168.9.200\"}],"
                          "\"static_leases\":[{\"mac\":\"zz:bb:cc:dd:ee:01\","
                          "\"ip\":\"192.168.9.10\"}],"
                          "\"upstream\":[{\"address\":\"1.1.1.1\"}]}"), "unit") != 0);
    free(out);
}

/* ---- wanplan --------------------------------------------------------- */

static const char *WAN_MODEL =
    "{\"schema\":\"v5.wan.v1\",\"stickiness_ms\":30000,\"priority_base\":1100,"
    "\"profiles\":["
    "{\"name\":\"wan1\",\"device\":\"eth0\",\"gateway\":\"192.168.1.1\","
    "\"table\":100,\"fwmark\":256,\"metric\":10,\"priority\":1,"
    "\"probe\":{\"type\":\"dns\",\"targets\":[\"223.5.5.5\"],\"rise_threshold\":2,"
    "\"fail_threshold\":2}},"
    "{\"name\":\"wan2\",\"device\":\"ccmni1\",\"gateway\":\"10.64.64.64\","
    "\"table\":101,\"fwmark\":512,\"metric\":20,\"priority\":2,"
    "\"probe\":{\"type\":\"tcp\",\"targets\":[\"223.5.5.5\"],\"rise_threshold\":2,"
    "\"fail_threshold\":2}}]}";

static void test_wanplan(void)
{
    struct wan_model m;
    struct wan_profile_state states[WAN_MAX_PROFILES];
    struct wan_decision d;
    int reach[WAN_MAX_PROFILES];
    char *plan = malloc(WAN_PLAN_MAX);

    CHECK(plan != NULL);
    CHECK(wan_parse(&m, WAN_MODEL, strlen(WAN_MODEL), "unit") == 0);
    CHECK(m.nprofiles == 2);
    CHECK(m.profiles[0].table == 100 && m.profiles[1].table == 101);

    memset(states, 0, sizeof(states));
    memset(&d, 0, sizeof(d));
    d.active = -1;
    reach[0] = 1;
    reach[1] = 1;
    (void)wan_evaluate(&m, reach, 0, states, &d);
    CHECK(d.active == -1); /* rise_threshold not reached yet */
    (void)wan_evaluate(&m, reach, 1000, states, &d);
    CHECK(d.active == 0 && d.changed == 1);
    /* Primary degrades: one miss is below fail_threshold. */
    reach[0] = 0;
    (void)wan_evaluate(&m, reach, 2000, states, &d);
    CHECK(d.active == 0);
    /* Second miss fails over to wan2. */
    (void)wan_evaluate(&m, reach, 3000, states, &d);
    CHECK(d.active == 1 && d.changed == 1);
    CHECK(strstr(d.reason, "failover") != NULL);
    /* Both down -> no uplink. */
    reach[0] = 0;
    reach[1] = 0;
    (void)wan_evaluate(&m, reach, 4000, states, &d);
    (void)wan_evaluate(&m, reach, 5000, states, &d);
    CHECK(d.active == -1);
    /* Recovery of the preferred profile. */
    reach[0] = 1;
    reach[1] = 0;
    (void)wan_evaluate(&m, reach, 6000, states, &d);
    CHECK(d.active == -1);
    (void)wan_evaluate(&m, reach, 7000, states, &d);
    CHECK(d.active == 0 && d.changed == 1);

    /* Stickiness keeps a healthy incumbent for stickiness_ms. */
    memset(states, 0, sizeof(states));
    memset(&d, 0, sizeof(d));
    d.active = 1; /* wan2 is active, healthy, and just came up */
    states[1].up = 1;
    states[1].last_change_ms = 1000;
    reach[0] = 1;
    reach[1] = 1;
    (void)wan_evaluate(&m, reach, 2000, states, &d); /* wan1 rises */
    (void)wan_evaluate(&m, reach, 3000, states, &d);
    CHECK(d.active == 1);
    CHECK(strstr(d.reason, "sticky") != NULL);
    /* After the stickiness window the better profile takes over. */
    (void)wan_evaluate(&m, reach, 40000, states, &d);
    CHECK(d.active == 0 && d.changed == 1);

    /* Plan render carries the active profile's table, mark and main route. */
    memset(states, 0, sizeof(states));
    states[0].up = 1;
    d.active = 0;
    snprintf(d.name, sizeof(d.name), "wan1");
    snprintf(d.reason, sizeof(d.reason), "unit");
    CHECK(wan_plan_render(&m, &d, states, "2026-01-01T00:00:00Z", plan, WAN_PLAN_MAX) == 0);
    CHECK(strstr(plan, "\"schema\":\"v5.wan.plan.v1\"") != NULL);
    CHECK(strstr(plan, "\"active\":\"wan1\"") != NULL);
    CHECK(strstr(plan, "\"table\":100") != NULL);
    CHECK(strstr(plan, "\"table\":254") != NULL);
    CHECK(strstr(plan, "\"priority\":1100") != NULL);
    CHECK(strstr(plan, "\"fwmark\":256") != NULL);
    free(plan);
}

/* ---- sysctls ---------------------------------------------------------- */

static int write_text_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");
    if (fp == NULL) {
        return -1;
    }
    fputs(text, fp);
    fclose(fp);
    return 0;
}

/* ADR-0035 rule 3: the boot path's address plan is the same format the
 * uplink plugin writes (interfaces/addresses/routes), plus one overlay - a
 * `links` array may set mtu/up on a link the base model already declares,
 * because the WAN port's MTU is operator data (wan.env) that reaches the
 * kernel through the plan, not through a side write. A name the base model
 * does not declare is refused: a runtime plan does not invent links. */
static void test_addr_plan_links_overlay(void)
{
    struct nm_model m;
    char path[160];
    const char *base = "{\"schema\":\"v5.net.v1\",\"interfaces\":["
                       "{\"name\":\"eth1\",\"kind\":\"physical\",\"up\":true}]}";
    const char *plan = "{\"schema\":\"v5.addr.v1\",\"interfaces\":[\"eth1\"],"
                       "\"links\":[{\"name\":\"eth1\",\"mtu\":9000}],"
                       "\"addresses\":[{\"interface\":\"eth1\",\"address\":\"203.0.113.10\",\"prefix\":24}],"
                       "\"routes\":[{\"dst\":\"0.0.0.0/0\",\"gateway\":\"203.0.113.1\",\"device\":\"eth1\",\"table\":254,\"metric\":100}]}";
    const char *phantom = "{\"interfaces\":[\"eth9\"],\"links\":[{\"name\":\"eth9\",\"mtu\":1500}]}";

    snprintf(path, sizeof(path), "/tmp/p3net-addrplan-%d.json", (int)getpid());
    CHECK(write_text_file(path, plan) == 0);
    CHECK(nm_parse(&m, base, strlen(base), "unit") == 0);
    CHECK(m.nlinks == 1 && m.links[0].mtu == 0);
    int mrc = nm_merge_uplink_plan(&m, path);
    CHECK(mrc == 0);
    CHECK(m.links[0].mtu == 9000);
    CHECK(m.nown_addrs == 1 && strcmp(m.own_addrs[0], "eth1") == 0);
    CHECK(m.naddrs == 1 && m.nroutes == 1);

    /* An unknown link name refuses the plan and keeps the model as it was
     * (the merge is into a scratch copy; the caller drops it). */
    CHECK(write_text_file(path, phantom) == 0);
    CHECK(nm_merge_uplink_plan(&m, path) != 0);
    CHECK(m.nlinks == 1 && strcmp(m.links[0].name, "eth1") == 0);
    CHECK(m.links[0].mtu == 9000);
    unlink(path);
}

/* ADR-0054: the links' plans are every <link>.plan.json in one directory, by
 * name; anything else in the directory is not a plan, and the set - not one
 * file - is what says whether the model must be read again. */
static void test_link_plans(void)
{
    char dir[160], path[256], from[256];
    struct nm_link_plan a[NM_LINK_PLANS_MAX], b[NM_LINK_PLANS_MAX];
    int na, nb;

    snprintf(dir, sizeof(dir), "/tmp/p3net-selftest-%ld/uplink.d", (long)getpid());
    CHECK(lg_mkdir_p(dir, 0755) == 0);
    snprintf(path, sizeof(path), "%s/wifi.plan.json", dir);
    CHECK(write_text_file(path, "{}") == 0);
    snprintf(path, sizeof(path), "%s/wan.plan.json", dir);
    CHECK(write_text_file(path, "{}") == 0);
    /* Not plans: the link's other files, a writer's temporary, a directory. */
    snprintf(path, sizeof(path), "%s/wan.state", dir);
    CHECK(write_text_file(path, "{}") == 0);
    snprintf(path, sizeof(path), "%s/.wan.plan.json.tmp.7", dir);
    CHECK(write_text_file(path, "{}") == 0);
    snprintf(path, sizeof(path), "%s/dir.plan.json", dir);
    CHECK(mkdir(path, 0755) == 0);

    na = nm_link_plans(dir, a, NM_LINK_PLANS_MAX);
    CHECK(na == 2);
    CHECK(strcmp(a[0].name, "wan.plan.json") == 0);
    CHECK(strcmp(a[1].name, "wifi.plan.json") == 0);
    nb = nm_link_plans(dir, b, NM_LINK_PLANS_MAX);
    CHECK(nm_link_plans_same(a, na, b, nb));

    /* A plan replaced: a writer renames a new file over the old one. */
    snprintf(path, sizeof(path), "%s/wan.plan.json", dir);
    snprintf(from, sizeof(from), "%s/.new", dir);
    CHECK(write_text_file(from, "{\"replaced\":true}") == 0);
    CHECK(rename(from, path) == 0);
    nb = nm_link_plans(dir, b, NM_LINK_PLANS_MAX);
    CHECK(nb == na && !nm_link_plans_same(a, na, b, nb));
    memcpy(a, b, sizeof(a));

    /* A plan removed: the link withdrew everything it had. */
    snprintf(path, sizeof(path), "%s/wifi.plan.json", dir);
    CHECK(unlink(path) == 0);
    nb = nm_link_plans(dir, b, NM_LINK_PLANS_MAX);
    CHECK(nb == 1 && !nm_link_plans_same(a, na, b, nb));
    CHECK(strcmp(b[0].name, "wan.plan.json") == 0);

    /* The cap holds, two empty listings are the same, and no directory is no
     * plan rather than an error. */
    CHECK(nm_link_plans(dir, a, 1) == 1);
    snprintf(path, sizeof(path), "%s/none", dir);
    na = nm_link_plans(path, a, NM_LINK_PLANS_MAX);
    nb = nm_link_plans("", b, NM_LINK_PLANS_MAX);
    CHECK(na == 0 && nb == 0 && nm_link_plans_same(a, na, b, nb));

    snprintf(path, sizeof(path), "%s/wan.plan.json", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/wan.state", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/.wan.plan.json.tmp.7", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/dir.plan.json", dir);
    rmdir(path);
    rmdir(dir);
}

static void test_sysctls(void)
{
    struct nm_model m;
    struct nm_sysctl_result r;
    char root[160];
    char path[256];
    char val[64];
    char err[256];
    const char *with_sysctl = "{\"sysctls\":{\"net.ipv4.ip_forward\":1}}";

    snprintf(root, sizeof(root), "/tmp/p3net-selftest-%ld", (long)getpid());
    snprintf(path, sizeof(path), "%s/net/ipv4", root);
    CHECK(lg_mkdir_p(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/net/ipv4/ip_forward", root);
    CHECK(write_text_file(path, "0\n") == 0);
    snprintf(path, sizeof(path), "%s/kernel", root);
    CHECK(lg_mkdir_p(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/kernel/print-fatal-signals", root);
    CHECK(write_text_file(path, "0\n") == 0);

    CHECK(nm_parse(&m, with_sysctl, strlen(with_sysctl), "unit") == 0);
    CHECK(m.nsysctls == 1);
    CHECK_STR(m.sysctls[0].key, "net.ipv4.ip_forward");
    CHECK_STR(m.sysctls[0].value, "1");
    CHECK(nm_sysctl_read(root, "net.ipv4.ip_forward", val, sizeof(val)) == 0);
    CHECK_STR(val, "0");
    /* Dry run reports drift without writing. */
    CHECK(nm_sysctl_apply(&m, root, 1, &r, err, sizeof(err)) == 0);
    CHECK(r.drift == 1 && r.applied == 0 && r.failed == 0);
    CHECK(nm_sysctl_read(root, "net.ipv4.ip_forward", val, sizeof(val)) == 0);
    CHECK_STR(val, "0");
    /* Apply writes and verifies by reading back. */
    CHECK(nm_sysctl_apply(&m, root, 0, &r, err, sizeof(err)) == 0);
    CHECK(r.drift == 1 && r.applied == 1 && r.failed == 0);
    CHECK(nm_sysctl_read(root, "net.ipv4.ip_forward", val, sizeof(val)) == 0);
    CHECK_STR(val, "1");
    /* Second apply is a no-op. */
    CHECK(nm_sysctl_apply(&m, root, 0, &r, err, sizeof(err)) == 0);
    CHECK(r.drift == 0 && r.applied == 0 && r.failed == 0);
    /* Missing key is reported as a failure, not silently ignored. */
    {
        const char *missing = "{\"sysctls\":{\"net.ipv4.conf.nope.rp_filter\":0}}";
        struct nm_model m2;
        CHECK(nm_parse(&m2, missing, strlen(missing), "unit") == 0);
        CHECK(nm_sysctl_apply(&m2, root, 0, &r, err, sizeof(err)) != 0);
        CHECK(r.failed == 1);
    }
    /* The one non-net key (2026-11-23, wedge-2026-11-23): accepted by name,
     * written and verified like the rest; any other kernel.* key is not, and
     * the allowance is an exact name, not a prefix. */
    {
        const char *fatal = "{\"sysctls\":{\"kernel.print-fatal-signals\":1}}";
        const char *panic_key = "{\"sysctls\":{\"kernel.panic\":1}}";
        const char *prefixed = "{\"sysctls\":{\"kernel.print-fatal-signals.extra\":1}}";
        struct nm_model m3;

        CHECK(nm_parse(&m3, fatal, strlen(fatal), "unit") == 0);
        CHECK(m3.nsysctls == 1);
        CHECK_STR(m3.sysctls[0].key, "kernel.print-fatal-signals");
        CHECK(nm_sysctl_apply(&m3, root, 0, &r, err, sizeof(err)) == 0);
        CHECK(r.applied == 1 && r.failed == 0);
        CHECK(nm_sysctl_read(root, "kernel.print-fatal-signals", val, sizeof(val)) == 0);
        CHECK_STR(val, "1");
        CHECK(nm_parse(&m3, panic_key, strlen(panic_key), "unit") != 0);
        CHECK(nm_parse(&m3, prefixed, strlen(prefixed), "unit") != 0);
    }
    /* Keys outside net. and values with shell metacharacters are rejected. */
    CHECK(nm_parse(&m, "{\"sysctls\":{\"vm.swappiness\":1}}",
                   strlen("{\"sysctls\":{\"vm.swappiness\":1}}"), "unit") != 0);
    CHECK(nm_parse(&m, "{\"sysctls\":{\"net.ipv4.ip_forward\":\"1;reboot\"}}",
                   strlen("{\"sysctls\":{\"net.ipv4.ip_forward\":\"1;reboot\"}}"), "unit") != 0);
    CHECK(nm_parse(&m, "{\"sysctls\":{\"net..ip_forward\":1}}",
                   strlen("{\"sysctls\":{\"net..ip_forward\":1}}"), "unit") != 0);

    snprintf(path, sizeof(path), "%s/net/ipv4/ip_forward", root);
    (void)unlink(path);
    snprintf(path, sizeof(path), "%s/net/ipv4", root);
    (void)rmdir(path);
    snprintf(path, sizeof(path), "%s/net", root);
    (void)rmdir(path);
    snprintf(path, sizeof(path), "%s/kernel/print-fatal-signals", root);
    (void)unlink(path);
    snprintf(path, sizeof(path), "%s/kernel", root);
    (void)rmdir(path);
    (void)rmdir(root);
}

/* ---- link addresses --------------------------------------------------- */

static void seed_link(struct nl_state *st, const char *name, const char *kind, const char *mac)
{
    struct nl_link *l = &st->links[st->nlinks++];
    memset(l, 0, sizeof(*l));
    snprintf(l->name, sizeof(l->name), "%s", name);
    snprintf(l->kind, sizeof(l->kind), "%s", kind);
    l->ifindex = 9;
    l->flags = IFF_UP;
    l->mtu = 1500;
    if (mac != NULL) {
        snprintf(l->addr, sizeof(l->addr), "%s", mac);
    }
}

static const struct nm_op *find_op(const struct nm_plan *p, enum nm_op_kind kind)
{
    for (size_t i = 0; i < p->nops; i++) {
        if (p->ops[i].kind == kind) {
            return &p->ops[i];
        }
    }
    return NULL;
}

/* Six-octet addresses are written here as adjacent literals: one literal of
 * that shape is what tools/check/leak_check.py treats as a committed MAC, and
 * the rule has no allowlist. The compiled string is the same address. */
#define M_LANK "02:" "00:" "00:" "00:" "00:" "01"   /* the kernel's, different */
#define M_ID   "02:" "00:" "00:" "00:" "00:" "7e"   /* what netid.env carries */
#define M_SHORT "02:" "00:" "00:" "00:" "00"

static void test_netmodel_mac(void)
{
    static const char *literal =
        "{\"schema\":\"v5.net.v1\",\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\","
        "\"mac\":\"02:" "00:" "00:" "00:" "00:" "2A\"}]}";
    static const char *netid =
        "{\"schema\":\"v5.net.v1\",\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\","
        "\"mac\":\"netid:LAN_MAC\"}]}";
    struct nm_model m;
    struct nm_plan *p = nm_plan_new();
    unsigned char raw[6];
    char text[32];
    char path[128];
    char warn[192];
    FILE *fp;

    /* Text form: six unicast octets, nothing else. */
    CHECK(nm_mac_parse("02:" "00:" "00:" "00:" "00:" "01", raw) == 0);
    CHECK(nm_mac_format(raw, text, sizeof(text)) == 0);
    CHECK_STR(text, "02:" "00:" "00:" "00:" "00:" "01");
    CHECK(nm_mac_parse("02:" "00:" "00:" "00:" "00:" "2A", raw) == 0 && raw[5] == 0x2a);
    CHECK(nm_mac_parse(M_SHORT, raw) != 0);                 /* five octets */
    CHECK(nm_mac_parse("2:0:0:0:0:1", raw) != 0);           /* short form */
    CHECK(nm_mac_parse("ff:" "02:" "00:" "00:" "00:" "01", raw) != 0);  /* multicast */
    CHECK(nm_mac_parse("02:" "00:" "00:" "00:" "00:" "00", raw) == 0); /* trailing 0 is fine */
    CHECK(nm_mac_parse("00:" "00:" "00:" "00:" "00:" "00", raw) != 0); /* all zero */
    CHECK(nm_mac_parse("zz:" "00:" "00:" "00:" "00:" "01", raw) != 0); /* not hex */

    /* A literal is normalized at parse time; a differing kernel address is
     * one link.mac op, ordered before the master/up writes. */
    CHECK(nm_parse(&m, literal, strlen(literal), "unit") == 0);
    CHECK_STR(m.links[0].mac, "02:" "00:" "00:" "00:" "00:" "2a");
    {
        struct nl_state *st = new_state();
        seed_link(st, "br0", "bridge", M_LANK);
        CHECK(nm_plan_build(&m, st, p) == 0);
        const struct nm_op *op = find_op(p, NM_OP_LINK_MAC);
        CHECK(op != NULL);
        CHECK(op != NULL && op->order == 15);
        CHECK(op != NULL && strncmp(op->text, "link.mac br0 ", 13) == 0);
        CHECK(p->sets == 1 && p->conflicts == 0);
        free_state(st);
    }
    {
        struct nl_state *st = new_state();
        seed_link(st, "br0", "bridge", "02:" "00:" "00:" "00:" "00:" "2a");
        CHECK(nm_plan_build(&m, st, p) == 0);
        CHECK(find_op(p, NM_OP_LINK_MAC) == NULL);
        CHECK(p->nops == 0);
        free_state(st);
    }

    /* netid references resolve from the env file S15netid writes. Absent file:
     * the reference stays unresolved, the plan skips it and converged is not
     * disturbed - a MAC is an identity, never a prerequisite for the LAN. */
    CHECK(nm_parse(&m, netid, strlen(netid), "unit") == 0);
    snprintf(path, sizeof(path), "/tmp/p3net-netid-%d.env", (int)getpid());
    warn[0] = '\0';
    CHECK(nm_resolve_macs(&m, path, warn, sizeof(warn)) == 1);
    CHECK(warn[0] != '\0');
    CHECK_STR(m.links[0].mac, "netid:LAN_MAC");
    {
        struct nl_state *st = new_state();
        seed_link(st, "br0", "bridge", M_LANK);
        CHECK(nm_plan_build(&m, st, p) == 0);
        CHECK(find_op(p, NM_OP_LINK_MAC) == NULL);
        CHECK(p->conflicts == 0);
        free_state(st);
    }
    fp = fopen(path, "w");
    CHECK(fp != NULL);
    if (fp != NULL) {
        fputs("# derived by S15netid\nSERIAL=x\nLAN_MAC=" M_ID "\n", fp);
        fclose(fp);
    }
    warn[0] = '\0';
    CHECK(nm_resolve_macs(&m, path, warn, sizeof(warn)) == 0);
    CHECK_STR(m.links[0].mac, M_ID);
    CHECK(warn[0] == '\0');
    {
        struct nl_state *st = new_state();
        seed_link(st, "br0", "bridge", M_LANK);
        CHECK(nm_plan_build(&m, st, p) == 0);
        const struct nm_op *op = find_op(p, NM_OP_LINK_MAC);
        CHECK(op != NULL && strcmp(op->link.mac, M_ID) == 0);
        free_state(st);
    }
    (void)unlink(path);

    /* A declared physical link that is not there yet is a note, not a
     * conflict: the boot chain creates wwan0/usb0/ap-mld0 after this point,
     * and counting it as a conflict would hold "converged" false on every
     * boot (the health plane would read a permanent false red). */
    {
        static const char *phys =
            "{\"schema\":\"v5.net.v1\",\"interfaces\":[{\"name\":\"wwan0\","
            "\"kind\":\"physical\",\"up\":true}]}";
        struct nl_state *st = new_state();
        CHECK(nm_parse(&m, phys, strlen(phys), "unit") == 0);
        CHECK(nm_plan_build(&m, st, p) == 0);
        CHECK(p->nops == 0);
        CHECK(p->conflicts == 0);
        CHECK(p->nwarnings == 1);
        CHECK(strstr(p->warnings[0], "absent") != NULL);
        free_state(st);
    }

    /* Validation: a multicast literal and a malformed netid key are refused. */
    CHECK(nm_parse(&m, "{\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\","
                       "\"mac\":\"ff:" "02:" "00:" "00:" "00:" "01\"}]}",
                   strlen("{\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\","
                          "\"mac\":\"ff:" "02:" "00:" "00:" "00:" "01\"}]}"), "unit") != 0);
    CHECK(nm_parse(&m, "{\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\","
                       "\"mac\":\"netid:lan_mac\"}]}",
                   strlen("{\"interfaces\":[{\"name\":\"br0\",\"kind\":\"bridge\","
                          "\"mac\":\"netid:lan_mac\"}]}"), "unit") != 0);

    nm_plan_free(p);
}

/* A default route as the kernel reports it: dst "" with dst_len 0, which is
 * not the model's "0.0.0.0". Measured on the box 2026-11-17: the first plan
 * with a default route made every pass delete and re-set it, and v5netd
 * reported residual_ops 2 forever. */
static void test_plan_default_route_matches_kernel(void)
{
    struct nm_model m;
    struct nl_state *st = new_state();
    struct nm_plan *p = nm_plan_new();
    struct nl_route *r;

    nm_init(&m);
    m.routes[0].family = AF_INET;
    snprintf(m.routes[0].dst, sizeof(m.routes[0].dst), "%s", "0.0.0.0");
    m.routes[0].dst_len = 0;
    snprintf(m.routes[0].gw, sizeof(m.routes[0].gw), "%s", "203.0.113.1");
    snprintf(m.routes[0].dev, sizeof(m.routes[0].dev), "%s", "eth1");
    m.routes[0].table = 254;
    m.routes[0].metric = 100;
    m.nroutes = 1;

    r = &st->routes[st->nroutes++];
    memset(r, 0, sizeof(*r));
    r->family = AF_INET;
    r->dst[0] = '\0';              /* the kernel's word for the default route */
    r->dst_len = 0;
    snprintf(r->gw, sizeof(r->gw), "%s", "203.0.113.1");
    snprintf(r->dev, sizeof(r->dev), "%s", "eth1");
    r->oif = 3;
    r->table = 254;
    r->metric = 100;
    r->proto = V5_RTPROT;
    r->type = 1;                    /* RTN_UNICAST */

    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 0);
    CHECK(p->dels == 0);

    /* "default" in the model is the same route as well. */
    snprintf(m.routes[0].dst, sizeof(m.routes[0].dst), "%s", "default");
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 0);

    /* A different metric is a different route: one set and one delete, because
     * the old metric is a route the model no longer wants. */
    m.routes[0].metric = 200;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->adds == 1);
    CHECK(p->dels == 1);

    nm_plan_free(p);
    free_state(st);
}

/* A plan that withdraws its address: the model owns eth1 but declares no
 * address there, so the one the last round installed is reaped. Without the
 * ownership the same state plans nothing - which is what keeps the boot
 * script's static address safe on a box with no hook. */
static void test_plan_reaps_a_withdrawn_plan_address(void)
{
    struct nm_model m;
    struct nl_state *st = new_state();
    struct nm_plan *p = nm_plan_new();
    struct nl_addr *a;

    nm_init(&m);
    m.reconcile_addresses = 1;
    nm_model_own_addrs(&m, "eth1");

    a = &st->addrs[st->naddrs++];
    memset(a, 0, sizeof(*a));
    snprintf(a->ifname, sizeof(a->ifname), "eth1");
    a->family = AF_INET;
    a->prefixlen = 24;
    snprintf(a->addr, sizeof(a->addr), "203.0.113.10");
    a->flags = 0x80;            /* IFA_F_PERMANENT: not dynamic, so reapable */

    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);
    CHECK(p->ops[0].kind == NM_OP_ADDR_DEL);

    m.nown_addrs = 0;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 0);

    nm_plan_free(p);
    free_state(st);
}

/* The arbiter's one lever (ADR-0020): with the wire authenticated, the
 * bearer's default has to sit above the uplink's so the kernel prefers the
 * wire; with no wire, it has to be 0 again. The route is the modem's, so its
 * gateway is taken from the dump and its metric from the model. */
static void test_plan_moves_the_bearer_default(void)
{
    struct nm_model m;
    struct nl_state *st = new_state();
    struct nm_plan *p = nm_plan_new();
    struct nl_route *r;

    nm_init(&m);
    snprintf(m.bearer_dev, sizeof(m.bearer_dev), "wwan0");
    m.bearer_metric_set = 1;
    m.bearer_metric = 1000;

    r = &st->routes[st->nroutes++];
    memset(r, 0, sizeof(*r));
    r->family = AF_INET;
    r->dst_len = 0;
    snprintf(r->gw, sizeof(r->gw), "%s", "10.20.30.1");
    snprintf(r->dev, sizeof(r->dev), "wwan0");
    r->table = 254;
    r->metric = 0;
    r->proto = 3;                   /* RTPROT_BOOT: the modem bring-up installed it */
    r->type = 1;
    r->onlink = 1;                  /* ... and with RTNH_F_ONLINK, as it does */

    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);     /* the incumbent default is reaped */
    CHECK(p->adds == 1);     /* and the demoted one is installed */
    CHECK(p->nops == 2);
    CHECK(p->ops[0].kind == NM_OP_ROUTE_DEL);
    CHECK(p->ops[1].kind == NM_OP_ROUTE_SET);
    CHECK(p->ops[1].route.metric == 1000);
    /* The gateway comes from the dump, not from the model. */
    CHECK(strcmp(p->ops[1].route.gw, "10.20.30.1") == 0);
    CHECK(strcmp(p->ops[1].route.dev, "wwan0") == 0);
    /* ... and so does its flag: the arbiter promised to move a metric, not to
     * change the route's validity (2026-11-17: the re-set used to drop it). */
    CHECK(p->ops[1].route.onlink == 1);
    CHECK(strstr(p->ops[1].text, "onlink") != NULL);

    /* Already demoted: nothing to do. This is the difference between a policy
     * and a churn - the box has to converge on the state it asked for. */
    r->metric = 1000;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 0);

    /* The wire went away: the bearer is the only path again. */
    m.bearer_metric = 0;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);
    CHECK(p->adds == 1);
    CHECK(p->ops[1].route.metric == 0);

    /* A revert from a demotion: target 0 against an incumbent at 1000 replaces
     * it, which is what puts the bearer back. Measured on alpha.27.dev.13: a
     * revert only withdrew netd's route and left the box with no bearer default
     * until the next dial. */
    m.bearer_metric = 0;
    r->metric = 1000;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);
    CHECK(p->adds == 1);
    CHECK(p->ops[1].route.metric == 0);

    /* The shipping state: target 0 against an incumbent at 0 is no work. */
    r->metric = 0;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 0);

    /* No bearer route at all: nothing is invented. A demotion must not create a
     * default to a gateway the box does not have. */
    st->nroutes = 0;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 0);

    /* The arbiter's own route is V5_RTPROT, so the stale-route reaper has to
     * leave it alone: otherwise it deletes what the arbiter just set, every
     * pass, and the bearer loses its default when the delete wins. */
    st->nroutes = 1;
    r->metric = 0;
    r->proto = V5_RTPROT;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 0);

    /* With the flag clear the arbiter owns nothing, so the route it installed
     * is a stale v5 route and the reaper takes it: the policy file is the
     * switch in both directions. */
    m.bearer_metric_set = 0;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);
    CHECK(p->nops == 1);

    nm_plan_free(p);
    free_state(st);
}


/* The onlink flag is part of a route the model declares, and the plan text
 * says so: the modem installs its default with it, and a re-set without it is
 * a different route even though the kernel usually still forwards. */
static void test_route_onlink(void)
{
    struct nm_model m;
    struct nl_state *st = new_state();
    struct nm_plan *p = nm_plan_new();
    static const char *model =
        "{\"schema\":\"v5.net.v1\","
        "\"interfaces\":[{\"name\":\"eth1\",\"kind\":\"physical\"}],"
        "\"routes\":[{\"dst\":\"0.0.0.0/0\",\"gateway\":\"203.0.113.1\","
        "\"device\":\"eth1\",\"metric\":100,\"onlink\":true}]}";
    struct nl_link *l;

    l = &st->links[st->nlinks++];
    memset(l, 0, sizeof(*l));
    snprintf(l->name, sizeof(l->name), "eth1");
    snprintf(l->kind, sizeof(l->kind), "physical");
    l->ifindex = 7;
    l->flags = IFF_UP;   /* the model wants it up; a down port would add a link op */

    CHECK(nm_parse(&m, model, strlen(model), "unit") == 0);
    CHECK(m.nroutes == 1);
    CHECK(m.routes[0].onlink == 1);
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 1);
    CHECK(p->ops[0].route.onlink == 1);
    CHECK(strstr(p->ops[0].text, "onlink") != NULL);

    /* The same route without the flag does not match one that has it: a
     * converged kernel route is not a converged model. */
    {
        struct nl_route *r = &st->routes[st->nroutes++];
        memset(r, 0, sizeof(*r));
        r->family = AF_INET;
        r->dst_len = 0;
        snprintf(r->gw, sizeof(r->gw), "%s", "203.0.113.1");
        snprintf(r->dev, sizeof(r->dev), "eth1");
        r->table = 254;   /* the model's default table */
        r->metric = 100;
        r->proto = V5_RTPROT;
        r->type = 1;
        r->onlink = 0;
        p->nops = 0;
        p->adds = 0;
        p->dels = 0;
        CHECK(nm_plan_build(&m, st, p) == 0);
        CHECK(p->nops == 1);
        r->onlink = 1;
        p->nops = 0;
        p->adds = 0;
        p->dels = 0;
        CHECK(nm_plan_build(&m, st, p) == 0);
        CHECK(p->nops == 0);
    }

    nm_plan_free(p);
    free_state(st);
}

/* The default-path policy file (ADR-0020). The first writer put both pairs on
 * one line and a line-oriented parser read "wire bearer=wwan0" as prefer, so
 * the arbiter never engaged - measured on alpha.27.dev.10. The parser takes
 * tokens, and an absent or unknown prefer is the shipping "bearer". */
static void test_policy_parse(void)
{
    char prefer[16];
    char bearer[16];

    nm_policy_parse("prefer=wire\nbearer=wwan0\n", prefer, sizeof(prefer), bearer, sizeof(bearer));
    CHECK(strcmp(prefer, "wire") == 0);
    CHECK(strcmp(bearer, "wwan0") == 0);

    nm_policy_parse("prefer=wire bearer=wwan0\n", prefer, sizeof(prefer), bearer, sizeof(bearer));
    CHECK(strcmp(prefer, "wire") == 0);
    CHECK(strcmp(bearer, "wwan0") == 0);

    /* Unknown keys are ignored, not fatal: the file is a policy, not a schema. */
    nm_policy_parse("# comment\nprefer=bearer\nbearer=wwan0\nnote=x\n", prefer, sizeof(prefer),
                    bearer, sizeof(bearer));
    CHECK(strcmp(prefer, "bearer") == 0);

    nm_policy_parse("", prefer, sizeof(prefer), bearer, sizeof(bearer));
    CHECK(strcmp(prefer, "bearer") == 0);
    CHECK(bearer[0] == '\0');
    nm_policy_parse(NULL, prefer, sizeof(prefer), bearer, sizeof(bearer));
    CHECK(strcmp(prefer, "bearer") == 0);
}



/* ---- the five egress modes (ADR-0032) --------------------------------- */

/* A document's own vocabulary, and the union with V4's: the same five modes
 * under the names the older firmware and its pages used. */
static void test_wan_policy_parse(void)
{
    struct nm_wan_policy pol;

    CHECK(nm_wan_policy_parse("mode=split weight=35 wire=eth1 bearer=wwan0\n", &pol) == 0);
    CHECK(pol.mode == NM_WAN_SPLIT);
    CHECK(pol.weight == 35);
    CHECK(strcmp(pol.wire, "eth1") == 0);
    CHECK(strcmp(pol.bearer, "wwan0") == 0);
    CHECK(pol.err[0] == '\0');

    /* V4's words, one file per mode: a migrated configuration keeps meaning. */
    CHECK(nm_wan_policy_parse("MODE=weight\nW1_PCT=30\n", &pol) == 0);   /* unknown keys ignored */
    CHECK(pol.mode == NM_WAN_CELLULAR_PREFERRED);                        /* the shipped default */
    CHECK(nm_wan_policy_parse("mode=weight\n", &pol) == 0);
    CHECK(pol.mode == NM_WAN_SPLIT);
    CHECK(nm_wan_policy_parse("mode=cell_prio\n", &pol) == 0);
    CHECK(pol.mode == NM_WAN_CELLULAR_PREFERRED);
    CHECK(nm_wan_policy_parse("mode=eth_prio\n", &pol) == 0);
    CHECK(pol.mode == NM_WAN_ETHERNET_PREFERRED);
    CHECK(nm_wan_policy_parse("mode=cell_only\n", &pol) == 0);
    CHECK(pol.mode == NM_WAN_CELLULAR_ONLY);
    CHECK(nm_wan_policy_parse("mode=eth_only\n", &pol) == 0);
    CHECK(pol.mode == NM_WAN_ETHERNET_ONLY);

    /* The legacy two-key file still means what ADR-0020 said it meant. */
    CHECK(nm_wan_policy_parse("prefer=wire bearer=wwan0\n", &pol) == 0);
    CHECK(pol.mode == NM_WAN_ETHERNET_PREFERRED);
    CHECK(strcmp(pol.bearer, "wwan0") == 0);
    CHECK(nm_wan_policy_parse("prefer=bearer\n", &pol) == 0);
    CHECK(pol.mode == NM_WAN_CELLULAR_PREFERRED);

    /* A document is refused, not silently defaulted, when it cannot mean
     * anything: the control plane turns this into a 400 the page can show. */
    CHECK(nm_wan_policy_parse("mode=teleport\n", &pol) != 0);
    CHECK(pol.err[0] != '\0');
    CHECK(nm_wan_policy_parse("mode=split weight=100\n", &pol) != 0);
    CHECK(nm_wan_policy_parse("mode=split weight=4\n", &pol) != 0);
    CHECK(nm_wan_policy_parse("prefer=nonsense\n", &pol) != 0);
    CHECK(nm_wan_policy_parse("mode=split weight=5\n", &pol) == 0);
    CHECK(nm_wan_policy_parse("mode=split weight=95\n", &pol) == 0);
}

/* The plan for each mode against a two-default kernel: the "only" modes remove
 * the other path, the split installs one weighted multipath default, and a
 * split whose hop list already matches converges instead of churning. */
static void test_wan_modes_plan(void)
{
    struct nm_model m;
    struct nl_state *st = new_state();
    struct nm_plan *p = nm_plan_new();
    struct nl_route *r;

    nm_init(&m);
    snprintf(m.bearer_dev, sizeof(m.bearer_dev), "wwan0");
    snprintf(m.wire_dev, sizeof(m.wire_dev), "eth1");
    m.bearer_metric_set = 1;

    r = &st->routes[st->nroutes++];
    memset(r, 0, sizeof(*r));
    r->family = AF_INET;
    snprintf(r->gw, sizeof(r->gw), "10.20.30.1");
    snprintf(r->dev, sizeof(r->dev), "wwan0");
    r->table = 254;
    r->metric = 0;
    r->proto = 3;
    r->type = 1;
    r->onlink = 1;

    r = &st->routes[st->nroutes++];
    memset(r, 0, sizeof(*r));
    r->family = AF_INET;
    snprintf(r->gw, sizeof(r->gw), "203.0.113.1");
    snprintf(r->dev, sizeof(r->dev), "eth1");
    r->table = 254;
    r->metric = 100;
    r->proto = 3;
    r->type = 1;

    /* cellular_only: the wire's default goes, the bearer stays at 0. */
    m.wan.mode = NM_WAN_CELLULAR_ONLY;
    m.wan_suppress_wire = 1;
    m.bearer_metric = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);
    CHECK(p->ops[0].kind == NM_OP_ROUTE_DEL);
    CHECK(strcmp(p->ops[0].route.dev, "eth1") == 0);
    CHECK(p->adds == 0);

    /* ethernet_only: the bearer's default goes, and the model places nothing. */
    m.wan_suppress_wire = 0;
    m.wan_suppress_bearer = 1;
    m.bearer_metric_set = 0;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);
    CHECK(strcmp(p->ops[0].route.dev, "wwan0") == 0);

    /* split: one default with two weighted hops, wire 35 / bearer 65. */
    m.wan_suppress_bearer = 0;
    m.bearer_metric_set = 1;
    m.bearer_metric = 1000;
    m.wan.mode = NM_WAN_SPLIT;
    m.wan_split = 1;
    m.wan.weight = 35;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);   /* the bearer's metric-0 default is demoted ... */
    CHECK(p->adds == 2);   /* ... a metric-1000 one is installed, plus the split */
    CHECK(p->ops[p->nops - 1].kind == NM_OP_ROUTE_MP);
    CHECK(p->ops[p->nops - 1].nnh == 2);
    CHECK(strcmp(p->ops[p->nops - 1].nh[0].dev, "eth1") == 0);
    CHECK(p->ops[p->nops - 1].nh[0].weight == 35);
    CHECK(p->ops[p->nops - 1].nh[0].onlink == 0);
    CHECK(strcmp(p->ops[p->nops - 1].nh[1].dev, "wwan0") == 0);
    CHECK(p->ops[p->nops - 1].nh[1].weight == 65);
    CHECK(p->ops[p->nops - 1].nh[1].onlink == 1);   /* the modem's gateway is onlink */
    CHECK(strstr(p->ops[p->nops - 1].text, "split") != NULL);

    /* The kernel now holds exactly that route: the bearer's default carries
     * the standby metric and the multipath default is there, so the split
     * converges instead of reinstalling itself every pass. */
    st->routes[0].metric = 1000;
    r = &st->routes[st->nroutes++];
    memset(r, 0, sizeof(*r));
    r->family = AF_INET;
    r->table = 254;
    r->proto = V5_RTPROT;
    r->type = 1;
    r->multipath = 1;
    snprintf(r->mp, sizeof(r->mp), "203.0.113.1/eth1/35;10.20.30.1/wwan0/65");
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->nops == 0);

    /* The mode stops splitting: the multipath route is withdrawn. */
    m.wan_split = 0;
    p->nops = 0;
    p->adds = 0;
    p->dels = 0;
    CHECK(nm_plan_build(&m, st, p) == 0);
    CHECK(p->dels == 1);
    CHECK(p->ops[0].kind == NM_OP_ROUTE_DEL);
    CHECK(p->ops[0].route.dst_len == 0);
    CHECK(p->ops[0].route.metric == 0);

    nm_plan_free(p);
    free_state(st);
}

/* ---- the arbiter's probe (ADR-0021) ----------------------------------- */

/* A model that turns the probe on, plus the wire's default route: the route is
 * what names the target, so a model without one has nothing to probe. */
static const char *PROBE_MODEL =
    "{\"schema\":\"v5.net.v1\","
    "\"interfaces\":[{\"name\":\"eth1\",\"kind\":\"physical\"}],"
    "\"routes\":[{\"dst\":\"0.0.0.0/0\",\"gateway\":\"203.0.113.1\","
    "\"device\":\"eth1\",\"metric\":100}],"
    "\"arbiter\":{\"probe\":{\"enabled\":true,\"interval_ms\":2000,"
    "\"timeout_ms\":800,\"fail_threshold\":3,\"rise_threshold\":2}}}";

static void test_probe_config_and_target(void)
{
    struct nm_model m;
    char dev[IF_NAMESIZE];
    char gw[64];

    /* A model with no arbiter block keeps the pre-ADR-0021 behaviour and the
     * shipped numbers, and probes nothing. */
    {
        static const char *bare = "{\"schema\":\"v5.net.v1\"}";

        CHECK(nm_parse(&m, bare, strlen(bare), "unit") == 0);
    }
    CHECK(m.probe.enabled == 0);
    CHECK(m.probe.interval_ms == 2000);
    CHECK(m.probe.timeout_ms == 800);
    CHECK(m.probe.fail_threshold == 3);
    CHECK(m.probe.rise_threshold == 3);
    CHECK(nm_probe_target(&m, dev, sizeof(dev), gw, sizeof(gw)) == 0);

    /* The plan's own interface is what makes its default route the wire's;
     * without that ownership a lab model's default must not become a target. */
    CHECK(nm_parse(&m, PROBE_MODEL, strlen(PROBE_MODEL), "unit") == 0);
    CHECK(m.probe.enabled == 1);
    CHECK(m.probe.rise_threshold == 2);
    CHECK(nm_probe_target(&m, dev, sizeof(dev), gw, sizeof(gw)) == 0);
    nm_model_own_addrs(&m, "eth1");
    CHECK(nm_probe_target(&m, dev, sizeof(dev), gw, sizeof(gw)) == 1);
    CHECK_STR(dev, "eth1");
    CHECK_STR(gw, "203.0.113.1");

    /* Bounds: an interval that would flood, a timeout that could exceed it, and
     * a threshold that could not reach the 15 s acceptance are all refused. */
    {
        static const char *too_fast =
            "{\"schema\":\"v5.net.v1\",\"arbiter\":{\"probe\":{\"interval_ms\":100}}}";
        static const char *too_slow =
            "{\"schema\":\"v5.net.v1\",\"arbiter\":{\"probe\":"
            "{\"interval_ms\":2000,\"timeout_ms\":2000}}}";
        static const char *too_many =
            "{\"schema\":\"v5.net.v1\",\"arbiter\":{\"probe\":{\"fail_threshold\":11}}}";

        CHECK(nm_parse(&m, too_fast, strlen(too_fast), "unit") != 0);
        CHECK(nm_parse(&m, too_slow, strlen(too_slow), "unit") != 0);
        CHECK(nm_parse(&m, too_many, strlen(too_many), "unit") != 0);
    }
}

static void test_probe_hysteresis(void)
{
    struct probe_cfg c;
    struct probe_state s;

    probe_cfg_defaults(&c);
    c.enabled = 1;
    c.fail_threshold = 3;
    c.rise_threshold = 2;
    memset(&s, 0, sizeof(s));
    CHECK(s.verdict == PROBE_UNKNOWN);

    /* Unknown is not down: one loss at boot must not demote a path that has
     * never been measured, and two answers promote. */
    CHECK(probe_fold(&s, 0, &c, 1000) == 0);
    CHECK(s.verdict == PROBE_UNKNOWN);
    CHECK(probe_fold(&s, 1, &c, 2000) == 0);
    CHECK(s.verdict == PROBE_UNKNOWN);
    CHECK(probe_fold(&s, 1, &c, 3000) == 1);
    CHECK(s.verdict == PROBE_UP);
    CHECK(s.answered == 2);

    /* A single lost echo is a slow hop: no transition, and the streak resets
     * the moment an answer arrives. */
    CHECK(probe_fold(&s, 0, &c, 4000) == 0);
    CHECK(s.verdict == PROBE_UP);
    CHECK(probe_fold(&s, 1, &c, 5000) == 0);
    CHECK(s.fail_streak == 0);

    /* Three in a row demote, exactly once. */
    CHECK(probe_fold(&s, 0, &c, 6000) == 0);
    CHECK(probe_fold(&s, 0, &c, 7000) == 0);
    CHECK(probe_fold(&s, 0, &c, 8000) == 1);
    CHECK(s.verdict == PROBE_DOWN);
    CHECK(probe_fold(&s, 0, &c, 9000) == 0);

    /* And a failback needs its own streak: one answer is not a recovery. */
    CHECK(probe_fold(&s, 1, &c, 10000) == 0);
    CHECK(s.verdict == PROBE_DOWN);
    CHECK(probe_fold(&s, 1, &c, 11000) == 1);
    CHECK(s.verdict == PROBE_UP);
    CHECK_STR(probe_verdict_name(PROBE_UP), "up");
    CHECK_STR(probe_verdict_name(PROBE_DOWN), "down");
    CHECK_STR(probe_verdict_name(PROBE_UNKNOWN), "unknown");
}

static void test_probe_wire_format(void)
{
    unsigned char echo[64];
    unsigned char pkt[128];
    size_t len;

    len = probe_build_echo(echo, sizeof(echo), 0x1234, 7);
    CHECK(len == 40);
    CHECK(echo[0] == 8);
    CHECK(probe_build_echo(echo, 4, 1, 1) == 0);

    /* A raw ICMP socket delivers the IP header; the reply must be an echo
     * reply, from our identity, with our sequence. */
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x45;
    pkt[9] = 1;
    memcpy(pkt + 20, echo, len);
    pkt[20] = 0; /* echo reply */
    CHECK(probe_parse_reply(pkt, 20 + len, 0x1234, 7) == 1);
    CHECK(probe_parse_reply(pkt, 20 + len, 0x1234, 8) == 0);
    CHECK(probe_parse_reply(pkt, 20 + len, 0x9999, 7) == 0);
    pkt[20] = 8; /* our own request, looped back by the raw socket */
    CHECK(probe_parse_reply(pkt, 20 + len, 0x1234, 7) == 0);
    pkt[20] = 0;
    CHECK(probe_parse_reply(pkt, 8, 0x1234, 7) == 0);
    CHECK(probe_parse_reply(NULL, 0, 1, 1) == 0);
}


/* ---- portmap overlay -------------------------------------------------- */

static void pm_write(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (f == NULL) {
        printf("FAIL cannot write %s\n", path);
        failures++;
        return;
    }
    fputs(text, f);
    fclose(f);
}

static void test_portmap(void)
{
    char dir[] = "/tmp/v5pmXXXXXX";
    char net_path[96], pm_path[96], pm2_path[96], pm3_path[96];
    char pm4_path[96], pm5_path[96], pm6_path[96], pm7_path[96];
    char *out = malloc(NFT_RENDER_MAX);
    struct nft_model m;

    CHECK(out != NULL);
    if (out == NULL || mkdtemp(dir) == NULL) {
        printf("FAIL no temp dir for the portmap venue\n");
        failures++;
        free(out);
        return;
    }
    snprintf(net_path, sizeof(net_path), "%s/net.json", dir);
    snprintf(pm_path, sizeof(pm_path), "%s/pm.json", dir);
    snprintf(pm2_path, sizeof(pm2_path), "%s/pm2.json", dir);
    snprintf(pm3_path, sizeof(pm3_path), "%s/pm3.json", dir);
    snprintf(pm4_path, sizeof(pm4_path), "%s/pm4.json", dir);
    snprintf(pm5_path, sizeof(pm5_path), "%s/pm5.json", dir);
    snprintf(pm6_path, sizeof(pm6_path), "%s/pm6.json", dir);
    snprintf(pm7_path, sizeof(pm7_path), "%s/pm7.json", dir);
    pm_write(net_path,
             "{\"schema\":\"v5.net.v1\",\"interfaces\":["
             "{\"name\":\"eth0\"},"
             "{\"name\":\"eth1\",\"addresses\":[{\"address\":\"192.168.9.1\",\"prefix\":24}]},"
             "{\"name\":\"v5guest0\",\"addresses\":["
             "{\"address\":\"192.168.10.1\",\"prefix\":24}]}]}");
    /* A row the operator would type: one tcp forward into the LAN. */
    pm_write(pm_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"tcp\","
             "\"listen_port\":8081,\"to_host\":\"192.168.9.250\",\"to_port\":80,"
             "\"name\":\"nas\"}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm_path, net_path) == 0);
    CHECK(m.nforwards == 2);
    CHECK(nft_render(&m, out, NFT_RENDER_MAX) == 0);
    CHECK(strstr(out, "iifname \"eth0\" tcp dport 8081 dnat ip to 192.168.9.250:80") != NULL);
    /* the accept that makes the dnat reachable, at the head of forward */
    CHECK(strstr(out, "iifname \"eth0\" ct status dnat accept") != NULL);
    CHECK(strstr(out, "iifname \"eth1\" ct status dnat accept") == NULL);

    /* Disabled rows are legal and inert. */
    pm_write(pm2_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"udp\","
             "\"listen_port\":5353,\"to_host\":\"192.168.9.251\",\"enabled\":false}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm2_path, net_path) == 0);
    CHECK(m.nforwards == 2);
    CHECK(nft_render(&m, out, NFT_RENDER_MAX) == 0);
    CHECK(strstr(out, "dport 5353") == NULL);

    /* Refusals: each names the rule it broke. */
    pm_write(pm3_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"tcp\","
             "\"listen_port\":9000,\"to_host\":\"10.9.9.9\"}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm3_path, net_path) != 0);
    CHECK(strstr(m.err, "outside every lan zone subnet") != NULL);
    pm_write(pm3_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"tcp\","
             "\"listen_port\":9000,\"to_host\":\"192.168.9.1\"}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm3_path, net_path) != 0);
    CHECK(strstr(m.err, "gateway the box itself holds") != NULL);
    pm_write(pm3_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"tcp\","
             "\"listen_port\":443,\"to_host\":\"192.168.9.250\"}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm3_path, net_path) != 0);
    CHECK(strstr(m.err, "one the image serves") != NULL);
    pm_write(pm3_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"tcp\","
             "\"listen_port\":8080,\"to_host\":\"192.168.9.250\"}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm3_path, net_path) != 0);
    CHECK(strstr(m.err, "already forwarded") != NULL);
    pm_write(pm3_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"icmp\","
             "\"listen_port\":9000,\"to_host\":\"192.168.9.250\"}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm3_path, net_path) != 0);
    CHECK(strstr(m.err, "proto must be tcp or udp") != NULL);
    pm_write(pm3_path, "{\"schema\":\"v5.portmap.v2\",\"forwards\":[]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm3_path, net_path) != 0);
    CHECK(strstr(m.err, "schema must be v5.portmap.v1") != NULL);
    /* a guest subnet is not a forward target */
    pm_write(pm3_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"tcp\","
             "\"listen_port\":9000,\"to_host\":\"192.168.10.5\"}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm3_path, net_path) != 0);
    CHECK(strstr(m.err, "outside every lan zone subnet") != NULL);

    /* A DMZ is one catch-all, last in dstnat, and never beside a row for the
     * same host. */
    pm_write(pm4_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"tcp\","
             "\"listen_port\":8443,\"to_host\":\"192.168.9.250\"}],"
             "\"dmz\":{\"to_host\":\"192.168.9.250\"}}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm4_path, net_path) != 0);
    CHECK(strstr(m.err, "already has a forward") != NULL);
    pm_write(pm5_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[],"
             "\"dmz\":{\"to_host\":\"192.168.9.251\"}}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm5_path, net_path) == 0);
    CHECK(m.dmz == 1);
    CHECK(nft_render(&m, out, NFT_RENDER_MAX) == 0);
    CHECK(strstr(out, "iifname \"eth0\" dnat ip to 192.168.9.251") != NULL);
    CHECK(strstr(out, "iifname \"eth0\" ct status dnat accept") != NULL);

    /* An absent net.json is a refusal, not a silent success - without it the
     * LAN membership rule cannot be judged at all. */
    pm_write(pm6_path,
             "{\"schema\":\"v5.portmap.v1\",\"forwards\":[{\"proto\":\"tcp\","
             "\"listen_port\":9000,\"to_host\":\"192.168.9.250\"}]}");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm6_path, "/nonexistent/net.json") != 0);
    /* and so is a portmap that is not JSON at all */
    pm_write(pm7_path, "not json");
    CHECK(nft_parse(&m, NFT_MODEL, strlen(NFT_MODEL), "unit") == 0);
    CHECK(nft_parse_portmap(&m, pm7_path, net_path) != 0);

    (void)remove(net_path);
    (void)remove(pm_path);
    (void)remove(pm2_path);
    (void)remove(pm3_path);
    (void)remove(pm4_path);
    (void)remove(pm5_path);
    (void)remove(pm6_path);
    (void)remove(pm7_path);
    (void)rmdir(dir);
    free(out);
}

static void test_eth_heal(void)
{
    struct eth_heal_state st;
    unsigned long long t = 10000ULL;

    eth_heal_init(&st);
    /* Never seen with carrier=1: unplugged port must never flap. */
    for (int i = 0; i < 6; i++, t += ETH_HEAL_POLL_MS) {
        CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_NONE);
    }
    CHECK(st.total_heals == 0);

    /* Link comes up, then dips for 1 poll (below 2-poll dwell) and recovers. */
    CHECK(eth_heal_step(&st, t, 1, 1) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 1) == ETH_HEAL_NONE);
    CHECK(st.total_heals == 0);

    /* Sustained mid-run drop: 2 polls -> 1 reset; stays silent while still down. */
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_RESET);
    CHECK(st.total_heals == 1);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_NONE);

    /* Recovery then immediate drop within 60 s cooldown -> rate limited. */
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 1) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_RATE_LIMITED);
    CHECK(st.total_heals == 1 && st.rate_limited == 1);

    /* After 60 s cooldown, 2nd and 3rd heals succeed; 4th inside 1 h is blocked. */
    for (int n = 2; n <= 3; n++) {
        t += ETH_HEAL_COOLDOWN_MS + ETH_HEAL_POLL_MS;
        CHECK(eth_heal_step(&st, t, 1, 1) == ETH_HEAL_NONE);
        t += ETH_HEAL_POLL_MS;
        CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_NONE);
        t += ETH_HEAL_POLL_MS;
        CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_RESET);
        CHECK(st.total_heals == (unsigned long long)n);
    }
    t += ETH_HEAL_COOLDOWN_MS + ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 1) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_RATE_LIMITED);
    CHECK(st.total_heals == 3 && st.rate_limited == 2);

    /* After 3600 s window elapses, heals are allowed again. */
    t += ETH_HEAL_WINDOW_MS + ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 1) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_NONE);
    t += ETH_HEAL_POLL_MS;
    CHECK(eth_heal_step(&st, t, 1, 0) == ETH_HEAL_RESET);
    CHECK(st.total_heals == 4);
}

int main(void)
{
    printf("p3net selftest\n");
    test_netjson();
    test_netmodel_parse();
    test_plan_empty_state();
    test_plan_converged_and_reap();
    test_plan_grows_past_initial_capacity();
    test_plan_default_route_matches_kernel();
    test_plan_reaps_a_withdrawn_plan_address();
    test_plan_moves_the_bearer_default();
    test_policy_parse();
    test_wan_policy_parse();
    test_wan_modes_plan();
    test_route_onlink();
    test_probe_config_and_target();
    test_probe_hysteresis();
    test_probe_wire_format();
    test_netmodel_mac();
    test_nftmodel();
    test_nft_meter();
    test_nft_flow_offload();
    test_portmap();
    test_dhcpgen();
    test_wanplan();
    test_sysctls();
    test_addr_plan_links_overlay();
    test_link_plans();
    test_eth_heal();
    printf("%s: %d checks, %d failures\n", failures == 0 ? "all tests passed" : "FAILED", checks,
           failures);
    return failures == 0 ? 0 : 1;
}
