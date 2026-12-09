/* pluginproto - the protocol between the runner and a plugin host.
 *
 * v5.uplink.proto.v1 (ADR-0054, the design's section 11): JSON records, one
 * object to a record, over a SOCK_SEQPACKET socketpair. The runner sends one
 * start record; the host sends calls and, once, its plan or its failure.
 *
 * The runner trusts the channel's grammar and its budgets, and nothing the
 * host says about itself. So the grammar is enforced here: a record is at
 * most 64 KiB, a larger one is refused and not read, and a host that cannot
 * say its piece in that is not listened to.
 *
 * The host's end of the channel is always descriptor 3. Pure logic and two
 * socket calls - no fork, no mount - so a second host links this same file.
 * Original code, MIT.
 */
#ifndef PLUGINPROTO_H
#define PLUGINPROTO_H

#include <stddef.h>
#include <sys/types.h>

#define PLUGIN_PROTO "v5.uplink.proto.v1"
#define PLUGIN_CHAN_FD 3
#define PLUGIN_RECORD_MAX 65536

/* Make the channel. 0 on success: sv[0] is the runner's end, sv[1] the
 * host's. A record of the full size fits; a larger one fails to send. */
int plugin_channel(int sv[2]);

/* Send one record. -1 and EMSGSIZE when it is over the bound. */
int plugin_send(int fd, const char *data, size_t len);

/* Receive one record into `buf`, which holds PLUGIN_RECORD_MAX + 1 bytes:
 * its length, 0 when the peer closed the channel, -1 on an error. A record
 * over the bound is -1 and EMSGSIZE: it is dropped and the channel is no
 * longer trustworthy. -1 and ETIMEDOUT when nothing came in time. */
ssize_t plugin_recv(int fd, char *buf, int timeout_ms);

enum plugin_msg_kind {
    PLUGIN_MSG_BAD = -1,
    PLUGIN_MSG_PLAN = 1,
    PLUGIN_MSG_FAIL = 2,
    PLUGIN_MSG_CALL = 3
};

/* What one record from the host says. */
struct plugin_msg {
    int kind;                       /* enum plugin_msg_kind */
    long id;                        /* a call's number, to answer it by */
    char op[24];                    /* a call's name */
    char text[PLUGIN_RECORD_MAX + 1];   /* a plan: its object, as JSON;
                                         * a failure: its text; a call: the
                                         * whole record */
};

/* Read a record. 0 when it is one the protocol knows. */
int plugin_msg_parse(const char *record, size_t len, struct plugin_msg *m,
                     char *err, size_t errsz);

/* ---- the runner's records -------------------------------------------- */

struct plugin_limits {
    long wall_ms;
    long instructions;
    long memory_bytes;
    int http_requests;
    int eap_frames;
    int sleep_ms;
    int log_lines;
    int state_bytes;
};

/* The link as the host is told it: what `v5.link()` answers. */
struct plugin_link {
    const char *id;
    const char *kind;
    const char *device;
    const char *address;            /* NULL or "" when the link has none */
    int prefix;
    const char *gateway;            /* NULL or "" when there is none */
    const char *const *dns;         /* the link's own resolvers */
    int ndns;
};

struct plugin_start {
    const char *plugin;
    const char *version;
    const char *entry;            /* NULL: main.lua */
    const char *event;
    const struct plugin_link *link;
    const char *config;             /* the settings, as one JSON object */
    const char *state;              /* the last run's state, as JSON; NULL for none */
    int clock_synced;
};

/* The record the runner sends once. 0 when `out` holds it. */
int plugin_start_record(char *out, size_t outsz, const struct plugin_start *s,
                        const struct plugin_limits *lim);

/* Whether a record is that start record, in the protocol this build speaks:
 * what a host checks before it trusts anything else on the channel. */
int plugin_start_check(const char *record, size_t len, char *err, size_t errsz);

/* An answer to a call: `{"id":N,"ok":true}` followed by `members` - raw JSON
 * pairs with their comma, ,"key":value - when the call succeeded, or the
 * refusal's code and text when it did not, with `members` after them (a
 * refusal that names a limit says ,"budget":true, and ends the run). */
int plugin_answer(char *out, size_t outsz, long id, int ok, const char *code,
                  const char *text, const char *members);

#endif /* PLUGINPROTO_H */
