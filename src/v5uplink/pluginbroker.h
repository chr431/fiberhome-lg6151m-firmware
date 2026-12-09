/* pluginbroker - the runner's HTTP for a plugin (ADR-0054, section 9.1).
 *
 * A plugin never opens a socket. It asks, and the broker sends the request
 * over the link's own device - never by the bearer, the LAN or the USB link
 * - to a destination the rule below allows, and hands back the answer.
 *
 * The module is two halves. The pure half judges - a URL, an address, a
 * resolver's answer, a request the plugin wrote, a response the far end sent -
 * and needs no privilege and no network: the suite judges it with texts. The
 * other half speaks: sockets bound to the link's device, the link's own
 * resolvers, TLS through the image's trust store.
 *
 * The rules, as the design has them:
 *  - over the link, and only over it;
 *  - http and https only: userinfo, another scheme or a fragment is refused;
 *  - any destination but the box's own addresses, the network model's
 *    subnets, the bearer's subnet, 0.0.0.0/8, broadcast, link-local, loopback
 *    and multicast - the link's own address and gateway excepted, for a
 *    portal lives there;
 *  - no IPv6: a bracketed literal is refused, so is a name with only AAAA
 *    answers, and an IPv4 address in its IPv6-mapped form is that IPv4
 *    address to the rule above;
 *  - a name is resolved once, by the link's own resolvers, and the connection
 *    goes to the address that was checked, with the name as Host and as SNI;
 *  - a redirect is an answer, not an order;
 *  - HTTP/1.1, no proxy, no CONNECT; a chunked body is decoded, a malformed
 *    one is refused;
 *  - TLS is verified against the image's trust store - unless the clock is
 *    not set and the manifest asks for the request to go ahead unverified.
 *
 * Original code, MIT.
 */
#ifndef PLUGINBROKER_H
#define PLUGINBROKER_H

#include <stddef.h>
#include <stdint.h>

#define BROKER_DEVICE_MAX 32        /* a device's name, with its NUL */
#define BROKER_DNS_MAX 4
#define BROKER_SUBNETS_MAX 24
#define BROKER_OWN_MAX 32
#define BROKER_URL_MAX 2048
#define BROKER_HOST_MAX 253
#define BROKER_PATH_MAX 1024
#define BROKER_WHY_MAX 256          /* a refusal's text */

#define BROKER_HEADERS_MAX 32       /* a request's, as the plugin wrote them */
#define BROKER_HEADER_NAME_MAX 64
#define BROKER_HEADER_VALUE_MAX 512
#define BROKER_REQUEST_BYTES 16384  /* a request's headers and body together */
#define BROKER_ANSWER_HEADERS_MAX 64
#define BROKER_RESPONSE_HEAD_MAX 16384
#define BROKER_BODY_BYTES 65536     /* an answer's body, kept */
#define BROKER_HTTP_MS 8000         /* one request's whole time */

#define BROKER_ANSWERS_MAX 8        /* the addresses one answer may give */

struct jval;                        /* netjson's parsed value */

/* An address is a uint32_t in host byte order, everywhere in this module. */
struct broker_subnet {
    uint32_t net;
    uint32_t mask;
    char why[64];
};

/* What the broker needs to know of the link and of the box, gathered by the
 * runner before the host starts and changed by nobody after. */
struct broker_net {
    char device[BROKER_DEVICE_MAX];
    int have_address;
    uint32_t address;
    int prefix;
    int have_gateway;
    uint32_t gateway;
    char dns[BROKER_DNS_MAX][16];   /* the link's own resolvers, as text */
    int ndns;
    uint32_t own[BROKER_OWN_MAX];   /* every IPv4 address of the box */
    char own_name[BROKER_OWN_MAX][BROKER_DEVICE_MAX];
    int nown;
    struct broker_subnet refused[BROKER_SUBNETS_MAX];
    int nrefused;
};

enum broker_scheme { BROKER_HTTP = 0, BROKER_HTTPS = 1 };

struct broker_url {
    int scheme;
    char host[BROKER_HOST_MAX + 1]; /* as written: a name, or an IPv4 literal */
    int port;
    char path[BROKER_PATH_MAX + 1]; /* "/" and what follows, as written */
    int is_literal;
    uint32_t literal;
};

struct broker_dns_answer {
    uint32_t addr[BROKER_ANSWERS_MAX];
    int n;
};

struct broker_header {
    char name[BROKER_HEADER_NAME_MAX + 1];
    char value[BROKER_HEADER_VALUE_MAX + 1];
};

struct broker_request {
    const char *method;
    const char *url;
    const struct broker_header *headers;
    size_t nheaders;
    const char *body;               /* text: a NUL is refused */
    size_t body_len;
};

/* The parser's place in a response. The caller feeds what the socket gave
 * and reads the fields once `done`. */
struct broker_response {
    int status;
    char reason[BROKER_HEADER_VALUE_MAX + 1];
    struct broker_header *headers;  /* the caller's array, names lower-case */
    size_t nheaders;
    size_t maxheaders;
    unsigned char *body;            /* the caller's buffer: the first bytes */
    size_t body_len;                /* kept */
    size_t body_cap;
    size_t body_total;              /* seen */
    int truncated;
    int done;
    int head_done;
    int no_body;                    /* HEAD, or a status that has none */
    int chunked;
    long long content_length;       /* -1 when none was promised */
    unsigned char line[BROKER_HEADER_VALUE_MAX + 3];
    size_t linelen;
    size_t head_bytes;
    int chunk_phase;                /* 0 size line, 1 data, 2 its CRLF, 3 trailers */
    size_t chunk_left;
    int crlf;                       /* the CRLF after a chunk: how much of it came */
};

/* The rules a run carries. */
struct broker_rules {
    int clock_synced;
    int tls_unsynced;               /* the manifest's opt-in, for an unset clock */
    const char *ca_file;            /* the image's trust store */
    long timeout_ms;                /* one request's whole time */
};

/* An answer. The caller names the room before the call - a header array of
 * BROKER_ANSWER_HEADERS_MAX entries, and a body buffer with its room - and the
 * broker fills the rest; a body longer than the room is cut there. */
struct broker_answer {
    int status;
    struct broker_header *headers;
    size_t nheaders;
    unsigned char *body;
    size_t body_len;
    size_t body_cap;                 /* the body buffer's room, set by the caller */
    int truncated;
    char url[BROKER_URL_MAX + 1];
    int tls_used;
    int tls_verified;
    char tls_sha256[65];            /* the certificate's, when TLS was used */
};

/* ---- the pure half ------------------------------------------------------ */

void broker_net_init(struct broker_net *n, const char *device);

/* The link's own facts. */
void broker_net_link(struct broker_net *n, const char *address, int prefix,
                     const char *gateway);
int broker_net_add_resolver(struct broker_net *n, const char *server);

/* An address of the box, by the name of its interface. */
int broker_net_add_own(struct broker_net *n, const char *address, const char *iface);

/* A subnet no request may go to: "a.b.c.d/p", and why it is refused. */
int broker_net_add_subnet(struct broker_net *n, const char *cidr, const char *why,
                          char *err, size_t errsz);

/* Every IPv4 subnet the network model gives an interface (net.json:
 * interfaces[].addresses[]). The rule is read from the model, not copied
 * into the runner. -1 when the text is not the model's. */
int broker_net_add_model(struct broker_net *n, const char *text, size_t len,
                         char *err, size_t errsz);

/* Rules 2 and 4: a URL is taken apart, or refused by name. 0 when `u` holds
 * it. */
int broker_url_parse(const char *url, struct broker_url *u, char *why, size_t whysz);

/* Rule 3 and 4's second half: 0 when the address may be reached over the
 * link, -1 and the reason when it may not. */
int broker_address_check(const struct broker_net *n, uint32_t addr, char *why, size_t whysz);

/* A name that may be asked of a resolver: letters, digits, hyphens and dots,
 * 253 bytes, a label at most 63. */
int broker_name_ok(const char *name);

/* One A query, with the name lower-cased. Its length, or -1. */
int broker_dns_query(unsigned char *msg, size_t cap, const char *name, unsigned id);

/* A resolver's answer: the IPv4 addresses it gives for `name`, through the
 * CNAME records of the same answer. An IPv4 address in its IPv6-mapped form
 * is that IPv4 address; any other AAAA answer counts as IPv6 only. 0 when
 * `out` holds at least one address. */
int broker_dns_parse(const unsigned char *msg, size_t len, unsigned id, const char *name,
                     struct broker_dns_answer *out, char *why, size_t whysz);

/* Rule 7's request half: what the plugin wrote, judged and rendered as an
 * HTTP/1.1 request whose Host is the URL's and whose length is the body's.
 * 0 when `out` holds it. */
int broker_request_render(const struct broker_request *r, const struct broker_url *u,
                          char *out, size_t outsz, char *why, size_t whysz);

void broker_response_init(struct broker_response *rs, int is_head,
                          struct broker_header *headers, size_t maxheaders,
                          unsigned char *body, size_t body_cap);

/* Feed what the socket gave. 0 when the bytes were taken (the parser keeps
 * its place for the next piece), -1 when the response is malformed. */
int broker_response_feed(struct broker_response *rs, const unsigned char *data, size_t n,
                         char *why, size_t whysz);

/* The far end closed. 0 when the response is whole, -1 when it was cut. */
int broker_response_finish(struct broker_response *rs, char *why, size_t whysz);

const char *broker_response_header(const struct broker_response *rs, const char *name);

/* ---- the half that speaks ---------------------------------------------- */

/* One request, answered. 0 when `ans` holds the far end's answer - any
 * status is an answer, a redirect included - or -1 with the refusal's code
 * (`http_refused`, or `clock_unsynced` for the clock rule) and its text.
 * `ans` names the caller's header array and body buffer (see the struct), and
 * holds the answer after. Nothing in the answer is to be believed before
 * redaction. */
int broker_http(const struct broker_net *net, const struct broker_request *req,
                const struct broker_rules *rules, struct broker_answer *ans,
                char *code, size_t codesz, char *why, size_t whysz);

/* ---- the call's record, and the answer's -------------------------------- */

/* A JSON string can carry a NUL as \\u0000, and the parser would end the C
 * string there: a record with one is refused before anything is taken from
 * it. 1 when the record holds the escape, whatever its case. */
int broker_record_has_nul(const char *record);

/* The call the host wrote - `{"method","url","headers","body"}` - judged as
 * the runner judges everything the host says, and taken into the caller's
 * header array. The strings stay in the record's own text. 0 when `r` holds
 * it. */
int broker_request_from_json(const struct jval *root, struct broker_request *r,
                             struct broker_header *headers, size_t maxheaders,
                             char *why, size_t whysz);

/* The members of the runner's answer record, with their first comma:
 * `,"status":200,"headers":{...},"url":"...","body":"...","truncated":false`,
 * and for a certificate that was not verified `"tls_unverified":true` with
 * `"tls_sha256"`. The body is escaped as netjson escapes a string, and cut
 * where `outsz` ends - and then `truncated` is true, though the far end sent
 * no more than one record can say. 0 when `out` holds them. */
int broker_answer_json(const struct broker_answer *ans, char *out, size_t outsz,
                       char *why, size_t whysz);

/* ---- eap: EAPOL on the link's wire (the design's 9.3) --------------------- */

#define BROKER_EAP_BODY_MAX 1500      /* a body: the EAPOL type and the EAP packet */
#define BROKER_EAP_FRAME_MIN 60       /* an Ethernet frame's least length, its FCS left out */
#define BROKER_EAP_FRAME_MAX (14 + BROKER_EAP_BODY_MAX)

/* The PAE group address, the one 802.1X fixes for EAPOL. */
void broker_eap_group(unsigned char mac[6]);

/* The frame the runner sends. The Ethernet header is the runner's to build -
 * `dst`, then the link's own address as the source, then the ethertype -
 * around the body the plugin wrote, whatever its first bytes look like; a
 * short frame is padded to an Ethernet frame's least length. The frame's
 * length, or (size_t)-1 and the reason: a body shorter than EAPOL's header,
 * a body longer than one body may be, a frame with no room. */
size_t broker_eap_frame_build(unsigned char *out, size_t outsz, const unsigned char *body, size_t len,
                              const unsigned char own[6], const unsigned char dst[6],
                              char *why, size_t whysz);

/* A frame from the wire, judged before the plugin sees any of it: the
 * ethertype is EAPOL's, the destination is the group address, the link's own
 * address or the broadcast address, and the body is no longer than one body
 * may be. What the plugin gets is the EAPOL header's own length of it: a
 * short frame is padded on the wire, and the padding is not the plugin's.
 * The body's length; 0 when the frame is not one to pass; -1 when its body is
 * too long to pass (and the reason says so). `src` and `*body` are set when
 * the answer is not 0. */
int broker_eap_frame_take(const unsigned char *frame, size_t len, const unsigned char own[6],
                          const unsigned char **body, unsigned char src[6], char *why, size_t whysz);

/* The link's wire, for one run. The runner opens the packet socket at the
 * plugin's first eap call and holds it until the run ends; nothing in it is
 * the plugin's to see or to set. */
struct broker_eap {
    int fd;                         /* the packet socket on the link's device, or -1 */
    int ifindex;
    char device[BROKER_DEVICE_MAX]; /* for the runner's reasons */
    unsigned char own[6];           /* the link's own address: every frame's source */
    unsigned char peer[6];          /* where the last frame came from: a reply's destination */
    int have_peer;
};

void broker_eap_init(struct broker_eap *e);
void broker_eap_close(struct broker_eap *e);

/* Open the wire if it is not open: a packet socket on the link's device that
 * passes EAPOL frames and nothing else. 0, or -1 and the reason - the device
 * is not there, it is not an Ethernet one (eap is for a wire link), or the
 * venue has no privilege for a raw socket. */
int broker_eap_open(struct broker_eap *e, const struct broker_net *net, char *why, size_t whysz);

/* One body onto the wire: to the group address until a frame has come from an
 * authenticator, and to that address for a reply. 0, or -1 and the reason. */
int broker_eap_send(struct broker_eap *e, const unsigned char *body, size_t len,
                    char *why, size_t whysz);

/* The next body from the wire, within `timeout_ms`. Its length; 0 when none
 * came; -1 and the reason. Frames the rule above does not pass are waited
 * past, not returned. */
int broker_eap_recv(struct broker_eap *e, unsigned char *body, size_t cap, long timeout_ms,
                    char *why, size_t whysz);

#endif /* PLUGINBROKER_H */
