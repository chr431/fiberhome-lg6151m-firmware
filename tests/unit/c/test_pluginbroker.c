/* Host unit test for the plugin broker's pure half: every rule of the plugin
 * design's section 9 that is judged before a socket is made - for HTTP
 * (9.1), the URL, the destination, the resolver's answer, the request the
 * plugin wrote and the answer the far end sent, each refusal with the reason
 * it is refused by; for EAPOL (9.3), the frame the runner builds and the frame
 * from the wire that it judges.
 *
 * What is pinned here is behaviour: an address inside the guest bridge's
 * subnet is refused while the same address outside it is not, a name's answer
 * is read once and through its CNAMEs, a chunked body is decoded and a
 * malformed one refused, a redirect comes back with its Location, a frame's
 * header is the runner's whatever the plugin wrote, and a frame to another
 * address is not passed. The half that speaks is the network suite's, against
 * a network of the venue's own.
 * Original code, MIT.
 */
#include "pluginbroker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netjson.h"

static int failures;
static int checks;

#define CHECK(cond, name)                                 \
    do {                                                  \
        checks++;                                         \
        if (cond) {                                       \
            printf("ok   %s\n", name);                    \
        } else {                                          \
            printf("FAIL %s (line %d)\n", name, __LINE__); \
            failures++;                                   \
        }                                                 \
    } while (0)

static char why[BROKER_WHY_MAX];
static char code[32];
static struct broker_url u;
static struct broker_net net;
static struct broker_dns_answer ans;

/* ---- helpers ------------------------------------------------------------ */

#define ADDR(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

/* A venue's network: the link eth1 with 203.0.113.10/24 and its gateway, the
 * box's own addresses, and a model like net.json's. */
static const char *const MODEL = "{\"schema\":\"v5.net.v1\",\"interfaces\":["
                                 "{\"name\":\"lo\",\"kind\":\"physical\",\"up\":true},"
                                 "{\"name\":\"br-lan\",\"kind\":\"bridge\",\"addresses\":["
                                 "{\"address\":\"192.168.9.1\",\"prefix\":24},"
                                 "{\"address\":\"fd00:9::1\",\"prefix\":64}]},"
                                 "{\"name\":\"br-guest\",\"kind\":\"bridge\",\"addresses\":["
                                 "{\"address\":\"192.168.10.1\",\"prefix\":24}]},"
                                 "{\"name\":\"eth1\",\"kind\":\"physical\",\"up\":true}]}";

static void venue(void)
{
    char err[128];

    broker_net_init(&net, "eth1");
    broker_net_link(&net, "203.0.113.10", 24, "203.0.113.1");
    (void)broker_net_add_resolver(&net, "203.0.113.53");
    (void)broker_net_add_resolver(&net, "fd00:9::53");   /* not IPv4: not a resolver of this version */
    (void)broker_net_add_own(&net, "192.168.9.1", "br-lan");
    (void)broker_net_add_own(&net, "192.168.10.1", "br-guest");
    (void)broker_net_add_own(&net, "169.254.9.1", "usb0");
    (void)broker_net_add_own(&net, "fd00:9::1", "br-lan");
    (void)broker_net_add_subnet(&net, "10.0.0.0/8", "the bearer's", err, sizeof(err));
    if (broker_net_add_model(&net, MODEL, strlen(MODEL), err, sizeof(err)) != 0) {
        printf("FAIL the venue's model was not read: %s\n", err);
        failures++;
    }
}

/* ---- rule 2 and 4: the URL ------------------------------------------------ */

#define URL_BAD(text, needle, name)                                                 \
    do {                                                                            \
        int rc_ = broker_url_parse(text, &u, why, sizeof(why));                     \
        checks++;                                                                   \
        if (rc_ != 0 && strstr(why, needle) != NULL) {                              \
            printf("ok   %s\n", name);                                              \
        } else {                                                                    \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, why);     \
            failures++;                                                             \
        }                                                                           \
    } while (0)

/* ---- rule 3: the destination ----------------------------------------------- */

static int refused(const char *text)
{
    if (broker_url_parse(text, &u, why, sizeof(why)) != 0) {
        return 99;
    }
    return broker_address_check(&net, u.literal, why, sizeof(why));
}

#define ADDR_BAD(text, needle, name)                                                 \
    do {                                                                             \
        int rc_ = refused("http://" text "/");                                       \
        checks++;                                                                    \
        if (rc_ != 0 && rc_ != 99 && strstr(why, needle) != NULL) {                  \
            printf("ok   %s\n", name);                                               \
        } else {                                                                     \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, why);      \
            failures++;                                                              \
        }                                                                            \
    } while (0)

/* ---- a DNS message under construction ---------------------------------------- */

struct dnsmsg {
    unsigned char b[2048];
    size_t n;
};

static void d8(struct dnsmsg *m, unsigned v)
{
    m->b[m->n++] = (unsigned char)v;
}

static void d16(struct dnsmsg *m, unsigned v)
{
    d8(m, v >> 8);
    d8(m, v);
}

static void d32(struct dnsmsg *m, uint32_t v)
{
    d16(m, v >> 16);
    d16(m, v & 0xffffu);
}

/* A name as labels. "@NNN" is a pointer to offset NNN of the message. */
static void dname(struct dnsmsg *m, const char *name)
{
    const char *p = name;

    if (*p == '@') {
        d16(m, 0xc000u | (unsigned)atoi(p + 1));
        return;
    }
    while (*p != '\0') {
        const char *dot = strchr(p, '.');
        size_t l = dot != NULL ? (size_t)(dot - p) : strlen(p);
        size_t i;

        d8(m, (unsigned)l);
        for (i = 0; i < l; i++) {
            d8(m, (unsigned char)p[i]);
        }
        p += l;
        if (dot != NULL) {
            p++;
        }
    }
    d8(m, 0);
}

/* The head and the one question; `an` is the count of answers promised. */
static void dns_head(struct dnsmsg *m, unsigned id, unsigned flags, const char *qname, unsigned an)
{
    m->n = 0;
    d16(m, id);
    d16(m, flags);
    d16(m, 1);
    d16(m, an);
    d16(m, 0);
    d16(m, 0);
    dname(m, qname);
    d16(m, 1);
    d16(m, 1);
}

static void dns_record(struct dnsmsg *m, const char *owner, unsigned type,
                       const unsigned char *rdata, unsigned rdlen)
{
    dname(m, owner);
    d16(m, type);
    d16(m, 1);
    d32(m, 60);
    d16(m, rdlen);
    memcpy(m->b + m->n, rdata, rdlen);
    m->n += rdlen;
}

#define QR 0x8000u
#define TC 0x0200u

static void a_record(struct dnsmsg *m, const char *owner, uint32_t addr)
{
    unsigned char r[4] = { (unsigned char)(addr >> 24), (unsigned char)(addr >> 16),
                           (unsigned char)(addr >> 8), (unsigned char)addr };

    dns_record(m, owner, 1, r, 4);
}

static void cname_record(struct dnsmsg *m, const char *owner, const char *target)
{
    struct dnsmsg t;

    t.n = 0;
    dname(&t, target);
    dns_record(m, owner, 5, t.b, (unsigned)t.n);
}

/* An AAAA record: `v6` is the first ten zero bytes or a prefix of its own. */
static void aaaa_record(struct dnsmsg *m, const char *owner, const unsigned char *v6)
{
    dns_record(m, owner, 28, v6, 16);
}

/* ::ffff:a.b.c.d */
static void mapped_record(struct dnsmsg *m, const char *owner, uint32_t addr)
{
    unsigned char r[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };

    r[12] = (unsigned char)(addr >> 24);
    r[13] = (unsigned char)(addr >> 16);
    r[14] = (unsigned char)(addr >> 8);
    r[15] = (unsigned char)addr;
    dns_record(m, owner, 28, r, 16);
}

static int dns_read(struct dnsmsg *m)
{
    return broker_dns_parse(m->b, m->n, 0x1234u, "portal.example.com", &ans, why, sizeof(why));
}

#define DNS_BAD(needle, name)                                                     \
    do {                                                                          \
        int rc_ = dns_read(&msg);                                                 \
        checks++;                                                                 \
        if (rc_ != 0 && strstr(why, needle) != NULL) {                            \
            printf("ok   %s\n", name);                                            \
        } else {                                                                  \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, why);   \
            failures++;                                                           \
        }                                                                         \
    } while (0)

/* ---- rule 7: the request ---------------------------------------------------- */

static struct broker_header hdr[40];

static void set_header(size_t i, const char *name, const char *value)
{
    snprintf(hdr[i].name, sizeof(hdr[i].name), "%s", name);
    snprintf(hdr[i].value, sizeof(hdr[i].value), "%s", value);
}

static char request[BROKER_REQUEST_BYTES + 1];
static const char *method = "GET";
static const char *target = "http://portal.example.com/";
static const char *text = NULL;
static size_t nheaders;
static size_t text_len;            /* when the body is not a string: its own length */

static int render(void)
{
    struct broker_request r;

    memset(&r, 0, sizeof(r));
    r.method = method;
    r.url = target;
    if (broker_url_parse(target, &u, why, sizeof(why)) != 0) {
        return -2;
    }
    r.headers = hdr;
    r.nheaders = nheaders;
    r.body = text;
    r.body_len = text != NULL ? (text_len != 0 ? text_len : strlen(text)) : 0;
    return broker_request_render(&r, &u, request, sizeof(request), why, sizeof(why));
}

#define RENDER_GOOD(name) CHECK(render() == 0, name)
#define RENDER_BAD(needle, name)                                                  \
    do {                                                                          \
        int rc_ = render();                                                       \
        checks++;                                                                 \
        if (rc_ != 0 && strstr(why, needle) != NULL) {                            \
            printf("ok   %s\n", name);                                            \
        } else {                                                                  \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, why);   \
            failures++;                                                           \
        }                                                                         \
    } while (0)

/* ---- rule 7: the answer ----------------------------------------------------- */

static struct broker_header answer_headers[BROKER_ANSWER_HEADERS_MAX];
static unsigned char answer_body[BROKER_BODY_BYTES];
static struct broker_response rs;

static void response_start(int is_head)
{
    broker_response_init(&rs, is_head, answer_headers, BROKER_ANSWER_HEADERS_MAX, answer_body,
                         sizeof(answer_body));
}

static int feed_all(const void *data, size_t n)
{
    return broker_response_feed(&rs, data, n, why, sizeof(why));
}

/* Fed one byte at a time: a reader that never knows where the lines end. */
static int feed_bytewise(const void *data, size_t n)
{
    const unsigned char *p = data;
    size_t i;

    for (i = 0; i < n; i++) {
        if (broker_response_feed(&rs, p + i, 1, why, sizeof(why)) != 0) {
            return -1;
        }
    }
    return 0;
}

#define GETS(data, reader, name) CHECK(reader(data, strlen(data)) == 0 && rs.done, name)

#define BODY_IS(data, expected, reader, name)                                      \
    do {                                                                           \
        int rc_ = reader(data, strlen(data));                                      \
        if (rc_ == 0) {                                                            \
            rc_ = broker_response_finish(&rs, why, sizeof(why));                   \
        }                                                                          \
        checks++;                                                                  \
        if (rc_ == 0 && rs.done && rs.body_len == strlen(expected) &&              \
            memcmp(rs.body, expected, rs.body_len) == 0) {                         \
            printf("ok   %s\n", name);                                             \
        } else {                                                                   \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, why);    \
            failures++;                                                            \
        }                                                                          \
    } while (0)

#define FEED_BAD(data, needle, name)                                               \
    do {                                                                           \
        int rc_ = feed_all(data, strlen(data));                                    \
        checks++;                                                                  \
        if (rc_ != 0 && strstr(why, needle) != NULL) {                             \
            printf("ok   %s\n", name);                                             \
        } else {                                                                   \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, why);    \
            failures++;                                                            \
        }                                                                          \
    } while (0)

#define FINISH_BAD(data, needle, name)                                             \
    do {                                                                           \
        int rc_;                                                                   \
        (void)feed_all(data, strlen(data));                                        \
        rc_ = broker_response_finish(&rs, why, sizeof(why));                       \
        checks++;                                                                  \
        if (rc_ != 0 && strstr(why, needle) != NULL) {                             \
            printf("ok   %s\n", name);                                             \
        } else {                                                                   \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, why);    \
            failures++;                                                            \
        }                                                                          \
    } while (0)

/* ---- broker_http, before any socket is made --------------------------------- */

static struct broker_answer ba;
static struct broker_rules rules;
static struct broker_net *ask_net = &net;

static int ask(const char *verb, const char *url, int clock_synced, int tls_unsynced)
{
    struct broker_request r;

    memset(&r, 0, sizeof(r));
    r.method = verb;
    r.url = url;
    memset(&ba, 0, sizeof(ba));
    ba.headers = answer_headers;
    ba.body = answer_body;
    memset(&rules, 0, sizeof(rules));
    rules.clock_synced = clock_synced;
    rules.tls_unsynced = tls_unsynced;
    rules.ca_file = "/no/trust/store";
    code[0] = '\0';
    return broker_http(ask_net, &r, &rules, &ba, code, sizeof(code), why, sizeof(why));
}

#define ASK_BAD(verb, url, synced, optin, the_code, needle, name)                     \
    do {                                                                               \
        int rc_ = ask(verb, url, synced, optin);                                       \
        checks++;                                                                      \
        if (rc_ != 0 && strcmp(code, the_code) == 0 && strstr(why, needle) != NULL) {  \
            printf("ok   %s\n", name);                                                 \
        } else {                                                                       \
            printf("FAIL %s (line %d): rc %d, %s, %s\n", name, __LINE__, rc_, code,    \
                   why);                                                               \
            failures++;                                                                \
        }                                                                              \
    } while (0)

/* ---- the call's record, and the answer's ------------------------------------ */

static struct broker_request call;
static struct broker_answer reply;
static char members[65536];

/* A call's record, parsed and judged. The document is kept until the next
 * call: `call` points into it, as a request points into its runner's record.
 * -2 when the venue's own text is not JSON, which no case wants. */
static struct jdoc *last_doc;

static int from_json(const char *json)
{
    int rc;

    jdoc_free(last_doc);
    last_doc = NULL;
    memset(&call, 0, sizeof(call));
    why[0] = '\0';
    last_doc = jparse(json, strlen(json), why, sizeof(why));
    if (last_doc == NULL) {
        return -2;
    }
    rc = broker_request_from_json(jroot(last_doc), &call, hdr, 40, why, sizeof(why));
    return rc;
}

#define CALL_BAD(json, needle, name)                                               \
    do {                                                                           \
        int rc_ = from_json(json);                                                 \
        checks++;                                                                  \
        if (rc_ == -1 && strstr(why, needle) != NULL) {                            \
            printf("ok   %s\n", name);                                             \
        } else {                                                                   \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, why);    \
            failures++;                                                            \
        }                                                                          \
    } while (0)

int main(void)
{
    struct dnsmsg msg;
    static char bodybuf[16];
    static char long_text[BROKER_REQUEST_BYTES + 64];
    static char page[BROKER_BODY_BYTES + 64];
    static char line[1200];
    size_t i;

    /* --- rules 2 and 4: the URL ---------------------------------------------- */
    CHECK(broker_url_parse("http://portal.example.com/login?next=%2F", &u, why, sizeof(why)) == 0 &&
              u.scheme == BROKER_HTTP && strcmp(u.host, "portal.example.com") == 0 && u.port == 80 &&
              strcmp(u.path, "/login?next=%2F") == 0 && !u.is_literal,
          "an http URL is taken apart");
    CHECK(broker_url_parse("https://Portal.Example.COM.:8443", &u, why, sizeof(why)) == 0 &&
              u.scheme == BROKER_HTTPS && strcmp(u.host, "Portal.Example.COM") == 0 && u.port == 8443 &&
              strcmp(u.path, "/") == 0,
          "an https URL with a port, and the root's dot not sent");
    CHECK(broker_url_parse("HTTP://192.0.2.1:8080/a?b=c", &u, why, sizeof(why)) == 0 &&
              u.scheme == BROKER_HTTP && u.is_literal && u.literal == ADDR(192, 0, 2, 1) &&
              u.port == 8080 && strcmp(u.path, "/a?b=c") == 0,
          "an IPv4 literal with a port, and a scheme in capitals");
    CHECK(broker_url_parse("http://portal.example.com:?x=1", &u, why, sizeof(why)) == 0 && u.port == 80 &&
              strcmp(u.path, "/?x=1") == 0,
          "an empty port is the default, and a query alone has the root path");
    URL_BAD("ftp://portal.example.com/", "only http and https", "another scheme is refused by name");
    URL_BAD("portal.example.com/", "no scheme", "a URL without a scheme is refused");
    URL_BAD("http://user:pw@portal.example.com/", "user name", "a URL with a user name is refused");
    URL_BAD("http://portal.example.com/#top", "fragment", "a URL with a fragment is refused");
    URL_BAD("http://[::1]/", "IPv6 literal", "an IPv6 literal is refused");
    URL_BAD("http://[::ffff:192.0.2.1]/", "IPv6 literal", "an IPv4 address in brackets is refused too");
    URL_BAD("http:///path", "names no host", "a URL with no host is refused");
    URL_BAD("http://portal.example.com:0/", "between 1 and 65535", "port 0 is refused");
    URL_BAD("http://portal.example.com:65536/", "between 1 and 65535", "a port over 65535 is refused");
    URL_BAD("http://portal.example.com:abc/", "between 1 and 65535", "a port that is not a number is refused");
    URL_BAD("http://portal.example.com:1:2/", "two colons", "a host with two colons is refused");
    URL_BAD("http://bad_name.example.com/", "neither an IPv4 address nor a name",
            "a host with an underscore is refused");
    URL_BAD("http://a..b.example.com/", "neither an IPv4 address nor a name", "a host with an empty label is refused");
    URL_BAD("", "empty", "an empty URL is refused");
    URL_BAD("http://portal.example.com/\n", "control character", "a URL with a control character is refused");
    URL_BAD("http://portal.example.com/a b", "percent-encoded",
            "a path with a space is refused: it is percent-encoded or nothing");
    memset(long_text, 'a', sizeof(long_text) - 1);
    long_text[sizeof(long_text) - 1] = '\0';
    URL_BAD(long_text, "over 2048 bytes", "a URL over 2048 bytes is refused");
    snprintf(line, sizeof(line), "http://portal.example.com/%.1100s", long_text);
    URL_BAD(line, "path is over", "a path over 1024 bytes is refused");
    CHECK(broker_name_ok("portal.example.com") && broker_name_ok("a-b.c") && !broker_name_ok("a_b") &&
              !broker_name_ok("-a.b") && !broker_name_ok("a-.b") && !broker_name_ok("a..b") &&
              !broker_name_ok(""),
          "a name a resolver may be asked");

    /* --- rule 3: the destination ----------------------------------------------- */
    venue();
    CHECK(broker_net_add_model(&net, "{not json", 9, why, sizeof(why)) != 0,
          "a model that is not JSON is an error");
    CHECK(broker_net_add_model(&net, "{\"schema\":\"v5.net.v1\"}", 21, why, sizeof(why)) != 0,
          "a model with no interfaces is an error");
    CHECK(broker_net_add_subnet(&net, "10.0.0.0", "x", why, sizeof(why)) != 0 &&
              broker_net_add_subnet(&net, "10.0.0.0/33", "x", why, sizeof(why)) != 0 &&
              broker_net_add_subnet(&net, "10.0.0.0/x", "x", why, sizeof(why)) != 0 &&
              broker_net_add_subnet(&net, "300.0.0.0/8", "x", why, sizeof(why)) != 0,
          "a subnet is a.b.c.d/p and nothing else");
    CHECK(net.nrefused == 3 && net.ndns == 1 && net.nown == 3,
          "the venue's tables: two subnets of the model and one of the bearer; one resolver, the IPv4 one");
    CHECK(refused("http://203.0.113.1/") == 0, "the link's gateway may be reached");
    CHECK(refused("http://203.0.113.10/") == 0, "the link's own address may be reached");
    CHECK(refused("http://198.51.100.7/") == 0, "any other address may be reached");
    CHECK(refused("http://192.168.20.5/") == 0,
          "a private address outside the model's subnets may be reached");
    ADDR_BAD("192.168.9.1", "an address of the box (br-lan)", "the LAN bridge's own address is refused");
    ADDR_BAD("192.168.9.7", "the model's br-lan subnet", "an address inside the LAN's subnet is refused");
    ADDR_BAD("192.168.10.7", "the model's br-guest subnet",
             "an address inside the guest bridge's subnet is refused");
    ADDR_BAD("169.254.9.7", "link-local", "an address in the USB link's range is refused: it is link-local");
    ADDR_BAD("10.1.2.3", "the bearer's subnet", "an address inside the bearer's subnet is refused");
    ADDR_BAD("127.0.0.1", "loopback", "the loopback range is refused");
    ADDR_BAD("0.1.2.3", "0.0.0.0/8", "the 0.0.0.0/8 range is refused");
    ADDR_BAD("224.0.0.1", "multicast", "a multicast address is refused");
    ADDR_BAD("255.255.255.255", "broadcast", "the broadcast address is refused");
    ADDR_BAD("240.0.0.1", "reserved", "the reserved range is refused");
    /* A link on the loopback device: its own address and gateway are still its own. */
    broker_net_init(&net, "lo");
    broker_net_link(&net, "127.0.0.1", 8, "127.0.0.254");
    CHECK(refused("http://127.0.0.1/") == 0 && refused("http://127.0.0.254/") == 0,
          "a link on lo may reach its own address and its gateway");
    ADDR_BAD("127.0.0.2", "loopback", "and no other address of the loopback range");
    venue();

    /* --- rule 5: the resolver's answer ------------------------------------------ */
    dns_head(&msg, 0x1234u, 0x0100u, "Portal.Example.COM", 0);
    {
        static const unsigned char want[] = {
            0x12, 0x34, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            6, 'p', 'o', 'r', 't', 'a', 'l', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0,
            0x00, 0x01, 0x00, 0x01
        };

        CHECK(broker_dns_query(msg.b, sizeof(msg.b), "Portal.Example.COM", 0x1234u) == (int)sizeof(want) &&
                  memcmp(msg.b, want, sizeof(want)) == 0,
              "one A query, its name lower-cased, asking for recursion");
    }
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 1);
    a_record(&msg, "@12", ADDR(198, 51, 100, 7));
    CHECK(dns_read(&msg) == 0 && ans.n == 1 && ans.addr[0] == ADDR(198, 51, 100, 7),
          "an answer with one address, its name a pointer to the question");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 2);
    a_record(&msg, "@12", ADDR(198, 51, 100, 7));
    a_record(&msg, "portal.example.com", ADDR(198, 51, 100, 8));
    CHECK(dns_read(&msg) == 0 && ans.n == 2 && ans.addr[1] == ADDR(198, 51, 100, 8),
          "two addresses, in the order the resolver gave them");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 2);
    a_record(&msg, "login.example.net", ADDR(198, 51, 100, 9));
    cname_record(&msg, "@12", "login.example.net");
    CHECK(dns_read(&msg) == 0 && ans.n == 1 && ans.addr[0] == ADDR(198, 51, 100, 9),
          "a CNAME chain is followed, whichever record came first");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 1);
    a_record(&msg, "@12", ADDR(198, 51, 100, 7));
    aaaa_record(&msg, "@12", (const unsigned char *)"\x20\x01\x0d\xb8\0\0\0\0\0\0\0\0\0\0\0\x01");
    CHECK(dns_read(&msg) == 0 && ans.n == 1 && ans.addr[0] == ADDR(198, 51, 100, 7),
          "when a name has both, the IPv4 address is the one taken");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 1);
    mapped_record(&msg, "@12", ADDR(198, 51, 100, 7));
    CHECK(dns_read(&msg) == 0 && ans.n == 1 && ans.addr[0] == ADDR(198, 51, 100, 7),
          "an IPv4 address in its IPv6-mapped form is that IPv4 address");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 1);
    aaaa_record(&msg, "@12", (const unsigned char *)"\x20\x01\x0d\xb8\0\0\0\0\0\0\0\0\0\0\0\x01");
    DNS_BAD("only IPv6 answers", "a name with only AAAA answers is refused");
    dns_head(&msg, 0x4321u, QR, "portal.example.com", 1);
    a_record(&msg, "@12", ADDR(198, 51, 100, 7));
    DNS_BAD("not an answer to this query", "an answer with another id is not taken");
    dns_head(&msg, 0x1234u, 0, "portal.example.com", 0);
    DNS_BAD("a question, not an answer", "a message that is not an answer is refused");
    dns_head(&msg, 0x1234u, QR | TC, "portal.example.com", 0);
    DNS_BAD("truncated", "a truncated answer is refused");
    dns_head(&msg, 0x1234u, QR | 3, "portal.example.com", 0);
    DNS_BAD("does not resolve", "NXDOMAIN says the name does not resolve");
    dns_head(&msg, 0x1234u, QR | 2, "portal.example.com", 0);
    DNS_BAD("rcode 2", "another error says which");
    dns_head(&msg, 0x1234u, QR, "other.example.com", 1);
    a_record(&msg, "@12", ADDR(198, 51, 100, 7));
    DNS_BAD("another question", "an answer to another name is refused");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 1);
    a_record(&msg, "elsewhere.example.com", ADDR(198, 51, 100, 7));
    DNS_BAD("gave no address", "a record of another name is not an address of this one");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 1);
    dname(&msg, "@36");               /* the answer's name points at itself */
    d16(&msg, 1);
    d16(&msg, 1);
    d32(&msg, 60);
    d16(&msg, 4);
    d32(&msg, ADDR(198, 51, 100, 7));
    DNS_BAD("malformed", "a pointer that loops is a malformed answer");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 1);
    a_record(&msg, "@12", ADDR(198, 51, 100, 7));
    msg.n -= 2;                       /* cut inside the address */
    DNS_BAD("malformed", "an answer cut inside a record is malformed");
    dns_head(&msg, 0x1234u, QR, "portal.example.com", 1);
    mapped_record(&msg, "@12", ADDR(192, 168, 10, 7));
    CHECK(dns_read(&msg) == 0 && ans.n == 1 && refused("http://192.168.10.7/") != 0 &&
              strstr(why, "br-guest") != NULL,
          "an IPv6-mapped answer inside the guest bridge's subnet is refused by rule 3");

    /* --- rule 7: the request ---------------------------------------------------- */
    target = "http://portal.example.com/login?a=1";
    RENDER_GOOD("a GET renders");
    CHECK(strcmp(request,
                 "GET /login?a=1 HTTP/1.1\r\n"
                 "Host: portal.example.com\r\n"
                 "User-Agent: v5-uplink-plugin/1\r\n"
                 "Accept: */*\r\n"
                 "Accept-Encoding: identity\r\n"
                 "Connection: close\r\n\r\n") == 0,
          "the request line, the broker's own headers, and the Host of the URL");
    set_header(0, "X-A", "b");
    nheaders = 1;
    RENDER_GOOD("a GET with one header of the plugin's renders");
    CHECK(strstr(request, "\r\nX-A: b\r\n\r\n") != NULL, "the plugin's header is carried as written");
    nheaders = 0;
    target = "https://portal.example.com:8443/login";
    method = "POST";
    text = "user=ann";
    RENDER_GOOD("a POST with a body renders");
    CHECK(strstr(request, "POST /login HTTP/1.1\r\nHost: portal.example.com:8443\r\n") != NULL &&
              strcmp(request + strlen(request) - 48,
                     "Connection: close\r\nContent-Length: 8\r\n\r\nuser=ann") == 0,
          "a port that is not the default is in the Host, and the body's length is the body's");
    method = "CONNECT";
    RENDER_BAD("GET, HEAD, POST, PUT and DELETE", "the method CONNECT is refused");
    method = "get";
    RENDER_BAD("GET, HEAD, POST, PUT and DELETE", "a method in small letters is refused: they are spelled");
    method = "GET";
    text = NULL;
    set_header(0, "Host", "elsewhere.example.com");
    nheaders = 1;
    RENDER_BAD("the broker's to write", "a Host of the plugin's is refused");
    set_header(0, "Content-Length", "3");
    RENDER_BAD("the broker's to write", "a Content-Length of the plugin's is refused");
    set_header(0, "proxy-authorization", "Basic eHl6");
    RENDER_BAD("the broker's to write", "a proxy's header is refused, whatever its case");
    set_header(0, "Transfer-Encoding", "chunked");
    RENDER_BAD("the broker's to write", "a chunked request is refused");
    set_header(0, "X Y", "b");
    RENDER_BAD("cannot hold", "a header's name with a space is refused");
    set_header(0, "X-A", "b\r\nX-Injected: c");
    RENDER_BAD("control character", "a header's value cannot carry another header");
    for (i = 0; i < 33; i++) {
        set_header(i, "X-A", "b");
    }
    nheaders = 33;
    RENDER_BAD("at most 32 headers", "a request with more than 32 headers is refused");
    nheaders = 0;
    method = "POST";
    memcpy(bodybuf, "a\0b", 4);
    text = bodybuf;
    text_len = 3;
    RENDER_BAD("a body is text", "a body with a NUL byte is refused");
    text_len = 0;
    memset(long_text, 'b', sizeof(long_text) - 1);
    long_text[sizeof(long_text) - 1] = '\0';
    text = long_text;
    RENDER_BAD("over 16384 bytes", "a request over 16 KiB is refused");
    method = "GET";
    text = NULL;

    /* --- rule 7: the answer ----------------------------------------------------- */
    response_start(0);
    GETS("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 5\r\n\r\nhello", feed_all,
         "a plain answer is read whole");
    CHECK(rs.status == 200 && strcmp(rs.reason, "OK") == 0 && rs.nheaders == 2 &&
              strcmp(broker_response_header(&rs, "content-TYPE"), "text/html") == 0 &&
              strcmp(broker_response_header(&rs, "Content-Length"), "5") == 0 && !rs.truncated &&
              rs.body_len == 5,
          "its status, its reason, its headers by a lower-case name");
    response_start(0);
    BODY_IS("HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\nhello world", "hello world", feed_bytewise,
            "an answer fed one byte at a time is the same answer");
    response_start(0);
    CHECK(feed_all("HTTP/1.0 404 Not Found\r\n\r\n", 26) == 0 && !rs.done &&
              broker_response_finish(&rs, why, sizeof(why)) == 0 && rs.status == 404 && rs.body_len == 0,
          "an HTTP/1.0 answer with nothing promised is whole at the close");
    response_start(0);
    GETS("HTTP/1.1 200 OK\r\nSet-Cookie: a=1\r\nSet-Cookie: b=2\r\nContent-Length: 0\r\n\r\n", feed_all,
         "a repeated header is read");
    CHECK(strcmp(broker_response_header(&rs, "set-cookie"), "a=1, b=2") == 0,
          "and joined as HTTP reads repeats");
    response_start(0);
    BODY_IS("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n",
            "hello world", feed_all, "a chunked body is decoded");
    response_start(0);
    BODY_IS("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5;ext=1\r\nhello\r\n0\r\nX-T: v\r\n\r\n",
            "hello", feed_bytewise, "a chunk's extension and the trailers are passed over");
    response_start(0);
    BODY_IS("HTTP/1.1 200 OK\r\n\r\nabc", "abc", feed_all, "a body with no promised length is read to the close");
    response_start(0);
    GETS("HTTP/1.1 302 Found\r\nLocation: https://portal.example.com/next\r\nContent-Length: 0\r\n\r\n",
         feed_all, "a redirect is an answer");
    CHECK(rs.status == 302 &&
              strcmp(broker_response_header(&rs, "location"), "https://portal.example.com/next") == 0,
          "it comes back with its Location, and is not followed");
    response_start(0);
    BODY_IS("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", "ok", feed_all,
            "an interim answer is passed over for the one that counts");
    response_start(0);
    GETS("HTTP/1.1 204 No Content\r\n\r\n", feed_all, "a 204 has no body");
    CHECK(rs.status == 204 && rs.body_len == 0, "and none is looked for");
    response_start(1);
    GETS("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n", feed_all, "the answer to a HEAD is its head");
    CHECK(rs.body_len == 0, "and nothing after it is read as a body");
    response_start(0);
    memset(page, 'p', sizeof(page) - 1);
    page[sizeof(page) - 1] = '\0';
    snprintf(line, sizeof(line), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", strlen(page));
    CHECK(feed_all(line, strlen(line)) == 0 && feed_all(page, strlen(page)) == 0 && rs.done &&
              rs.body_len == BROKER_BODY_BYTES && rs.truncated && rs.body_total == strlen(page),
          "a body over 64 KiB is cut at 64 KiB and says it was truncated");
    response_start(0);
    memset(page, 'p', sizeof(page) - 1);
    page[sizeof(page) - 1] = '\0';
    CHECK(feed_all("HTTP/1.1 200 OK\r\n\r\n", 19) == 0 && feed_all(page, strlen(page)) == 0 && rs.done &&
              rs.body_len == BROKER_BODY_BYTES && rs.truncated,
          "a body with no promised end is cut at 64 KiB too");
    response_start(0);
    FEED_BAD("garbage\r\n\r\n", "not an HTTP status line", "a first line that is not a status line is refused");
    response_start(0);
    FEED_BAD("HTTP/1.1 20 OK\r\n\r\n", "not an HTTP status line", "a status that is not three digits is refused");
    response_start(0);
    FEED_BAD("HTTP/1.1 200 OK\r\nnot a header\r\n\r\n", "not a header",
             "a line of the head without a colon is refused");
    response_start(0);
    FEED_BAD("HTTP/1.1 200 OK\r\nX-A: b\r\n folded\r\n\r\n", "folds a header line",
             "a folded header line is refused");
    response_start(0);
    FEED_BAD("HTTP/1.1 200 OK\r\nX-A: b\x01" "c\r\n\r\n", "control character",
             "a control character in a header's value is refused");
    response_start(0);
    FEED_BAD("HTTP/1.1 200 OK\r\nContent-Length: abc\r\n\r\n", "not a number",
             "a content-length that is not a number is refused");
    response_start(0);
    FEED_BAD("HTTP/1.1 200 OK\r\nContent-Length: -5\r\n\r\n", "not a number",
             "a negative content-length is refused");
    response_start(0);
    FEED_BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", "not chunked",
             "a transfer-encoding that is not chunked is refused");
    response_start(0);
    memset(long_text, 'h', 600);
    long_text[600] = '\0';
    snprintf(line, sizeof(line), "HTTP/1.1 200 OK\r\nX-A: %.600s\r\n\r\n", long_text);
    FEED_BAD(line, "over 512 bytes", "a header of the answer over 512 bytes is refused");
    response_start(0);
    FEED_BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nxyz\r\n", "malformed",
             "a chunk size that is not hex is a malformed body");
    response_start(0);
    FEED_BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhelloXX", "malformed",
             "a chunk not followed by CRLF is a malformed body");
    response_start(0);
    FINISH_BAD("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc", "cut before its promised end",
               "an answer cut before its promised length is refused at the close");
    response_start(0);
    FINISH_BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n",
               "cut before its promised end", "a chunked answer with no last chunk is refused at the close");
    response_start(0);
    FINISH_BAD("HTTP/1.1 200 OK\r\nX-A: b\r\n", "before the head",
               "an answer whose head never ended is refused at the close");

    /* --- broker_http before any socket: the rules that need no network ----------- */
    CHECK(ask("CONNECT", "http://192.168.10.7/", 1, 0) != 0 && strcmp(code, "http_refused") == 0,
          "the runner re-judges the method");
    ASK_BAD("GET", "https://portal.example.com/", 0, 0, "clock_unsynced", "the clock is not set",
            "https before the clock is set is clock_unsynced");
    ASK_BAD("GET", "http://192.168.10.7/", 0, 0, "http_refused", "is inside the model's br-guest subnet",
            "an address inside the guest bridge's subnet is refused before a socket is made");
    ASK_BAD("GET", "ftp://portal.example.com/", 1, 0, "http_refused", "only http and https",
            "another scheme is refused before a socket is made");
    {
        static struct broker_net bare;

        broker_net_init(&bare, "eth1");
        broker_net_link(&bare, "203.0.113.10", 24, "203.0.113.1");
        ask_net = &bare;
        ASK_BAD("GET", "http://portal.example.com/", 1, 0, "http_refused", "has no resolver",
                "a name with no resolver on the link is refused before a socket is made");
        CHECK(broker_address_check(&bare, ADDR(192, 168, 10, 7), why, sizeof(why)) == 0 &&
                  broker_address_check(&bare, ADDR(10, 1, 2, 3), why, sizeof(why)) == 0,
              "with no model and no bearer read, only the ranges and the box's addresses are refused");
    }
    {
        /* The room is the caller's: with none named, nothing is sent. */
        struct broker_request r;
        int rc_;

        memset(&r, 0, sizeof(r));
        r.method = "GET";
        r.url = "http://198.51.100.7/";
        memset(&ba, 0, sizeof(ba));
        memset(&rules, 0, sizeof(rules));
        rules.clock_synced = 1;
        code[0] = '\0';
        rc_ = broker_http(&net, &r, &rules, &ba, code, sizeof(code), why, sizeof(why));
        CHECK(rc_ != 0 && strcmp(code, "http_refused") == 0 && strstr(why, "no room") != NULL,
              "with no room named for the answer, nothing is sent");
    }

    /* --- the call's record, and the answer's ------------------------------------ */
    CHECK(broker_record_has_nul("{\"body\":\"a\\u0000b\"}") &&
              broker_record_has_nul("{\"body\":\"a\\U0000b\"}") && !broker_record_has_nul("{\"b\":\"ab\"}") &&
              !broker_record_has_nul("{\"b\":\"\\u0041\"}") && !broker_record_has_nul("{\"b\":\"\\u001"),
          "a record with a NUL escaped into a string is told before anything is taken from it");
    CHECK(from_json("{\"method\":\"GET\",\"url\":\"http://p/\",\"headers\":{\"X-A\":\"b\",\"X-B\":\"c\"},"
                    "\"body\":\"hi\"}") == 0 &&
              strcmp(call.method, "GET") == 0 && strcmp(call.url, "http://p/") == 0 && call.nheaders == 2 &&
              strcmp(call.headers[1].name, "X-B") == 0 && call.body_len == 2,
          "a call's record is taken as it was written");
    CHECK(from_json("{\"method\":\"GET\",\"url\":\"http://p/\"}") == 0 && call.nheaders == 0 &&
              call.body == NULL && call.body_len == 0,
          "a call with no headers and no body");
    CALL_BAD("{\"url\":\"http://p/\"}", "names no method", "a call with no method is refused");
    CALL_BAD("{\"method\":\"GET\"}", "names no URL", "a call with no URL is refused");
    CALL_BAD("{\"method\":1,\"url\":\"http://p/\"}", "names no method", "a method that is not a string is refused");
    CALL_BAD("{\"method\":\"GET\",\"url\":\"http://p/\",\"headers\":[\"X-A: b\"]}", "not an object",
             "headers that are not an object are refused");
    CALL_BAD("{\"method\":\"GET\",\"url\":\"http://p/\",\"headers\":{\"X-A\":5}}", "no string for a value",
             "a header's value that is not a string is refused");
    CALL_BAD("{\"method\":\"GET\",\"url\":\"http://p/\",\"headers\":{\"X Y\":\"b\"}}", "cannot hold",
             "a header's name with a space is refused");
    CALL_BAD("{\"method\":\"GET\",\"url\":\"http://p/\",\"headers\":{\"HOST\":\"p\"}}", "the broker's to write",
             "a Host of the plugin's is refused, whatever its case");
    memset(long_text, 'v', 600);
    long_text[600] = '\0';
    snprintf(line, sizeof(line), "{\"method\":\"GET\",\"url\":\"http://p/\",\"headers\":{\"X-A\":\"%.600s\"}}",
             long_text);
    CALL_BAD(line, "over 512 bytes", "a header's value over 512 bytes is refused");
    CALL_BAD("{\"method\":\"GET\",\"url\":\"http://p/\",\"headers\":{\"X-A\":\"b\"},\"body\":7}",
             "not a string", "a body that is not a string is refused");
    {
        static char many[2048];

        many[0] = '\0';
        snprintf(many, sizeof(many), "{\"method\":\"GET\",\"url\":\"http://p/\",\"headers\":{");
        for (i = 0; i < 33; i++) {
            snprintf(line, sizeof(line), "%s\"X-%zu\":\"b\"", i != 0 ? "," : "", i);
            strncat(many, line, sizeof(many) - strlen(many) - 1);
        }
        strncat(many, "}}", sizeof(many) - strlen(many) - 1);
        CALL_BAD(many, "at most 32 headers", "a call with more than 32 headers is refused");
    }
    memset(&reply, 0, sizeof(reply));
    reply.status = 200;
    reply.headers = answer_headers;
    reply.nheaders = 2;
    strcpy(answer_headers[0].name, "content-type");
    strcpy(answer_headers[0].value, "text/plain");
    strcpy(answer_headers[1].name, "set-cookie");
    strcpy(answer_headers[1].value, "a=1");
    snprintf(reply.url, sizeof(reply.url), "http://p/");
    reply.body = (unsigned char *)"a\"b\\c\n\x01\xc3\xa9";
    reply.body_len = 9;
    CHECK(broker_answer_json(&reply, members, sizeof(members), why, sizeof(why)) == 0 &&
              strcmp(members,
                     ",\"status\":200,\"headers\":{\"content-type\":\"text/plain\",\"set-cookie\":\"a=1\"},"
                     "\"url\":\"http://p/\",\"body\":\"a\\\"b\\\\c\\n\\u0001\xc3\xa9\",\"truncated\":false") == 0,
          "the answer's members, the body escaped as netjson escapes a string");
    reply.tls_used = 1;
    reply.tls_verified = 0;
    memset(reply.tls_sha256, 'a', 64);
    CHECK(broker_answer_json(&reply, members, sizeof(members), why, sizeof(why)) == 0 &&
              snprintf(line, sizeof(line),
                       ",\"status\":200,\"headers\":{\"content-type\":\"text/plain\",\"set-cookie\":\"a=1\"},"
                       "\"url\":\"http://p/\",\"tls_unverified\":true,\"tls_sha256\":\"%.64s\","
                       "\"body\":\"a\\\"b\\\\c\\n\\u0001\xc3\xa9\",\"truncated\":false",
                       reply.tls_sha256) > 0 &&
              strcmp(members, line) == 0,
          "a certificate that was not verified says so, with its digest");
    reply.tls_used = 0;
    reply.body = (unsigned char *)"a\0b";
    reply.body_len = 3;
    CHECK(broker_answer_json(&reply, members, sizeof(members), why, sizeof(why)) != 0 &&
              strstr(why, "NUL byte") != NULL,
          "a body with a NUL byte is refused: one record cannot carry it");
    memset(page, 'p', sizeof(page) - 1);
    page[sizeof(page) - 1] = '\0';
    reply.body = (unsigned char *)page;
    reply.body_len = BROKER_BODY_BYTES;
    reply.truncated = 1;
    {
        /* One record is 64 KiB; its head is the id and ok, its tail a brace. */
        size_t room = 65536 - 24;

        CHECK(broker_answer_json(&reply, members, room, why, sizeof(why)) == 0 &&
                  strlen(members) < room && strlen(members) > room - 64 &&
                  strcmp(members + strlen(members) - 17, ",\"truncated\":true") == 0,
              "a body of 64 KiB is cut where the record's room ends, and the record says it was");
        memset(page, '\x01', 20000);
        reply.body_len = 20000;
        CHECK(broker_answer_json(&reply, members, 4096, why, sizeof(why)) == 0 &&
                  strlen(members) < 4096 && strstr(members, "\\u0001\\u0001") != NULL &&
                  strcmp(members + strlen(members) - 17, ",\"truncated\":true") == 0,
              "a body that grows sixfold in escaping is cut by the record, not by its bytes");
        CHECK(broker_answer_json(&reply, members, 32, why, sizeof(why)) != 0,
              "a record too small for the answer's head is an error, never a cut head");
    }

    /* ---- eap: the frame (section 9.3) ---------------------------------------- */
    {
        static unsigned char frame[BROKER_EAP_FRAME_MAX + 8];
        static unsigned char huge[14 + BROKER_EAP_BODY_MAX + 100];
        static const unsigned char pae[6] = {0x01, 0x80, 0xc2, 0x00, 0x00, 0x03};
        static const unsigned char all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        static const unsigned char own[6] = {0x02, 0x10, 0x18, 0x30, 0x40, 0x01};
        static const unsigned char auth[6] = {0x02, 0x10, 0x18, 0x30, 0x40, 0x02};
        static const unsigned char other[6] = {0x02, 0x10, 0x18, 0x30, 0x40, 0x03};
        /* EAPOL-Start: the version, the type, and a length of nothing. */
        static const unsigned char start[4] = {1, 1, 0, 0};
        /* Six bytes that look like an address, then an EAPOL-Start. */
        static const unsigned char macish[10] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 1, 1, 0, 0};
        unsigned char group[6], src[6];
        const unsigned char *body;
        size_t n;
        int k;

        broker_eap_group(group);
        CHECK(memcmp(group, pae, 6) == 0, "the group address is the one 802.1X fixes for EAPOL");

        /* The frame the runner sends. */
        memset(frame, 0xee, sizeof(frame));
        n = broker_eap_frame_build(frame, sizeof(frame), start, sizeof(start), own, group, why, sizeof(why));
        CHECK(n == BROKER_EAP_FRAME_MIN && memcmp(frame, group, 6) == 0 && memcmp(frame + 6, own, 6) == 0 &&
                  frame[12] == 0x88 && frame[13] == 0x8e && memcmp(frame + 14, start, 4) == 0 &&
                  frame[18] == 0 && frame[n - 1] == 0 && frame[n] == 0xee,
              "a frame is the destination, the link's own address, 0x888e, the body, and zeros to 60 bytes");
        n = broker_eap_frame_build(frame, sizeof(frame), macish, sizeof(macish), own, auth, why, sizeof(why));
        CHECK(n == BROKER_EAP_FRAME_MIN && memcmp(frame, auth, 6) == 0 && memcmp(frame + 6, own, 6) == 0 &&
                  memcmp(frame + 14, macish, sizeof(macish)) == 0,
              "a body whose first bytes look like an address stays a body: the header is never the plugin's");
        memset(huge, 0x5a, sizeof(huge));
        huge[14] = 1;
        huge[16] = 0x05;
        huge[17] = 0xdc;                            /* the length says 1500, and so does the frame */
        n = broker_eap_frame_build(frame, sizeof(frame), huge, BROKER_EAP_BODY_MAX, own, auth, why, sizeof(why));
        CHECK(n == BROKER_EAP_FRAME_MAX && frame[1513] == 0x5a,
              "a body of 1500 bytes is one frame of 1514");
        CHECK(broker_eap_frame_build(frame, sizeof(frame), huge, BROKER_EAP_BODY_MAX + 1, own, auth,
                                     why, sizeof(why)) == (size_t)-1 && strstr(why, "1500") != NULL,
              "a body over 1500 bytes is refused, and the limit is named");
        CHECK(broker_eap_frame_build(frame, sizeof(frame), start, 3, own, auth, why, sizeof(why)) == (size_t)-1 &&
                  strstr(why, "4 bytes") != NULL,
              "a body shorter than EAPOL's header is refused");
        CHECK(broker_eap_frame_build(frame, 20, start, sizeof(start), own, auth, why, sizeof(why)) == (size_t)-1,
              "a frame with no room is refused, never cut");

        /* A frame from the wire. */
        memset(frame, 0, sizeof(frame));
        memcpy(frame, group, 6);
        memcpy(frame + 6, auth, 6);
        frame[12] = 0x88;
        frame[13] = 0x8e;
        memcpy(frame + 14, "\x01\x00\x00\x05\x01\x01\x00\x05\x01", 9);   /* a Request/Identity */
        body = NULL;
        memset(src, 0, sizeof(src));
        k = broker_eap_frame_take(frame, 60, own, &body, src, why, sizeof(why));
        CHECK(k == 9 && body == frame + 14 && memcmp(src, auth, 6) == 0,
              "the body is what the EAPOL header says it holds: the wire's padding is not passed, and the sender is named");
        memcpy(frame, own, 6);
        CHECK(broker_eap_frame_take(frame, 60, own, &body, src, why, sizeof(why)) == 9,
              "a frame to the link's own address is passed");
        memcpy(frame, all, 6);
        CHECK(broker_eap_frame_take(frame, 60, own, &body, src, why, sizeof(why)) == 9,
              "a frame to the broadcast address is passed");
        memcpy(frame, other, 6);
        CHECK(broker_eap_frame_take(frame, 60, own, &body, src, why, sizeof(why)) == 0,
              "a frame to another address is not passed");
        memcpy(frame, group, 6);
        frame[13] = 0x00;
        CHECK(broker_eap_frame_take(frame, 60, own, &body, src, why, sizeof(why)) == 0,
              "a frame of another ethertype is not passed");
        frame[13] = 0x8e;
        CHECK(broker_eap_frame_take(frame, 17, own, &body, src, why, sizeof(why)) == 0 &&
                  broker_eap_frame_take(frame, 18, own, &body, src, why, sizeof(why)) == 4,
              "a frame with no whole EAPOL header is not passed, and one of the header alone is four bytes");
        memcpy(frame + 14, "\x01\x00\x10\x00", 4);        /* says 4096, of 46 */
        CHECK(broker_eap_frame_take(frame, 60, own, &body, src, why, sizeof(why)) == 46,
              "an EAPOL length past the frame is not believed: the body is what the frame carried");

        memset(huge, 0, sizeof(huge));
        memcpy(huge, group, 6);
        memcpy(huge + 6, auth, 6);
        huge[12] = 0x88;
        huge[13] = 0x8e;
        huge[16] = 0x10;                                 /* says 4096 */
        CHECK(broker_eap_frame_take(huge, 14 + BROKER_EAP_BODY_MAX, own, &body, src, why, sizeof(why)) ==
                  BROKER_EAP_BODY_MAX,
              "a body of exactly 1500 bytes is passed, whole");
        CHECK(broker_eap_frame_take(huge, sizeof(huge), own, &body, src, why, sizeof(why)) == -1 &&
                  strstr(why, "1500") != NULL,
              "a frame with a body over 1500 bytes is not passed, and says why");
    }

    jdoc_free(last_doc);
    printf("test_pluginbroker: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
