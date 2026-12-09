/* pluginbroker.c - the pure half: what the broker judges. The rules are in
 * the header. */
#define _GNU_SOURCE

#include "pluginbroker.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "netjson.h"

/* Every refusal of the pure half says why, in the caller's buffer. */
#define REFUSE(...)                        \
    do {                                   \
        snprintf(why, whysz, __VA_ARGS__); \
        return -1;                         \
    } while (0)

#define DNS_NAME_MAX 256

/* ---- the model and the link -------------------------------------------- */

static int ipv4_of(const char *text, uint32_t *out)
{
    struct in_addr a;

    if (text == NULL || inet_pton(AF_INET, text, &a) != 1) {
        return -1;
    }
    *out = ntohl(a.s_addr);
    return 0;
}

void broker_net_init(struct broker_net *n, const char *device)
{
    memset(n, 0, sizeof(*n));
    snprintf(n->device, sizeof(n->device), "%s", device != NULL ? device : "");
}

void broker_net_link(struct broker_net *n, const char *address, int prefix, const char *gateway)
{
    uint32_t a;

    if (address != NULL && address[0] != '\0' && ipv4_of(address, &a) == 0) {
        n->address = a;
        n->prefix = prefix;
        n->have_address = 1;
    }
    if (gateway != NULL && gateway[0] != '\0' && ipv4_of(gateway, &a) == 0) {
        n->gateway = a;
        n->have_gateway = 1;
    }
}

int broker_net_add_resolver(struct broker_net *n, const char *server)
{
    uint32_t a;

    if (n->ndns >= BROKER_DNS_MAX || ipv4_of(server, &a) != 0) {
        return -1;                  /* full, or not an IPv4 resolver: nothing to ask */
    }
    snprintf(n->dns[n->ndns], sizeof(n->dns[0]), "%s", server);
    n->ndns++;
    return 0;
}

int broker_net_add_own(struct broker_net *n, const char *address, const char *iface)
{
    uint32_t a;

    if (ipv4_of(address, &a) != 0 || n->nown >= BROKER_OWN_MAX) {
        return -1;                  /* not IPv4, or the table is full */
    }
    n->own[n->nown] = a;
    snprintf(n->own_name[n->nown], sizeof(n->own_name[0]), "%s", iface != NULL ? iface : "?");
    n->nown++;
    return 0;
}

int broker_net_add_subnet(struct broker_net *n, const char *cidr, const char *why,
                          char *err, size_t errsz)
{
    char text[64];
    const char *digits;
    char *slash;
    int prefix = 0;
    uint32_t a, mask;
    struct broker_subnet *s;

    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    if (cidr == NULL || strlen(cidr) >= sizeof(text) || (slash = strchr(cidr, '/')) == NULL) {
        snprintf(err, errsz, "\"%s\" is not a subnet (a.b.c.d/p)", cidr != NULL ? cidr : "");
        return -1;
    }
    memcpy(text, cidr, (size_t)(slash - cidr));
    text[slash - cidr] = '\0';
    for (digits = slash + 1; *digits != '\0'; digits++) {
        if (!isdigit((unsigned char)*digits) || prefix > 320) {
            snprintf(err, errsz, "\"%s\" is not a subnet: its prefix is not a number", cidr);
            return -1;
        }
        prefix = prefix * 10 + (*digits - '0');
    }
    if ((slash[1] == '\0') || ipv4_of(text, &a) != 0 || prefix > 32) {
        snprintf(err, errsz, "\"%s\" is not an IPv4 subnet", cidr);
        return -1;
    }
    if (n->nrefused >= BROKER_SUBNETS_MAX) {
        snprintf(err, errsz, "the broker's table of refused subnets is full");
        return -1;
    }
    mask = prefix == 0 ? 0u : (0xffffffffu << (32 - prefix));
    s = &n->refused[n->nrefused++];
    s->net = a & mask;
    s->mask = mask;
    snprintf(s->why, sizeof(s->why), "%s", why != NULL ? why : "a refused");
    return 0;
}

int broker_net_add_model(struct broker_net *n, const char *text, size_t len,
                         char *err, size_t errsz)
{
    char jerr[96];
    char why[BROKER_DEVICE_MAX + 24];
    struct jdoc *doc;
    struct jval *root, *ifaces, *addrs;
    size_t ni, na;

    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    doc = jparse(text, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        snprintf(err, errsz, "the network model is not JSON: %s", jerr);
        return -1;
    }
    root = jroot(doc);
    if (!jis_obj(root) || (ifaces = jobj_arr(root, "interfaces")) == NULL) {
        jdoc_free(doc);
        snprintf(err, errsz, "the network model has no list of interfaces");
        return -1;
    }
    for (ni = 0; ni < jarr_len(ifaces); ni++) {
        struct jval *iface = jarr_at(ifaces, ni);
        const char *name;

        if (!jis_obj(iface) || jstr(jobj_get(iface, "name"), &name) != 0) {
            continue;
        }
        addrs = jobj_arr(iface, "addresses");
        for (na = 0; addrs != NULL && na < jarr_len(addrs); na++) {
            struct jval *a = jarr_at(addrs, na);
            const char *ip;
            long long prefix;
            char cidr[80];

            /* An IPv4 address with a prefix length is a subnet. The model's
             * IPv6 ULAs are not this version's to judge. */
            if (jstr(jobj_get(a, "address"), &ip) != 0 || strchr(ip, ':') != NULL ||
                jint(jobj_get(a, "prefix"), &prefix) != 0) {
                continue;
            }
            snprintf(cidr, sizeof(cidr), "%s/%lld", ip, prefix);
            snprintf(why, sizeof(why), "the model's %s", name);
            if (broker_net_add_subnet(n, cidr, why, err, errsz) != 0) {
                jdoc_free(doc);
                return -1;
            }
        }
    }
    jdoc_free(doc);
    return 0;
}

/* ---- rule 3: the destination ------------------------------------------- */

int broker_address_check(const struct broker_net *n, uint32_t addr, char *why, size_t whysz)
{
    /* The link's own address and its gateway are where a portal lives: they
     * come first, so a link on an address the ranges below refuse is still
     * its own. */
    if ((n->have_address && addr == n->address) || (n->have_gateway && addr == n->gateway)) {
        return 0;
    }
    if ((addr >> 24) == 0) {
        snprintf(why, whysz, "is in the range 0.0.0.0/8");
    } else if ((addr >> 24) == 127) {
        snprintf(why, whysz, "is in the loopback range");
    } else if ((addr >> 16) == 0xa9fe) {
        snprintf(why, whysz, "is in the link-local range");
    } else if ((addr >> 28) == 0xe) {
        snprintf(why, whysz, "is a multicast address");
    } else if ((addr >> 28) == 0xf) {
        snprintf(why, whysz, "is a broadcast or reserved address");
    } else {
        int i;

        for (i = 0; i < n->nown; i++) {
            if (addr == n->own[i]) {
                snprintf(why, whysz, "is an address of the box (%s)", n->own_name[i]);
                return -1;
            }
        }
        for (i = 0; i < n->nrefused; i++) {
            const struct broker_subnet *s = &n->refused[i];

            if ((addr & s->mask) == s->net) {
                snprintf(why, whysz, "is inside %s subnet", s->why);
                return -1;
            }
        }
        return 0;
    }
    return -1;
}

/* ---- rules 2 and 4: the URL --------------------------------------------- */

static int digit(const char *s)
{
    return '0' <= *s && *s <= '9';
}

/* A name a resolver may be asked: labels of letters, digits and hyphens, a
 * label at most 63 bytes and never with a hyphen at an end, 253 bytes in all. */
static int host_ok(const char *host)
{
    const char *p = host;
    size_t total = 0;

    if (*p == '\0' || *p == '.' || *p == '-') {
        return 0;
    }
    for (;;) {
        const char *dot = strchr(p, '.');
        size_t l = dot != NULL ? (size_t)(dot - p) : strlen(p);
        size_t i;

        if (l == 0 || l > 63 || p[l - 1] == '-' || *p == '-') {
            return 0;
        }
        for (i = 0; i < l; i++) {
            if (!isalnum((unsigned char)p[i]) && p[i] != '-') {
                return 0;
            }
        }
        total += l + 1;
        if (dot == NULL) {
            break;
        }
        p = dot + 1;
    }
    return total <= BROKER_HOST_MAX + 1;
}

int broker_name_ok(const char *name)
{
    return name != NULL && host_ok(name);
}

int broker_url_parse(const char *url, struct broker_url *u, char *why, size_t whysz)
{
    size_t n, alen, i, skip, plen;
    const char *authority, *path;
    char *colon;
    char host[BROKER_HOST_MAX + 8];
    long port;

    memset(u, 0, sizeof(*u));
    if (url == NULL || url[0] == '\0') {
        REFUSE("the URL is empty");
    }
    n = strlen(url);
    if (n > BROKER_URL_MAX) {
        REFUSE("the URL is over %d bytes", BROKER_URL_MAX);
    }
    for (i = 0; i < n; i++) {
        if ((unsigned char)url[i] < 0x20 || (unsigned char)url[i] == 0x7f) {
            REFUSE("the URL holds a control character");
        }
    }
    if (strncasecmp(url, "http://", 7) == 0) {
        u->scheme = BROKER_HTTP;
        skip = 7;
    } else if (strncasecmp(url, "https://", 8) == 0) {
        u->scheme = BROKER_HTTPS;
        skip = 8;
    } else {
        const char *c = strchr(url, ':');

        if (c == NULL) {
            REFUSE("the URL has no scheme: http or https");
        }
        if ((size_t)(c - url) > 15) {
            REFUSE("only http and https are spoken");
        }
        REFUSE("only http and https are spoken, not \"%.*s\"", (int)(c - url), url);
    }
    u->port = u->scheme == BROKER_HTTP ? 80 : 443;
    if (strchr(url, '#') != NULL) {
        REFUSE("a URL with a fragment is refused");
    }
    authority = url + skip;
    for (path = authority; *path != '\0' && *path != '/' && *path != '?'; path++) {
    }
    alen = (size_t)(path - authority);
    if (alen == 0) {
        REFUSE("the URL names no host");
    }
    if (memchr(authority, '@', alen) != NULL) {
        REFUSE("a URL with a user name in it is refused");
    }
    if (authority[0] == '[') {
        REFUSE("a URL with an IPv6 literal is refused: this version speaks IPv4");
    }
    if (alen > sizeof(host) - 1) {
        REFUSE("the host is over %d bytes", BROKER_HOST_MAX);
    }
    memcpy(host, authority, alen);
    host[alen] = '\0';
    if ((colon = strchr(host, ':')) != NULL) {        const char *digits;

        if (strchr(colon + 1, ':') != NULL) {
            REFUSE("a host with two colons is neither an IPv4 address nor a name");
        }
        *colon = '\0';
        port = colon[1] == '\0' ? u->port : 0;   /* "host:" is "host" */
        for (digits = colon + 1; *digits != '\0'; digits++) {
            if (!digit(digits) || port > 65535) {
                REFUSE("the port is not a number between 1 and 65535");
            }
            port = port * 10 + (*digits - '0');
        }
        if (port < 1 || port > 65535) {
            REFUSE("the port is not a number between 1 and 65535");
        }
        u->port = (int)port;
    }
    if (host[0] == '\0') {
        REFUSE("the URL names no host");
    }
    if (ipv4_of(host, &u->literal) == 0) {
        u->is_literal = 1;
    } else {
        /* A name. A single trailing dot is the root, and is not sent. */
        size_t hl = strlen(host);

        if (hl > 1 && host[hl - 1] == '.') {
            host[--hl] = '\0';
        }
        if (!host_ok(host)) {
            REFUSE("the host is neither an IPv4 address nor a name");
        }
    }
    if (strlen(host) > BROKER_HOST_MAX) {
        REFUSE("the host is over %d bytes", BROKER_HOST_MAX);
    }
    memcpy(u->host, host, strlen(host) + 1);
    plen = *path == '\0' ? 1 : strlen(path) + (*path == '?' ? 1 : 0);
    if (plen > BROKER_PATH_MAX) {
        REFUSE("the path is over %d bytes", BROKER_PATH_MAX);
    }
    if (*path == '\0') {
        memcpy(u->path, "/", 2);
    } else if (*path == '?') {
        u->path[0] = '/';
        memcpy(u->path + 1, path, strlen(path) + 1);
    } else {
        memcpy(u->path, path, strlen(path) + 1);
    }
    for (i = 0; u->path[i] != '\0'; i++) {
        if ((unsigned char)u->path[i] <= 0x20 || (unsigned char)u->path[i] >= 0x7f) {
            REFUSE("the path holds a byte that must be percent-encoded");
        }
    }
    return 0;
}

/* ---- rule 5: the resolver's answer -------------------------------------- */

static void put16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

static unsigned get16(const unsigned char *p)
{
    return ((unsigned)p[0] << 8) | p[1];
}

int broker_dns_query(unsigned char *msg, size_t cap, const char *name, unsigned id)
{
    size_t used = 12;
    const char *p = name;

    if (msg == NULL || !host_ok(name) || cap < 12 + BROKER_HOST_MAX + 8) {
        return -1;
    }
    memset(msg, 0, used);
    put16(msg, id & 0xffffu);
    put16(msg + 2, 0x0100);         /* a query, asking for recursion as any stub does */
    put16(msg + 4, 1);              /* one question */
    while (*p != '\0') {
        const char *dot = strchr(p, '.');
        size_t l = dot != NULL ? (size_t)(dot - p) : strlen(p);
        size_t i;

        msg[used++] = (unsigned char)l;
        for (i = 0; i < l; i++) {
            msg[used++] = (unsigned char)tolower((unsigned char)p[i]);
        }
        p += l;
        if (dot != NULL) {
            p++;
        }
    }
    msg[used++] = 0;                /* the root */
    put16(msg + used, 1);           /* type A */
    put16(msg + used + 2, 1);       /* class IN */
    return (int)(used + 4);
}

/* The name at `pos`, lower-cased and without its root dot; a pointer is
 * followed, at most eight deep. *next is where the record continues. */
static int dns_name(const unsigned char *m, size_t len, size_t pos, char *out, size_t outsz,
                    size_t *next)
{
    size_t p = pos, o = 0, end = 0;
    int jumps = 0;

    if (outsz == 0) {
        return -1;
    }
    for (;;) {
        unsigned b, i;

        if (p >= len) {
            return -1;
        }
        b = m[p++];
        if (b == 0) {
            break;
        }
        if ((b & 0xc0) == 0xc0) {
            /* A pointer: two bytes, and the name goes on where it says. */
            if (p >= len || ++jumps > 8) {
                return -1;
            }
            if (end == 0) {
                end = p + 1;
            }
            p = (((size_t)(b & 0x3f)) << 8) | m[p];
            continue;
        }
        if (b > 63 || p + b > len || o + b + 1 >= outsz) {
            return -1;
        }
        for (i = 0; i < b; i++) {
            out[o++] = (char)tolower(m[p++]);
        }
        out[o++] = '.';
    }
    if (end == 0) {
        end = p;
    }
    out[o > 0 ? o - 1 : 0] = '\0';
    *next = end;
    return 0;
}

/* An IPv6 address in its IPv4-mapped form: ten zero bytes, two 0xff, then
 * the address. 1 and the address, or 0. */
static int mapped_v4(const unsigned char *p, uint32_t *out)
{
    int i;

    for (i = 0; i < 10; i++) {
        if (p[i] != 0) {
            return 0;
        }
    }
    if (p[10] != 0xff || p[11] != 0xff) {
        return 0;
    }
    *out = ((uint32_t)p[12] << 24) | ((uint32_t)p[13] << 16) | ((uint32_t)p[14] << 8) | p[15];
    return 1;
}

int broker_dns_parse(const unsigned char *msg, size_t len, unsigned id, const char *name,
                     struct broker_dns_answer *out, char *why, size_t whysz)
{
    char asked[DNS_NAME_MAX], owner[DNS_NAME_MAX];
    char names[BROKER_ANSWERS_MAX + 1][DNS_NAME_MAX];
    size_t pos = 12, next, rdata, start, i, k;
    unsigned flags, type, an, class, rdlen;
    int nnames = 1, only_v6 = 0, pass;

    out->n = 0;
    if (len < 12) {
        REFUSE("the resolver's answer is too short to be one");
    }
    if (get16(msg) != (id & 0xffffu)) {
        REFUSE("the resolver's answer is not an answer to this query");
    }
    flags = get16(msg + 2);
    if ((flags & 0x8000u) == 0) {
        REFUSE("the resolver sent a question, not an answer");
    }
    if ((flags & 0x7800u) != 0) {
        REFUSE("the resolver's answer is of another kind of query");
    }
    if ((flags & 0x0200u) != 0) {
        REFUSE("the resolver's answer was truncated");
    }
    if (get16(msg + 4) != 1) {
        REFUSE("the resolver's answer does not echo the one question");
    }
    if (dns_name(msg, len, pos, asked, sizeof(asked), &next) != 0 || next + 4 > len) {
        REFUSE("the resolver's answer is malformed");
    }
    snprintf(names[0], sizeof(names[0]), "%s", name != NULL ? name : "");
    for (i = 0; names[0][i] != '\0'; i++) {
        names[0][i] = (char)tolower((unsigned char)names[0][i]);
    }
    if (strcmp(asked, names[0]) != 0 || get16(msg + next) != 1) {
        REFUSE("the resolver answered another question than the one asked");
    }
    switch (flags & 0xfu) {
    case 0:
        break;
    case 3:
        REFUSE("the name %s does not resolve", names[0]);
    default:
        REFUSE("the resolver answered with an error (rcode %u)", flags & 0xfu);
    }
    an = get16(msg + 6);
    start = next + 4;
    /* Two passes: first the names a CNAME chain of this answer opens, then
     * the addresses of every name the chain reaches - in whatever order the
     * records came. */
    for (pass = 0; pass < 2 && out->n == 0; pass++) {
        pos = start;
        for (i = 0; i < an && pos < len; i++) {
            int known = 0;

            if (dns_name(msg, len, pos, owner, sizeof(owner), &next) != 0 || next + 10 > len) {
                REFUSE("the resolver's answer is malformed");
            }
            type = get16(msg + next);
            class = get16(msg + next + 2);
            rdlen = get16(msg + next + 8);
            rdata = next + 10;
            if (rdata + rdlen > len) {
                REFUSE("the resolver's answer is malformed");
            }
            pos = rdata + rdlen;
            if (class != 1) {
                continue;
            }
            for (k = 0; k < (size_t)nnames; k++) {
                known = known || strcmp(names[k], owner) == 0;
            }
            if (!known) {
                continue;
            }
            if (type == 5 && rdlen >= 1) {
                /* A CNAME: where the chain goes next. */
                char target[DNS_NAME_MAX];
                size_t n2;
                int seen = 0;

                if (dns_name(msg, len, rdata, target, sizeof(target), &n2) != 0) {
                    REFUSE("the resolver's answer is malformed");
                }
                for (k = 0; k < (size_t)nnames; k++) {
                    seen = seen || strcmp(names[k], target) == 0;
                }
                if (!seen && nnames <= BROKER_ANSWERS_MAX) {
                    snprintf(names[nnames++], sizeof(names[0]), "%s", target);
                }
            } else if (pass == 1) {
                uint32_t addr = 0;

                if (type == 1 && rdlen == 4) {
                    addr = ((uint32_t)msg[rdata] << 24) | ((uint32_t)msg[rdata + 1] << 16) |
                           ((uint32_t)msg[rdata + 2] << 8) | msg[rdata + 3];
                } else if (type == 28 && rdlen == 16) {
                    if (!mapped_v4(msg + rdata, &addr)) {
                        only_v6 = 1; /* an IPv6 address, and no IPv4 in disguise */
                        continue;
                    }
                } else {
                    continue;
                }
                for (k = 0; k < (size_t)out->n; k++) {
                    if (out->addr[k] == addr) {
                        break;
                    }
                }
                if (k == (size_t)out->n && out->n < BROKER_ANSWERS_MAX) {
                    out->addr[out->n++] = addr;
                }
            }
        }
    }
    if (out->n == 0) {
        if (only_v6) {
            REFUSE("the name %s has only IPv6 answers, and this version speaks IPv4", names[0]);
        }
        REFUSE("the resolver gave no address for %s", names[0]);
    }
    return 0;
}

/* ---- rule 7: the request ------------------------------------------------- */

static int tchar(char c)
{
    return isalnum((unsigned char)c) || strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

/* The headers the broker writes itself, or will not carry: a request that
 * names one is refused, whatever its case. */
static const char *const BROKERS_OWN[] = {
    "host", "content-length", "connection", "transfer-encoding", "proxy-connection",
    "proxy-authorization", "proxy-authenticate", "expect", "upgrade", "te", "trailer",
    "keep-alive", "accept-encoding", NULL
};

int broker_request_render(const struct broker_request *r, const struct broker_url *u,
                          char *out, size_t outsz, char *why, size_t whysz)
{
    static const char *const METHODS[] = { "GET", "HEAD", "POST", "PUT", "DELETE", NULL };
    size_t used = 0, i, k;
    int ok = 0;
    int n;

#define PUT(...)                                                          \
    do {                                                                  \
        n = snprintf(out + used, outsz - used, __VA_ARGS__);              \
        if (n < 0 || (size_t)n >= outsz - used) {                         \
            REFUSE("the request is over %d bytes", BROKER_REQUEST_BYTES); \
        }                                                                 \
        used += (size_t)n;                                                \
    } while (0)

    if (outsz < 2) {
        REFUSE("nowhere to write the request");
    }
    for (i = 0; METHODS[i] != NULL; i++) {
        ok = ok || (r->method != NULL && strcmp(r->method, METHODS[i]) == 0);
    }
    if (!ok) {
        REFUSE("the method is not one of GET, HEAD, POST, PUT and DELETE");
    }
    if (r->nheaders > BROKER_HEADERS_MAX) {
        REFUSE("a request carries at most %d headers", BROKER_HEADERS_MAX);
    }
    for (i = 0; i < r->nheaders; i++) {
        const struct broker_header *h = &r->headers[i];
        char lower[BROKER_HEADER_NAME_MAX + 1];
        size_t l = strlen(h->name);
        size_t v;

        if (l == 0 || l > BROKER_HEADER_NAME_MAX) {
            REFUSE("a header's name is %d bytes at most, and never empty", BROKER_HEADER_NAME_MAX);
        }
        for (k = 0; k < l; k++) {
            if (!tchar(h->name[k])) {
                REFUSE("a header's name has a character it cannot hold (byte %u)",
                       (unsigned char)h->name[k]);
            }
            lower[k] = (char)tolower((unsigned char)h->name[k]);
        }
        lower[l] = '\0';
        for (k = 0; BROKERS_OWN[k] != NULL; k++) {
            if (strcmp(lower, BROKERS_OWN[k]) == 0) {
                REFUSE("the header %s is the broker's to write", lower);
            }
        }
        v = strlen(h->value);
        if (v > BROKER_HEADER_VALUE_MAX) {
            REFUSE("the header %s is over %d bytes", lower, BROKER_HEADER_VALUE_MAX);
        }
        for (k = 0; k < v; k++) {
            unsigned char c = (unsigned char)h->value[k];

            if ((c < 0x20 && c != '\t') || c == 0x7f) {
                REFUSE("the header %s holds a control character", lower);
            }
        }
    }
    if (r->body_len > 0 && (r->body == NULL || memchr(r->body, '\0', r->body_len) != NULL)) {
        REFUSE("a body is text: it holds a NUL byte");
    }
    PUT("%s %s HTTP/1.1\r\n", r->method, u->path);
    if (u->port == (u->scheme == BROKER_HTTP ? 80 : 443)) {
        PUT("Host: %s\r\n", u->host);
    } else {
        PUT("Host: %s:%d\r\n", u->host, u->port);
    }
    PUT("User-Agent: v5-uplink-plugin/1\r\n");
    PUT("Accept: */*\r\n");
    PUT("Accept-Encoding: identity\r\n");
    PUT("Connection: close\r\n");
    for (i = 0; i < r->nheaders; i++) {
        PUT("%s: %s\r\n", r->headers[i].name, r->headers[i].value);
    }
    if (r->body_len > 0) {
        PUT("Content-Length: %zu\r\n", r->body_len);
    }
    PUT("\r\n");
    if (used + r->body_len + 1 > outsz) {
        REFUSE("the request is over %d bytes", BROKER_REQUEST_BYTES);
    }
    if (r->body_len > 0) {
        memcpy(out + used, r->body, r->body_len);
        used += r->body_len;
    }
    out[used] = '\0';
#undef PUT
    return 0;
}

/* ---- rule 7: the answer -------------------------------------------------- */

void broker_response_init(struct broker_response *rs, int is_head,
                          struct broker_header *headers, size_t maxheaders,
                          unsigned char *body, size_t body_cap)
{
    memset(rs, 0, sizeof(*rs));
    rs->headers = headers;
    rs->maxheaders = maxheaders;
    rs->body = body;
    rs->body_cap = body_cap;
    rs->content_length = -1;
    rs->no_body = is_head;
}

const char *broker_response_header(const struct broker_response *rs, const char *name)
{
    size_t i;

    for (i = 0; i < rs->nheaders; i++) {
        if (strcasecmp(rs->headers[i].name, name) == 0) {
            return rs->headers[i].value;
        }
    }
    return NULL;
}

/* "Name: value" from the answer, kept by a lower-case name; a name that came
 * before is joined with a comma, as HTTP reads a repeated header. */
static int add_header(struct broker_response *rs, char *line, char *why, size_t whysz)
{
    char *colon = strchr(line, ':');
    char *value;
    size_t i, l, v;

    if (colon == NULL) {
        REFUSE("a line of the answer's head is not a header");
    }
    value = colon + 1;
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    l = (size_t)(colon - line);
    while (l > 0 && (line[l - 1] == ' ' || line[l - 1] == '\t')) {
        l--;
    }
    v = strlen(value);
    while (v > 0 && (value[v - 1] == ' ' || value[v - 1] == '\t')) {
        value[--v] = '\0';
    }
    if (l == 0 || l > BROKER_HEADER_NAME_MAX) {
        REFUSE("a header of the answer has no name, or one over %d bytes", BROKER_HEADER_NAME_MAX);
    }
    for (i = 0; i < l; i++) {
        line[i] = (char)tolower((unsigned char)line[i]);
        if (!tchar(line[i])) {
            REFUSE("a header of the answer has a character a name cannot hold");
        }
    }
    if (v > BROKER_HEADER_VALUE_MAX) {
        REFUSE("the answer's header %.*s is over %d bytes", (int)l, line, BROKER_HEADER_VALUE_MAX);
    }
    for (i = 0; i < v; i++) {
        unsigned char c = (unsigned char)value[i];

        if ((c < 0x20 && c != '\t') || c == 0x7f) {
            REFUSE("the answer's header %.*s holds a control character", (int)l, line);
        }
    }
    line[l] = '\0';
    for (i = 0; i < rs->nheaders; i++) {
        if (strcmp(rs->headers[i].name, line) == 0) {
            size_t have = strlen(rs->headers[i].value);
            int n = snprintf(rs->headers[i].value + have, sizeof(rs->headers[i].value) - have,
                             ", %s", value);

            if (n < 0 || have + (size_t)n > BROKER_HEADER_VALUE_MAX) {
                REFUSE("the answer's header %s is over %d bytes", line, BROKER_HEADER_VALUE_MAX);
            }
            return 0;
        }
    }
    if (rs->nheaders >= rs->maxheaders) {
        REFUSE("the answer carries more headers than the broker reads");
    }
    memcpy(rs->headers[rs->nheaders].name, line, l + 1);
    memcpy(rs->headers[rs->nheaders].value, value, v + 1);
    rs->nheaders++;
    return 0;
}

/* What the head says about the body, once the head is whole. */
static int head_done(struct broker_response *rs, char *why, size_t whysz)
{
    const char *te, *cl;

    if (rs->status >= 100 && rs->status < 200 && rs->status != 101) {
        /* An interim answer: the one that counts comes after it. */
        rs->status = 0;
        rs->nheaders = 0;
        rs->chunked = 0;
        rs->content_length = -1;
        rs->head_done = 0;
        return 0;
    }
    rs->head_done = 1;
    if (rs->no_body || rs->status == 204 || rs->status == 304) {
        rs->no_body = 1;
        rs->done = 1;
        return 0;
    }
    te = broker_response_header(rs, "transfer-encoding");
    if (te != NULL) {
        if (strcasecmp(te, "chunked") != 0) {
            REFUSE("the answer's transfer-encoding is not chunked, and no other is read");
        }
        rs->chunked = 1;
        return 0;
    }
    cl = broker_response_header(rs, "content-length");
    if (cl != NULL) {
        const char *p;

        if (*cl == '\0') {
            REFUSE("the answer's content-length is empty");
        }
        for (p = cl; *p != '\0'; p++) {
            if (!digit(p) || rs->content_length > (1LL << 50)) {
                REFUSE("the answer's content-length is not a number");
            }
            rs->content_length = rs->content_length < 0 ? *p - '0'
                                                        : rs->content_length * 10 + (*p - '0');
        }
        if (rs->content_length == 0) {
            rs->done = 1;
        }
    }
    return 0;
}

static void body_put(struct broker_response *rs, const unsigned char *p, size_t n)
{
    size_t keep = n;

    if (keep > rs->body_cap - rs->body_len) {
        keep = rs->body_cap - rs->body_len;
    }
    memcpy(rs->body + rs->body_len, p, keep);
    rs->body_len += keep;
    rs->body_total += n;
    if (rs->body_total > rs->body_len) {
        rs->truncated = 1;
    }
}

/* The line `rs->line` holds, read as a chunk size or dropped as a trailer. */
static int chunk_line(struct broker_response *rs, char *why, size_t whysz)
{
    size_t i = 0, size = 0;

    if (rs->chunk_phase == 3) {
        return 0;
    }
    while (isxdigit((unsigned char)rs->line[i]) != 0 && i < 16) {
        unsigned char c = rs->line[i];
        unsigned d = c <= '9' ? (unsigned)(c - '0') : (unsigned)(tolower(c) - 'a') + 10;

        size = (size << 4) | d;
        i++;
    }
    if (i == 0 || size > (1ULL << 40)) {
        REFUSE("a chunked body that is malformed: no chunk size where one must be");
    }
    if (rs->line[i] != '\0' && rs->line[i] != ';') {
        REFUSE("a chunked body that is malformed: after the chunk size");
    }
    rs->chunk_left = size;
    rs->chunk_phase = size == 0 ? 3 : 1;
    return 0;
}

int broker_response_feed(struct broker_response *rs, const unsigned char *data, size_t n,
                         char *why, size_t whysz)
{
    size_t pos = 0, i;

    while (pos < n) {
        if (rs->done) {
            return 0;
        }
        if (!rs->head_done || (rs->chunked && (rs->chunk_phase == 0 || rs->chunk_phase == 3))) {
            /* A line at a time: one of the head's, a chunk size's, a trailer's. */
            const unsigned char *nl = memchr(data + pos, '\n', n - pos);
            size_t take = nl != NULL ? (size_t)(nl - (data + pos)) : n - pos;

            if (rs->linelen + take >= sizeof(rs->line)) {
                REFUSE("a line of the answer is over %d bytes", BROKER_HEADER_VALUE_MAX);
            }
            if (rs->head_bytes + take + 1 > BROKER_RESPONSE_HEAD_MAX) {
                REFUSE("the head of the answer is over %d bytes", BROKER_RESPONSE_HEAD_MAX);
            }
            memcpy(rs->line + rs->linelen, data + pos, take);
            rs->linelen += take;
            rs->head_bytes += take + 1;
            pos += take;
            if (nl == NULL) {
                return 0;           /* the line is not whole yet */
            }
            pos++;                  /* the newline */
            if (rs->linelen > 0 && rs->line[rs->linelen - 1] == '\r') {
                rs->linelen--;
            }
            rs->line[rs->linelen] = '\0';
            if (!rs->head_done) {
                if (rs->linelen == 0) {
                    if (head_done(rs, why, whysz) != 0) {
                        return -1;
                    }
                } else if (rs->status == 0) {
                    const char *l = (const char *)rs->line;

                    if (strncmp(l, "HTTP/1.", 7) != 0 || (l[7] != '0' && l[7] != '1') ||
                        l[8] != ' ' || !digit(l + 9) || !digit(l + 10) || !digit(l + 11) ||
                        (l[12] != '\0' && l[12] != ' ') || rs->linelen >= sizeof(rs->reason)) {
                        REFUSE("the far end's first line is not an HTTP status line");
                    }
                    for (i = 0; i < rs->linelen; i++) {
                        if (((unsigned char)l[i] < 0x20 && l[i] != '\t') || l[i] == 0x7f) {
                            REFUSE("the answer's status line holds a control character");
                        }
                    }
                    rs->status = (l[9] - '0') * 100 + (l[10] - '0') * 10 + (l[11] - '0');
                    if (l[12] == ' ') {
                        memmove(rs->reason, l + 13, rs->linelen - 13 + 1);
                    } else {
                        rs->reason[0] = '\0';
                    }
                } else {
                    if (rs->line[0] == ' ' || rs->line[0] == '\t') {
                        REFUSE("the answer folds a header line, and a fold is not read");
                    }
                    if (add_header(rs, (char *)rs->line, why, whysz) != 0) {
                        return -1;
                    }
                }
                rs->linelen = 0;
            } else {
                if (chunk_line(rs, why, whysz) != 0) {
                    return -1;
                }
                if (rs->chunk_phase == 3 && rs->linelen == 0) {
                    rs->done = 1;   /* the blank line after the last chunk */
                }
                rs->linelen = 0;
            }
            continue;
        }
        if (rs->no_body) {
            rs->done = 1;
            return 0;
        }
        if (rs->chunked) {
            if (rs->chunk_phase == 1) {
                size_t take = n - pos < rs->chunk_left ? n - pos : rs->chunk_left;

                body_put(rs, data + pos, take);
                pos += take;
                rs->chunk_left -= take;
                if (rs->chunk_left == 0) {
                    rs->chunk_phase = 2;
                }
            } else {
                /* The CRLF after a chunk's data, which may come in two reads. */
                while (rs->crlf < 2 && pos < n) {
                    if (data[pos] != (rs->crlf == 0 ? '\r' : '\n')) {
                        REFUSE("a chunked body that is malformed: after a chunk's data");
                    }
                    rs->crlf++;
                    pos++;
                }
                if (rs->crlf == 2) {
                    rs->crlf = 0;
                    rs->chunk_phase = 0;
                    if (rs->truncated && rs->body_total >= rs->body_cap + 4096) {
                        rs->done = 1;   /* cut already: the rest is not worth the run's time */
                    }
                }
            }
            continue;
        }
        {
            size_t take = n - pos;

            if (rs->content_length >= 0) {
                long long left = rs->content_length - (long long)rs->body_total;

                if ((long long)take > left) {
                    take = (size_t)left;
                }
            }
            body_put(rs, data + pos, take);
            pos += take;
            if (rs->content_length >= 0) {
                /* Past the promised end, or past the cap with more promised:
                 * the connection closes either way, and nothing is left to
                 * judge. */
                if (rs->body_total >= (size_t)rs->content_length || rs->truncated) {
                    rs->done = 1;
                }
            } else if (rs->truncated) {
                rs->done = 1;       /* past the cap of a body with no promised end */
            }
        }
    }
    return 0;
}

int broker_response_finish(struct broker_response *rs, char *why, size_t whysz)
{
    if (rs->done) {
        return 0;
    }
    if (!rs->head_done) {
        REFUSE("the far end closed before the head of its answer was whole");
    }
    if (rs->chunked || rs->content_length > 0) {
        REFUSE("the answer was cut before its promised end");
    }
    rs->done = 1;
    return 0;
}

/* ---- the call's record, and the answer's --------------------------------- */

int broker_record_has_nul(const char *record)
{
    static const char esc[] = "\\u0000";
    size_t i, j;

    if (record == NULL) {
        return 0;
    }
    for (i = 0; record[i] != '\0'; i++) {
        if (record[i] != '\\') {
            continue;
        }
        for (j = 0; j < sizeof(esc) - 1; j++) {
            if ((char)tolower((unsigned char)record[i + j]) != esc[j]) {
                break;
            }
        }
        if (j == sizeof(esc) - 1) {
            return 1;
        }
    }
    return 0;
}

int broker_request_from_json(const struct jval *root, struct broker_request *r,
                             struct broker_header *headers, size_t maxheaders,
                             char *why, size_t whysz)
{
    const struct jval *hs, *v;
    size_t n, i;

    memset(r, 0, sizeof(*r));
    if (root == NULL || !jis_obj(root)) {
        REFUSE("the call is not an object");
    }
    v = jobj_get(root, "method");
    if (v == NULL || !jis_str(v) || jstr(v, &r->method) != 0) {
        REFUSE("the call names no method");
    }
    v = jobj_get(root, "url");
    if (v == NULL || !jis_str(v) || jstr(v, &r->url) != 0) {
        REFUSE("the call names no URL");
    }
    hs = jobj_get(root, "headers");
    if (hs != NULL && !jis_null(hs)) {
        if (!jis_obj(hs)) {
            REFUSE("the call's headers are not an object");
        }
        n = jobj_len(hs);
        if (n > BROKER_HEADERS_MAX || n > maxheaders) {
            REFUSE("a request carries at most %d headers", BROKER_HEADERS_MAX);
        }
        for (i = 0; i < n; i++) {
            const char *name = jobj_key(hs, i);
            const char *value = NULL;
            char lower[BROKER_HEADER_NAME_MAX + 1];
            size_t l = strlen(name);
            size_t k;

            if (!jis_str(jobj_val(hs, i)) || jstr(jobj_val(hs, i), &value) != 0) {
                REFUSE("the header %s has no string for a value", name);
            }
            if (l == 0 || l > BROKER_HEADER_NAME_MAX) {
                REFUSE("a header's name is %d bytes at most, and never empty", BROKER_HEADER_NAME_MAX);
            }
            for (k = 0; k < l; k++) {
                if (!tchar(name[k])) {
                    REFUSE("a header's name has a character it cannot hold (byte %u)",
                           (unsigned char)name[k]);
                }
                lower[k] = (char)tolower((unsigned char)name[k]);
            }
            lower[l] = '\0';
            for (k = 0; BROKERS_OWN[k] != NULL; k++) {
                if (strcmp(lower, BROKERS_OWN[k]) == 0) {
                    REFUSE("the header %s is the broker's to write", lower);
                }
            }
            if (strlen(value) > BROKER_HEADER_VALUE_MAX) {
                REFUSE("the header %s is over %d bytes", lower, BROKER_HEADER_VALUE_MAX);
            }
            memcpy(headers[i].name, name, l + 1);
            memcpy(headers[i].value, value, strlen(value) + 1);
        }
        r->headers = headers;
        r->nheaders = n;
    }
    v = jobj_get(root, "body");
    if (v != NULL && !jis_null(v)) {
        if (!jis_str(v) || jstr(v, &r->body) != 0) {
            REFUSE("the call's body is not a string");
        }
        r->body_len = strlen(r->body);
    }
    return 0;
}

int broker_answer_json(const struct broker_answer *ans, char *out, size_t outsz,
                       char *why, size_t whysz)
{
    static const char hex[] = "0123456789abcdef";
    struct jbuf b;
    size_t n, i, room;
    int truncated;

    if (outsz < 64) {
        REFUSE("nowhere to write the answer");
    }
    if (ans->body_len > 0 && memchr(ans->body, '\0', ans->body_len) != NULL) {
        REFUSE("the answer's body holds a NUL byte: the broker carries text");
    }
    jb_init(&b);
    jb_lit(&b, ",");                /* the members follow the answer's ok */
    jb_kv_int(&b, "status", ans->status);
    jb_key(&b, "headers");
    jb_obj(&b);
    for (i = 0; i < ans->nheaders; i++) {
        jb_key(&b, ans->headers[i].name);
        jb_str(&b, ans->headers[i].value);
    }
    jb_obj_end(&b);
    jb_kv_str(&b, "url", ans->url);
    if (ans->tls_used && !ans->tls_verified) {
        jb_kv_bool(&b, "tls_unverified", 1);
        jb_kv_str(&b, "tls_sha256", ans->tls_sha256);
    }
    jb_key(&b, "body");
    jb_lit(&b, "\"");
    /* What is left, less the body's closing quote and the pair that says
     * whether the body was cut. */
    room = outsz > 32 ? outsz - 32 : 0;
    truncated = ans->truncated;
    for (i = 0; i < ans->body_len && b.err == 0; i++) {
        unsigned char c = ans->body[i];
        char esc[7];
        size_t el;

        switch (c) {
        case '"': memcpy(esc, "\\\"", 3); el = 2; break;
        case '\\': memcpy(esc, "\\\\", 3); el = 2; break;
        case '\n': memcpy(esc, "\\n", 3); el = 2; break;
        case '\r': memcpy(esc, "\\r", 3); el = 2; break;
        case '\t': memcpy(esc, "\\t", 3); el = 2; break;
        case '\b': memcpy(esc, "\\b", 3); el = 2; break;
        case '\f': memcpy(esc, "\\f", 3); el = 2; break;
        default:
            if (c < 0x20) {
                esc[0] = '\\';
                esc[1] = 'u';
                esc[2] = '0';
                esc[3] = '0';
                esc[4] = hex[(c >> 4) & 0xF];
                esc[5] = hex[c & 0xF];
                esc[6] = '\0';
                el = 6;
            } else {
                esc[0] = (char)c;
                esc[1] = '\0';
                el = 1;
            }
            break;
        }
        if (b.len + el > room) {
            truncated = 1;          /* the record's end: the rest is not carried */
            break;
        }
        jb_raw(&b, esc, el);
    }
    jb_lit(&b, "\"");
    jb_kv_bool(&b, "truncated", truncated);
    n = b.err != 0 ? outsz : strlen(jb_cstr(&b));
    if (n >= outsz) {
        jb_free(&b);
        REFUSE("the answer's head does not fit one record");
    }
    memcpy(out, jb_cstr(&b), n + 1);
    jb_free(&b);
    return 0;
}

/* ---- eap: the frame (the design's 9.3) ----------------------------------- */

#define EAPOL_TYPE_HI 0x88
#define EAPOL_TYPE_LO 0x8e
#define ETH_HEADER 14

void broker_eap_group(unsigned char mac[6])
{
    static const unsigned char pae[6] = {0x01, 0x80, 0xc2, 0x00, 0x00, 0x03};

    memcpy(mac, pae, 6);
}

size_t broker_eap_frame_build(unsigned char *out, size_t outsz, const unsigned char *body, size_t len,
                              const unsigned char own[6], const unsigned char dst[6],
                              char *why, size_t whysz)
{
    size_t n;

    if (len < 4) {
        snprintf(why, whysz, "an EAPOL body is at least 4 bytes: the version, the type and the length");
        return (size_t)-1;
    }
    if (len > BROKER_EAP_BODY_MAX) {
        snprintf(why, whysz, "an EAPOL body is at most %d bytes, not %lu", BROKER_EAP_BODY_MAX,
                 (unsigned long)len);
        return (size_t)-1;
    }
    n = ETH_HEADER + len;
    if (n < BROKER_EAP_FRAME_MIN) {
        n = BROKER_EAP_FRAME_MIN;
    }
    if (outsz < n) {
        snprintf(why, whysz, "the frame needs %lu bytes and has %lu", (unsigned long)n,
                 (unsigned long)outsz);
        return (size_t)-1;
    }
    memcpy(out, dst, 6);
    memcpy(out + 6, own, 6);
    out[12] = EAPOL_TYPE_HI;
    out[13] = EAPOL_TYPE_LO;
    memcpy(out + ETH_HEADER, body, len);
    if (n > ETH_HEADER + len) {
        memset(out + ETH_HEADER + len, 0, n - ETH_HEADER - len);
    }
    return n;
}

int broker_eap_frame_take(const unsigned char *frame, size_t len, const unsigned char own[6],
                          const unsigned char **body, unsigned char src[6], char *why, size_t whysz)
{
    static const unsigned char all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    unsigned char group[6];
    size_t n;
    unsigned want;

    /* A frame with no whole EAPOL header is not one to read a length from. */
    if (len < ETH_HEADER + 4 || frame[12] != EAPOL_TYPE_HI || frame[13] != EAPOL_TYPE_LO) {
        return 0;
    }
    broker_eap_group(group);
    if (memcmp(frame, group, 6) != 0 && memcmp(frame, own, 6) != 0 && memcmp(frame, all, 6) != 0) {
        return 0;
    }
    n = len - ETH_HEADER;
    if (n > BROKER_EAP_BODY_MAX) {
        snprintf(why, whysz, "a frame came with a body of %lu bytes, more than the %d one body may be",
                 (unsigned long)n, BROKER_EAP_BODY_MAX);
        return -1;
    }
    want = ((unsigned)frame[ETH_HEADER + 2] << 8) | frame[ETH_HEADER + 3];
    if (4 + want <= n) {
        n = 4 + want;
    }
    memcpy(src, frame + 6, 6);
    *body = frame + ETH_HEADER;
    return (int)n;
}
/* pluginbroker.c - the half that speaks: over the link's device, and nowhere
 * else. The rules are in the header; the pure half judges, this one asks. */

#include "pluginbroker.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <signal.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#define HTTP_REFUSED "http_refused"
#define CLOCK_UNSYNCED "clock_unsynced"

/* Every refusal says why, in the caller's buffer; the caller sets the code. */
#undef REFUSE
#define REFUSE(...)                                                             \
    do {                                                                        \
        snprintf(why, whysz, __VA_ARGS__);                                      \
        goto refused;                                                           \
    } while (0)

/* A read buffer: what comes off the socket before the parser sees it. */
#define BROKER_READ_BYTES 16384

static long long now_ms(void)
{
    struct timespec t;

    (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static const char *ip_text(uint32_t addr, char out[INET_ADDRSTRLEN])
{
    struct in_addr a;

    a.s_addr = htonl(addr);
    if (inet_ntop(AF_INET, &a, out, INET_ADDRSTRLEN) == NULL) {
        snprintf(out, INET_ADDRSTRLEN, "?");
    }
    return out;
}

/* Wait for `events` on `fd` until `deadline`. 0 when the next call will not
 * block; -1 and ETIMEDOUT when the time is gone. An error on the socket is
 * left for the call that follows to report. */
static int wait_fd(int fd, short events, long long deadline)
{
    for (;;) {
        struct pollfd pfd;
        long long left = deadline - now_ms();
        int rc;

        if (left <= 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        pfd.fd = fd;
        pfd.events = events;
        pfd.revents = 0;
        rc = poll(&pfd, 1, left > INT_MAX ? INT_MAX : (int)left);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc <= 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        return 0;
    }
}

/* A socket that cannot leave the link: bound to the link's device, and to its
 * address when it has one (rule 1). */
static int link_socket(const struct broker_net *net, int type)
{
    struct sockaddr_in sa;
    int fd;

    fd = socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, net->device,
                   (socklen_t)strlen(net->device) + 1) != 0) {
        (void)close(fd);
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    if (net->have_address) {
        sa.sin_addr.s_addr = htonl(net->address);
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        (void)close(fd);
        return -1;
    }
    return fd;
}

/* ---- rule 5: the link's own resolvers ------------------------------------ */

/* One A query, to each of the link's resolvers in turn until one answers.
 * The query is made once: the id, and so the answer, is this call's own. */
static int resolve_name(const struct broker_net *net, const char *name, long long deadline,
                        struct broker_dns_answer *ans, char *why, size_t whysz)
{
    unsigned char query[512], answer[4096], id[2];
    int qlen, i;

    if (net->ndns == 0) {
        REFUSE("the link has no resolver, so the name %s cannot be looked up", name);
    }
    if (getrandom(id, sizeof(id), 0) != (ssize_t)sizeof(id)) {
        REFUSE("no id for a query could be drawn: %s", strerror(errno));
    }
    qlen = broker_dns_query(query, sizeof(query), name,
                            ((unsigned)id[0] << 8) | id[1]);
    if (qlen < 0) {
        REFUSE("the name %s cannot be asked of a resolver", name);
    }
    for (i = 0; i < net->ndns; i++) {
        struct sockaddr_in sa, from;
        socklen_t flen;
        long long until;
        int fd;

        fd = link_socket(net, SOCK_DGRAM);
        if (fd < 0) {
            REFUSE("the link's socket could not be made: %s", strerror(errno));
        }
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        if (inet_pton(AF_INET, net->dns[i], &sa.sin_addr) != 1) {
            (void)close(fd);
            continue;
        }
        if (sendto(fd, query, (size_t)qlen, 0, (struct sockaddr *)&sa, sizeof(sa)) != qlen) {
            (void)close(fd);
            continue;               /* this one cannot be asked: the next */
        }
        /* What is left of the request's time, shared with the resolvers after
         * this one. */
        until = now_ms() + (deadline - now_ms()) / (net->ndns - i);
        for (;;) {
            ssize_t n;

            if (wait_fd(fd, POLLIN, until) != 0) {
                break;              /* not in time: the next resolver */
            }
            flen = sizeof(from);
            n = recvfrom(fd, answer, sizeof(answer), 0, (struct sockaddr *)&from, &flen);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN) {
                    continue;
                }
                break;
            }
            /* Only the resolver asked, on its port, with this query's id. A
             * late answer to another query, or one from elsewhere, is dropped. */
            if (n < 12 || from.sin_family != AF_INET || from.sin_port != htons(53) ||
                from.sin_addr.s_addr != sa.sin_addr.s_addr || answer[0] != id[0] ||
                answer[1] != id[1]) {
                continue;
            }
            if (broker_dns_parse(answer, (size_t)n, ((unsigned)id[0] << 8) | id[1], name, ans,
                                 why, whysz) != 0) {
                (void)close(fd);
                goto refused;
            }
            (void)close(fd);
            return 0;
        }
        (void)close(fd);
    }
    REFUSE("no resolver of the link answered for %s in time", name);

refused:
    return -1;
}

/* ---- the wire: plain, or TLS --------------------------------------------- */

struct wire {
    int fd;
    SSL *ssl;
};

static int tls_reason(char *out, size_t outsz)
{
    unsigned long e = ERR_peek_last_error();
    const char *r = e != 0 ? ERR_reason_error_string(e) : NULL;

    snprintf(out, outsz, "%s", r != NULL ? r : "an error OpenSSL does not name");
    return 0;
}

/* `n` bytes, or a refusal. The far end going away is an error here, never a
 * signal: SIGPIPE is ignored for the length of a request. */
static int wire_write(struct wire *w, const void *buf, size_t n, long long deadline,
                      char *why, size_t whysz)
{
    const unsigned char *p = buf;
    char reason[128];

    while (n > 0) {
        ssize_t k;

        if (w->ssl == NULL) {
            k = send(w->fd, p, n, MSG_NOSIGNAL);
            if (k < 0 && (errno == EINTR || errno == EAGAIN)) {
                k = -2;
            }
        } else {
            ERR_clear_error();
            k = SSL_write(w->ssl, p, (int)(n > INT_MAX ? INT_MAX : n));
            if (k <= 0) {
                int err = SSL_get_error(w->ssl, (int)k);

                if (err == SSL_ERROR_WANT_READ) {
                    if (wait_fd(w->fd, POLLIN, deadline) != 0) {
                        REFUSE("the link took too long to take the request");
                    }
                    continue;
                }
                if (err == SSL_ERROR_WANT_WRITE) {
                    k = -2;
                } else {
                    (void)tls_reason(reason, sizeof(reason));
                    REFUSE("the request could not be sent over TLS: %s", reason);
                }
            }
        }
        if (k == -2) {
            if (wait_fd(w->fd, POLLOUT, deadline) != 0) {
                REFUSE("the link took too long to take the request");
            }
            continue;
        }
        if (k <= 0) {
            REFUSE("the request could not be sent: %s",
                   k < 0 ? strerror(errno) : "the far end closed the link");
        }
        p += k;
        n -= (size_t)k;
    }
    return 0;

refused:
    return -1;
}

/* What came: more than 0 bytes, 0 at the far end's close, -1 on a refusal. */
static int wire_read(struct wire *w, void *buf, size_t cap, long long deadline,
                     char *why, size_t whysz)
{
    for (;;) {
        ssize_t k;
        char reason[128];

        if (w->ssl == NULL) {
            k = recv(w->fd, buf, cap, 0);
            if (k < 0 && (errno == EINTR || errno == EAGAIN)) {
                k = -2;
            } else if (k < 0) {
                REFUSE("the answer could not be read: %s", strerror(errno));
            }
        } else {
            ERR_clear_error();
            k = SSL_read(w->ssl, buf, (int)(cap > INT_MAX ? INT_MAX : cap));
            if (k < 0) {
                int err = SSL_get_error(w->ssl, (int)k);

                if (err == SSL_ERROR_WANT_READ) {
                    k = -2;
                } else if (err == SSL_ERROR_WANT_WRITE) {
                    if (wait_fd(w->fd, POLLOUT, deadline) != 0) {
                        REFUSE("the link took too long to answer");
                    }
                    continue;
                } else if (err == SSL_ERROR_ZERO_RETURN ||
                           (err == SSL_ERROR_SYSCALL && errno == 0)) {
                    return 0;       /* closed: cleanly, or without the courtesy */
                } else {
                    (void)tls_reason(reason, sizeof(reason));
                    REFUSE("the answer could not be read over TLS: %s", reason);
                }
            }
        }
        if (k == -2) {
            if (wait_fd(w->fd, POLLIN, deadline) != 0) {
                REFUSE("the link took too long to answer");
            }
            continue;
        }
        return k > 0 ? (int)k : 0;
    }

refused:
    return -1;
}

/* One context a process, for each way a certificate is treated: the trust
 * store is read once, not for every request of a run. */
static struct {
    int verified;
    char ca[512];
    SSL_CTX *ctx;
} g_tls;

/* Rule 8 and the clock rule. `*verified` says whether the certificate was
 * checked; when it was not, `sha` holds its digest for the audit row. */
static int tls_connect(struct wire *w, const struct broker_url *u, const struct broker_rules *rules,
                       long long deadline, int *verified, char sha[65], char *why, size_t whysz)
{
    char reason[160];
    X509_VERIFY_PARAM *param;
    const char *host = u->host;
    SSL *ssl;
    int rc;

    *verified = rules->clock_synced;
    if (g_tls.ctx == NULL || g_tls.verified != *verified ||
        (*verified && strcmp(g_tls.ca, rules->ca_file != NULL ? rules->ca_file : "") != 0)) {
        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());

        if (ctx == NULL) {
            REFUSE("TLS could not start");
        }
        (void)SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);
        if (*verified) {
            SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
            ERR_clear_error();
            if (rules->ca_file == NULL ||
                SSL_CTX_load_verify_locations(ctx, rules->ca_file, NULL) != 1) {
                (void)tls_reason(reason, sizeof(reason));
                SSL_CTX_free(ctx);
                REFUSE("the image's trust store (%s) cannot be read: %s",
                       rules->ca_file != NULL ? rules->ca_file : "-", reason);
            }
        } else {
            SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
        }
        SSL_CTX_free(g_tls.ctx);
        g_tls.ctx = ctx;
        g_tls.verified = *verified;
        snprintf(g_tls.ca, sizeof(g_tls.ca), "%s", rules->ca_file != NULL ? rules->ca_file : "");
    }
    ssl = SSL_new(g_tls.ctx);
    if (ssl == NULL || SSL_set_fd(ssl, w->fd) != 1) {
        SSL_free(ssl);
        REFUSE("TLS could not start");
    }
    param = SSL_get0_param(ssl);
    if (!u->is_literal) {
        (void)SSL_set_tlsext_host_name(ssl, host);
    }
    if (*verified) {
        /* The name asked for is the name the certificate must carry - or the
         * address, when an address was asked for. */
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (u->is_literal ? X509_VERIFY_PARAM_set1_ip_asc(param, host) != 1
                          : X509_VERIFY_PARAM_set1_host(param, host, 0) != 1) {
            SSL_free(ssl);
            REFUSE("the name %s cannot be checked against a certificate", host);
        }
    }
    for (;;) {
        ERR_clear_error();
        rc = SSL_connect(ssl);
        if (rc == 1) {
            break;
        }
        rc = SSL_get_error(ssl, rc);
        if (rc == SSL_ERROR_WANT_READ) {
            if (wait_fd(w->fd, POLLIN, deadline) != 0) {
                SSL_free(ssl);
                REFUSE("the TLS handshake with %s took too long", host);
            }
        } else if (rc == SSL_ERROR_WANT_WRITE) {
            if (wait_fd(w->fd, POLLOUT, deadline) != 0) {
                SSL_free(ssl);
                REFUSE("the TLS handshake with %s took too long", host);
            }
        } else if (*verified && SSL_get_verify_result(ssl) != X509_V_OK) {
            /* Named before OpenSSL's own error: "not trusted" is what
             * happened, "certificate verify failed" is only how it looks. */
            snprintf(why, whysz, "the certificate of %s is not trusted: %s", host,
                     X509_verify_cert_error_string(SSL_get_verify_result(ssl)));
            ERR_clear_error();
            SSL_free(ssl);
            goto refused;
        } else {
            (void)tls_reason(reason, sizeof(reason));
            SSL_free(ssl);
            REFUSE("the TLS handshake with %s failed: %s", host, reason);
        }
    }
    if (*verified && SSL_get_verify_result(ssl) != X509_V_OK) {
        snprintf(why, whysz, "the certificate of %s is not trusted: %s", host,
                 X509_verify_cert_error_string(SSL_get_verify_result(ssl)));
        SSL_free(ssl);
        goto refused;
    }
    if (!*verified) {
        /* The certificate was not checked; its digest is still the row's. */
        X509 *cert = SSL_get1_peer_certificate(ssl);
        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned int n = 0;

        if (cert == NULL || X509_digest(cert, EVP_sha256(), md, &n) != 1 || n != 32) {
            X509_free(cert);
            SSL_free(ssl);
            REFUSE("%s showed no certificate whose digest could be taken", host);
        }
        X509_free(cert);
        for (n = 0; n < 32; n++) {
            snprintf(sha + n * 2, 3, "%02x", md[n]);
        }
    }
    w->ssl = ssl;
    return 0;

refused:
    return -1;
}

static void wire_close(struct wire *w)
{
    if (w->ssl != NULL) {
        SSL_free(w->ssl);
        w->ssl = NULL;
    }
    if (w->fd >= 0) {
        (void)close(w->fd);
        w->fd = -1;
    }
}

/* ---- one request ---------------------------------------------------------- */

int broker_http(const struct broker_net *net, const struct broker_request *req,
                const struct broker_rules *rules, struct broker_answer *ans,
                char *code, size_t codesz, char *why, size_t whysz)
{
    static const char *const METHODS[] = { "GET", "HEAD", "POST", "PUT", "DELETE", NULL };
    struct broker_url u;
    struct broker_dns_answer found;
    struct broker_response rs;
    struct wire w;
    struct sigaction ignore, old;
    static char request[BROKER_REQUEST_BYTES + 1];   /* the call's own: nothing is left behind */
    unsigned char buf[BROKER_READ_BYTES];
    struct broker_header *headers;
    unsigned char *body;
    size_t body_cap;
    char ip[INET_ADDRSTRLEN], sha[65] = "";
    long long deadline;
    uint32_t chosen = 0;
    int fd = -1, tls_verified = 0, is_head = 0, ok = 0, i;

    /* A far end that goes away is an error of the request, never a signal
     * that ends the runner: SIGPIPE is ignored for the length of one. */
    memset(&ignore, 0, sizeof(ignore));
    memset(&old, 0, sizeof(old));
    ignore.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &ignore, &old);

    /* The answer goes into the room the caller named: nothing of this call
     * outlives it, and nothing is left behind. */
    headers = ans->headers;
    body = ans->body;
    body_cap = ans->body_cap;
    memset(ans, 0, sizeof(*ans));
    memset(&found, 0, sizeof(found));
    memset(&w, 0, sizeof(w));
    w.fd = -1;
    for (i = 0; METHODS[i] != NULL; i++) {
        ok = ok || (req->method != NULL && strcmp(req->method, METHODS[i]) == 0);
        is_head = is_head || (req->method != NULL && strcmp(req->method, "HEAD") == 0);
    }
    if (!ok) {
        REFUSE("the method is not one of GET, HEAD, POST, PUT and DELETE");
    }
    /* The clock rule comes before any socket is made: before v5timed has set
     * the clock no certificate can be checked, so https is refused - unless
     * the manifest asks for the request to go ahead unverified. */
    if (broker_url_parse(req->url, &u, why, whysz) != 0) {
        goto refused;
    }
    if (u.scheme == BROKER_HTTPS && !rules->clock_synced) {
        if (!rules->tls_unsynced) {
            snprintf(why, whysz,
                     "the clock is not set, so the certificate of %s cannot be checked", u.host);
            snprintf(code, codesz, "%s", CLOCK_UNSYNCED);
            goto cleanup;
        }
    }
    if (net->device[0] == '\0') {
        REFUSE("the link has no device to send over");
    }
    deadline = now_ms() + (rules->timeout_ms > 0 ? rules->timeout_ms : BROKER_HTTP_MS);

    /* Rule 5: a literal is its own answer; a name is resolved once. */
    if (u.is_literal) {
        found.n = 1;
        found.addr[0] = u.literal;
    } else if (resolve_name(net, u.host, deadline, &found, why, whysz) != 0) {
        goto refused;
    }
    /* Rule 3: the first address that may be reached. None may: the first
     * one's reason is the refusal. */
    for (i = 0; i < found.n; i++) {
        char then[BROKER_WHY_MAX];

        if (broker_address_check(net, found.addr[i], then, sizeof(then)) == 0) {
            chosen = found.addr[i];
            break;
        }
        if (i == 0) {
            if (u.is_literal) {
                snprintf(why, whysz, "%s %s", ip_text(found.addr[0], ip), then);
            } else {
                snprintf(why, whysz, "the name %s resolves to %s, which %s", u.host,
                         ip_text(found.addr[0], ip), then);
            }
        }
    }
    if (chosen == 0) {
        goto refused;
    }

    if (headers == NULL || body == NULL || body_cap == 0) {
        REFUSE("the broker was given no room for an answer");
    }
    if (broker_request_render(req, &u, request, BROKER_REQUEST_BYTES + 1, why, whysz) != 0) {
        goto refused;
    }

    fd = link_socket(net, SOCK_STREAM);
    if (fd < 0) {
        REFUSE("the link's socket could not be made: %s", strerror(errno));
    }
    w.fd = fd;
    {
        struct sockaddr_in sa;
        int err = 0;
        socklen_t el = sizeof(err);

        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((unsigned)u.port);
        sa.sin_addr.s_addr = htonl(chosen);
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            if (errno != EINPROGRESS) {
                REFUSE("the connection to %s:%d could not be made: %s",
                       ip_text(chosen, ip), u.port, strerror(errno));
            }
            if (wait_fd(fd, POLLOUT, deadline) != 0) {
                REFUSE("the connection to %s:%d took too long", ip_text(chosen, ip), u.port);
            }
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0) {
                err = errno;
            }
            if (err != 0) {
                REFUSE("the connection to %s:%d failed: %s", ip_text(chosen, ip), u.port,
                       strerror(err));
            }
        }
    }
    /* The connection goes to the address that was checked - never through a
     * second lookup, which could answer differently. */
    if (u.scheme == BROKER_HTTPS) {
        if (tls_connect(&w, &u, rules, deadline, &tls_verified, sha, why, whysz) != 0) {
            goto refused;
        }
    }
    if (wire_write(&w, request, strlen(request), deadline, why, whysz) != 0) {
        goto refused;
    }

    broker_response_init(&rs, is_head, headers, BROKER_ANSWER_HEADERS_MAX, body, body_cap);
    for (;;) {
        int n = wire_read(&w, buf, sizeof(buf), deadline, why, whysz);

        if (n < 0) {
            goto refused;
        }
        if (n == 0) {
            if (broker_response_finish(&rs, why, whysz) != 0) {
                goto refused;
            }
            break;
        }
        if (broker_response_feed(&rs, buf, (size_t)n, why, whysz) != 0) {
            goto refused;
        }
        if (rs.done) {
            break;
        }
    }

    ans->status = rs.status;
    ans->headers = headers;
    ans->nheaders = rs.nheaders;
    ans->body = body;
    ans->body_len = rs.body_len;
    ans->truncated = rs.truncated;
    ans->tls_used = u.scheme == BROKER_HTTPS;
    ans->tls_verified = u.scheme == BROKER_HTTPS && tls_verified;
    memcpy(ans->tls_sha256, sha, sizeof(ans->tls_sha256));
    snprintf(ans->url, sizeof(ans->url), "%s", req->url != NULL ? req->url : "");
    wire_close(&w);
    (void)sigaction(SIGPIPE, &old, NULL);
    return 0;

refused:
    snprintf(code, codesz, "%s", HTTP_REFUSED);
cleanup:
    wire_close(&w);
    (void)sigaction(SIGPIPE, &old, NULL);
    return -1;
}

/* ---- eap: the link's wire (the design's 9.3) ------------------------------ */

#define EAP_REFUSED "eap_refused"
/* A frame as the wire gives it: the most a body may be, the FCS a driver may
 * leave on, and room to see that there was more than one body's worth. */
#define EAP_WIRE_ROOM (ETH_HEADER + BROKER_EAP_BODY_MAX + 4 + 64)

void broker_eap_init(struct broker_eap *e)
{
    memset(e, 0, sizeof(*e));
    e->fd = -1;
}

void broker_eap_close(struct broker_eap *e)
{
    if (e->fd >= 0) {
        (void)close(e->fd);
    }
    broker_eap_init(e);
}

int broker_eap_open(struct broker_eap *e, const struct broker_net *net, char *why, size_t whysz)
{
    struct sockaddr_ll sll;
    struct ifreq ifr;
    unsigned int ifindex;
    int fd;

    if (e->fd >= 0) {
        return 0;
    }
    if (net->device[0] == '\0') {
        snprintf(why, whysz, "the link has no device to send EAPOL on");
        return -1;
    }
    if (strlen(net->device) >= IFNAMSIZ) {
        snprintf(why, whysz, "%s is longer than a device's name", net->device);
        return -1;
    }
    ifindex = if_nametoindex(net->device);
    if (ifindex == 0) {
        snprintf(why, whysz, "the link's device %s is not there, so no EAPOL frame can leave",
                 net->device);
        return -1;
    }
    /* No protocol until the bind names both the device and EAPOL: a socket
     * opened for a protocol hears every device's frames of it until then. The
     * socket hears what the device receives, and nothing the box sends: the
     * kernel hands outgoing frames only to the taps opened for every protocol. */
    fd = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(why, whysz, "no packet socket can be made for %s: %s", net->device, strerror(errno));
        return -1;
    }
    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.ifr_name, net->device, strlen(net->device) + 1);
    if (ioctl(fd, SIOCGIFHWADDR, &ifr) != 0) {
        snprintf(why, whysz, "the address of %s cannot be read: %s", net->device, strerror(errno));
        (void)close(fd);
        return -1;
    }
    if (ifr.ifr_hwaddr.sa_family != ARPHRD_ETHER) {
        snprintf(why, whysz, "eap is for a wire link, and %s is not an Ethernet device", net->device);
        (void)close(fd);
        return -1;
    }
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_PAE);
    sll.sll_ifindex = (int)ifindex;
    if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
        snprintf(why, whysz, "the packet socket would not bind to %s: %s", net->device,
                 strerror(errno));
        (void)close(fd);
        return -1;
    }
    e->fd = fd;
    e->ifindex = (int)ifindex;
    snprintf(e->device, sizeof(e->device), "%s", net->device);
    memcpy(e->own, ifr.ifr_hwaddr.sa_data, 6);
    e->have_peer = 0;
    return 0;
}

int broker_eap_send(struct broker_eap *e, const unsigned char *body, size_t len,
                    char *why, size_t whysz)
{
    unsigned char frame[BROKER_EAP_FRAME_MAX];
    struct sockaddr_ll sll;
    unsigned char group[6];
    const unsigned char *dst;
    ssize_t n;
    size_t flen;

    if (e->fd < 0) {
        snprintf(why, whysz, "the link's wire is not open");
        return -1;
    }
    if (e->have_peer) {
        dst = e->peer;              /* a reply goes to the address the frame came from */
    } else {
        broker_eap_group(group);
        dst = group;                /* nothing has come yet: the group address */
    }
    flen = broker_eap_frame_build(frame, sizeof(frame), body, len, e->own, dst, why, whysz);
    if (flen == (size_t)-1) {
        return -1;
    }
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_ifindex = e->ifindex;
    sll.sll_halen = 6;
    memcpy(sll.sll_addr, dst, 6);
    do {
        n = sendto(e->fd, frame, flen, 0, (struct sockaddr *)&sll, sizeof(sll));
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        snprintf(why, whysz, "the frame did not leave on %s: %s", e->device, strerror(errno));
        return -1;
    }
    if ((size_t)n != flen) {
        snprintf(why, whysz, "the frame was cut on %s: %ld of %lu bytes", e->device, (long)n,
                 (unsigned long)flen);
        return -1;
    }
    return 0;
}

int broker_eap_recv(struct broker_eap *e, unsigned char *body, size_t cap, long timeout_ms,
                    char *why, size_t whysz)
{
    static unsigned char frame[EAP_WIRE_ROOM];
    long long deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 0);

    if (e->fd < 0) {
        snprintf(why, whysz, "the link's wire is not open");
        return -1;
    }
    for (;;) {
        struct sockaddr_ll sll;
        const unsigned char *from;
        unsigned char src[6];
        socklen_t alen;
        ssize_t n;
        int k;

        if (wait_fd(e->fd, POLLIN, deadline) != 0) {
            if (errno == ETIMEDOUT) {
                return 0;
            }
            snprintf(why, whysz, "%s cannot be read: %s", e->device, strerror(errno));
            return -1;
        }
        alen = sizeof(sll);
        memset(&sll, 0, sizeof(sll));
        n = recvfrom(e->fd, frame, sizeof(frame), 0, (struct sockaddr *)&sll, &alen);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            snprintf(why, whysz, "%s cannot be read: %s", e->device, strerror(errno));
            return -1;
        }
        /* Nothing sent by the box comes back here: the kernel hands a device's
         * outgoing frames only to the taps opened for every protocol, never to
         * a socket bound to one (measured 2026-12-05, Linux 6.18 under WSL2). */
        k = broker_eap_frame_take(frame, (size_t)n, e->own, &from, src, why, whysz);
        if (k <= 0) {
            continue;               /* not one to pass: the wait goes on */
        }
        if ((size_t)k > cap) {
            snprintf(why, whysz, "a body of %d bytes came, more than the %lu held for one", k,
                     (unsigned long)cap);
            return -1;
        }
        memcpy(body, from, (size_t)k);
        memcpy(e->peer, src, 6);
        e->have_peer = 1;
        return k;
    }
}
