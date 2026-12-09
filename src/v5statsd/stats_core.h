/* stats_core - the statistics reader plane's decisions, and nothing else.
 *
 * Why this file exists: ADR-0035 rule 4 makes statistics a *reader* with a
 * query API instead of a fact payload (a fact value is bounded to 192 bytes,
 * v5state.h, and a per-device week does not fit in it). The daemon
 * (v5statsd.c) reads sysfs, runs nft and owns the socket; every rule that can
 * be wrong - what a counter delta means when the kernel resets it, which hour
 * a sample belongs to, what a reader must do with duplicate rows, which
 * devices a page shows - lives here so the host test can judge it without a
 * device, a kernel counter or a lease file.
 *
 * The store format is append-only TSV, one file per UTC month:
 *   # v5.stats.v1 hour_epoch<TAB>dim<TAB>key<TAB>up<TAB>down
 *   <hour_epoch><TAB><dim><TAB><key><TAB><up><TAB><down>
 * The same (hour, dim, key) appears in several rows - a periodic flush writes
 * what was accumulated since the last one - so a reader MUST sum rows, never
 * overwrite. Getting that wrong under-reports a week by the size of its last
 * partial flush.
 */
#ifndef V5_STATS_CORE_H
#define V5_STATS_CORE_H

#include <stddef.h>
#include <stdint.h>

/* Every bound here caps something a box can exceed: 256 keys is more clients
 * than a /24 hands out, and an answer holds at most 24 series before the
 * remainder folds into "other". */
#define STATS_KEY_MAX 48        /* an interface name or an IPv4 text address */
#define STATS_LABEL_MAX 96      /* a hostname a lease or the DHCP config names */
#define STATS_MAC_MAX 20        /* a hardware address, 17 characters, and its \0 */
#define STATS_MAX_KEYS 256      /* keys held per dimension in one sample */
#define STATS_MAX_LEASES 256    /* DHCP lease rows: one per address handed out */
#define STATS_MAX_HOSTS 64      /* static dhcp-host rows: a config, not a pool */
#define STATS_MAX_ARPS 128      /* neighbour rows: one per live neighbouring address */
#define STATS_MAX_SERIES 24     /* series before "other" folds the remainder in */
#define STATS_MAX_FILES 24      /* store files named in STATUS */
#define STATS_ROW_MAX 192
#define STATS_ANSWER_MAX 262144 /* the query answer cap the contract fixes */
#define STATS_HOUR_S 3600
#define STATS_BUCKETS_WEEK 168
#define STATS_BUCKETS_MONTH 720    /* hours in the window, before folding */
/* A month is folded four hours to a bucket. Two reasons, both measured: a chart
 * cannot carry 720 points, and 720 hourly points with twelve devices is about
 * 206 KiB of JSON - past the 128 KiB a v5webd upstream answer may be
 * (V5WEB_JSON_MAX), so a busier box's month view would fail at the transport
 * instead of drawing. 180 points is 4x smaller and reads better. */
#define STATS_HOURS_PER_BUCKET_MONTH 4
/* 2026-01-01T00:00:00Z. The board has no RTC: until NTP answers the clock is
 * epoch-0, and a sample taken then must not become history stamped 1970. */
#define STATS_CLOCK_FLOOR 1767225600LL
#define STATS_TSV_VERSION "v5.stats.v1"

enum stats_dim {
    STATS_DIM_EGRESS = 0,
    STATS_DIM_DEVICE = 1
};

enum stats_range {
    STATS_RANGE_WEEK = 0,
    STATS_RANGE_MONTH = 1
};

enum stats_by {
    STATS_BY_EGRESS = 0,
    STATS_BY_DEVICE = 1
};

const char *stats_dim_name(enum stats_dim dim);
int stats_dim_parse(const char *text, enum stats_dim *out);
size_t stats_window_hours(enum stats_range range);
/* How many hours one answer bucket spans: 1 for a week, 4 for a month. */
size_t stats_bucket_hours(enum stats_range range);

/* The UTC hour an instant belongs to: the bucket key of the store, so every
 * writer and every reader agree on one arithmetic. */
long long stats_hour_epoch(long long epoch);

/* One counter reading or one accumulation, keyed per dimension. */
struct stats_counter {
    char key[STATS_KEY_MAX];
    unsigned long long up;
    unsigned long long down;
};

struct stats_sample {
    size_t n_egress;
    size_t n_device;
    struct stats_counter egress[STATS_MAX_KEYS];
    struct stats_counter device[STATS_MAX_KEYS];
};

/* The previous reading per key; the reset rule needs it to tell "the counter
 * grew by five" from "the counter was reloaded and now says five". */
struct stats_delta_state {
    size_t n_egress;
    size_t n_device;
    struct stats_counter egress[STATS_MAX_KEYS];
    struct stats_counter device[STATS_MAX_KEYS];
};

/* The increments since the last store write, tagged with the hour they were
 * seen in. |hour| is the hour of the pending rows, not "now": a flush that
 * happens after the hour rolls must still write the old hour. */
struct stats_accum {
    long long hour;
    struct stats_sample sums;
};

/* Delta one reading against the previous one. A key seen for the first time
 * contributes zero (the bytes its counter already carries happened before this
 * daemon existed, and inventing them would put unknown traffic on today's
 * page); a counter that went backwards contributes zero and bumps |*resets|,
 * because a ruleset reload zeroes the kernel's counters and the gap is not
 * traffic. */
int stats_delta(struct stats_delta_state *st, const struct stats_sample *now,
                struct stats_sample *delta, unsigned long long *resets);

/* Fold one sample's deltas into the pending accumulators. Same-hour only: the
 * caller flushes across a rollover (see stats_tsv_flush). */
void stats_accum_add(struct stats_accum *a, const struct stats_sample *delta);

/* <dir>/<YYYY-MM>.tsv for the UTC month |hour| falls in. */
int stats_store_path(char *out, size_t outsz, const char *dir, long long hour);

/* Append the pending increments as rows and zero them, so a reader that sums
 * the hour gets the hour exactly once. Creates the store directory; a failed
 * write drops the pending rows and reports -1 - a duplicate row would silently
 * inflate a page, a reported loss does not. */
int stats_tsv_flush(const char *dir, struct stats_accum *a, size_t *rows,
                    char *err, size_t errsz);

/* The store's own file names (basename, ascending) for STATUS. */
int stats_store_files(const char *dir, char names[][32], size_t cap, size_t *n);

struct stats_row {
    long long hour;
    enum stats_dim dim;
    char key[STATS_KEY_MAX];
    unsigned long long up;
    unsigned long long down;
};

/* 0 when |line| is a usable row; comments, the header, blank and malformed
 * lines are -1 and are skipped by the reader, never guessed at. */
int stats_tsv_parse_row(const char *line, struct stats_row *out);

struct stats_scan {
    size_t files;        /* month files opened */
    size_t rows;         /* rows accepted */
    size_t skipped;      /* rows refused */
    size_t failed;       /* files that exist but would not open/read */
};

typedef void (*stats_row_fn)(void *ctx, const struct stats_row *row);

/* Every row whose hour lies in [from_hour, to_hour], across the month files
 * that cover it. A missing directory or file is "no data yet", not an error:
 * a reader that treats absence as failure cannot answer on a fresh box. */
void stats_foreach_row(const char *dir, long long from_hour, long long to_hour,
                       stats_row_fn fn, void *ctx, struct stats_scan *scan);

/* A device the counters keyed by address, and the name the box knows it by.
 * Three files can each answer a different half of that, and none of them can
 * answer alone:
 *
 *   dnsmasq.leases  "<epoch> <mac> <ip> <hostname> <clientid>": what a DHCP
 *                   client called itself, keyed by the address it holds
 *   dnsmasq.conf    "dhcp-host=<mac>,set:<pool>,<ip>,<name>": a device the
 *                   config named before it ever asked for a lease - and named
 *                   by hardware address, which is the only handle a static
 *                   address has
 *   /proc/net/arp   which hardware address currently answers for an address:
 *                   the join between the config's MAC and the counter's IP
 *
 * So the answer is a chain, per address: its own lease hostname, then a
 * dhcp-host row by address, then the MAC in the neighbour table resolved back
 * through a dhcp-host row. A device named by none of them keeps its address as
 * the label: an unnamed device is still a device, and a page that hides it
 * reports less traffic than the box carried. */
struct stats_labels {
    size_t n_leases;
    struct {
        char ip[STATS_KEY_MAX];
        char label[STATS_LABEL_MAX];
    } leases[STATS_MAX_LEASES];
    size_t n_hosts;
    struct {
        char ip[STATS_KEY_MAX];
        char mac[STATS_MAC_MAX];
        char name[STATS_LABEL_MAX];
    } hosts[STATS_MAX_HOSTS];
    size_t n_arps;
    struct {
        char ip[STATS_KEY_MAX];
        char mac[STATS_MAC_MAX];
    } arps[STATS_MAX_ARPS];
};

/* Each parser owns one file and one array, and appends: the reader resets once
 * and then fills all three, which is what lets one device's address, MAC and
 * name meet in one table. A lease hostname of "*" or "" is not a name: that
 * row keeps the address. */
void stats_labels_reset(struct stats_labels *l);
void stats_leases_parse(struct stats_labels *l, const char *text, size_t len);
void stats_hosts_parse(struct stats_labels *l, const char *text, size_t len);
void stats_arp_parse(struct stats_labels *l, const char *text, size_t len);

/* The label for an address, or the address itself when the chain ends. Never
 * NULL for a non-NULL |ip|, so a caller can put it straight in the answer. */
const char *stats_label(const struct stats_labels *l, const char *ip);

/* Parse `nft -j list table inet v5`: the byte counters of the sets
 * clients4_up and clients4_down, keyed by the element address. Accepts both
 * element nestings nft emits ({"elem":{"val":..,"counter":..}} and a direct
 * {"val":..,"counter":..}), and names the set from either "name" or "table"
 * so a listing whose set/table fields are read the other way round still
 * counts instead of reporting zero. It owns the *device* dimension only and
 * clears that dimension alone: an egress reading already in the same sample
 * survives (clearing the whole struct made a fully-read interface report zero
 * - found on the hand run 2026-11-22, invisible to every unit test because
 * each one filled a single dimension). Returns -1 when the document is not
 * JSON; a document with no such sets is a successful read of zero keys. */
/* Parse `nft list table inet v5` (text): the sets' element counters, for an
 * nft built without JSON support - which is what this image carries. */
int stats_parse_nft_text(const char *text, struct stats_sample *out, char *err,
                         size_t errsz);

int stats_parse_nft_counters(const char *json, struct stats_sample *out,
                             char *err, size_t errsz);

/* RFC3339 UTC, the shape the query answer's from/to carry. */
int stats_rfc3339(char *out, size_t outsz, long long epoch);

struct stats_query {
    const char *stats_dir;             /* <dir>/<YYYY-MM>.tsv */
    enum stats_range range;            /* week (168 h) or month (720 h) */
    enum stats_by by;                  /* egress interfaces or devices */
    size_t top;                        /* 0 = no cap; devices: --top-devices */
    const char *egress_order;          /* "eth1,wwan0": the configured order */
    long long now_hour;                /* the window ends at this hour */
    /* When the answer was assembled, in epoch ms, read by the caller: the
     * clock is the daemon's business, and a page that stamps freshness from
     * its own fetch time is not stamping the age of the box's view. */
    long long as_of_ms;
    const struct stats_labels *labels; /* may be NULL: addresses are labels */
};

/* Assemble the one-line query answer. -1 with a reason when the answer would
 * not fit |outsz| - the caller answers "ERR <reason>" instead of a truncated
 * document, because half an answer is not a smaller answer, it is no answer.
 * Every series' up/down holds exactly as many entries as "buckets". */
int stats_query_json(const struct stats_query *q, char *out, size_t outsz,
                     char *err, size_t errsz);

/* ---- Conntrack netlink per-client accounting ---------------------------- */
/* When nftables flowtable offloads established flows at ingress, packets skip
 * the forward chain's @clients4_* rules after connection setup. With
 * net.netfilter.nf_conntrack_acct=1 and flowtable `counter`, the kernel still
 * maintains per-direction byte totals on each conntrack entry (readable via
 * ctnetlink dump + NFNLGRP_CONNTRACK_DESTROY events). */

#define STATS_CT_MAX_SUBNETS 8
#define STATS_CT_HASH_CAP 8192

struct stats_ct_subnet {
    uint32_t net;    /* host byte order */
    uint32_t mask;   /* host byte order */
    uint32_t router; /* host byte order, 0 if none */
};

struct stats_ct_event {
    uint32_t id;
    uint32_t orig_src;
    uint32_t orig_dst;
    uint32_t reply_src;
    uint32_t reply_dst;
    uint64_t orig_bytes;
    uint64_t reply_bytes;
    int has_id;
    int has_orig;
    int has_reply;
    int has_orig_cnt;
    int has_reply_cnt;
    int is_delete;
};

struct stats_ct_slot {
    uint32_t id;
    uint32_t client_ip;
    uint64_t up;
    uint64_t down;
    uint32_t seen_gen;
    uint8_t state; /* 0 = empty, 1 = active, 2 = tombstone */
};

struct stats_ct_tracker {
    struct stats_ct_subnet subnets[STATS_CT_MAX_SUBNETS];
    size_t n_subnets;
    struct stats_ct_slot slots[STATS_CT_HASH_CAP];
    size_t n_active;
    size_t n_tombstones;
    uint32_t gen;
    int primed;
    struct stats_counter totals[STATS_MAX_KEYS];
    size_t n_totals;
    struct stats_counter prev_exported[STATS_MAX_KEYS];
    size_t n_prev_exported;
};

/* Parse comma-separated `<net>/<prefix>@<router>` subnets into host-order structs. */
int stats_ct_parse_subnets(const char *spec, struct stats_ct_subnet *out, size_t max,
                           size_t *n_out);

/* Format host-order IPv4 address as dotted-quad into |out| (at least 16 B). */
void stats_ct_fmt_ip4(uint32_t ip, char *out, size_t outsz);

/* Map a conntrack tuple+counters to a LAN/guest client IP and (up, down) bytes.
 * Returns 1 if attributable to a tracked client, 0 to skip (local router,
 * intra-LAN, multicast, loopback, or unattributable). */
int stats_ct_classify(const struct stats_ct_subnet *subnets, size_t n_subnets,
                      uint32_t orig_src, uint32_t orig_dst,
                      uint32_t reply_src, uint32_t reply_dst,
                      uint64_t orig_bytes, uint64_t reply_bytes,
                      uint32_t *client_ip_out, uint64_t *up_out, uint64_t *down_out);

void stats_ct_tracker_init(struct stats_ct_tracker *t,
                           const struct stats_ct_subnet *subnets, size_t n_subnets);

void stats_ct_on_destroy(struct stats_ct_tracker *t, uint32_t id, uint32_t client_ip,
                         uint64_t final_up, uint64_t final_down);

void stats_ct_begin_dump(struct stats_ct_tracker *t);
void stats_ct_on_dump(struct stats_ct_tracker *t, uint32_t id, uint32_t client_ip,
                      uint64_t cur_up, uint64_t cur_down);
void stats_ct_end_dump(struct stats_ct_tracker *t);

/* Export cumulative device totals into |out->device| (clearing only n_device). */
void stats_ct_export(const struct stats_ct_tracker *t, struct stats_sample *out);

/* Export incremental per-tick deltas into |delta->device| (clearing only n_device).
 * Unlike stats_delta(), a new client appearing after startup keeps its full
 * increment because tracker totals start at 0 after the initial dump. */
void stats_ct_consume_delta(struct stats_ct_tracker *t, struct stats_sample *delta);

/* Parse a single Netlink message (nlmsghdr) from ctnetlink into |out|.
 * Returns 1 if parsed into a usable IPv4 conntrack record, 0 if skipped
 * (e.g. non-IPv4, NLMSG_DONE, NOOP, ACK), -1 if malformed or NLMSG_ERROR. */
int stats_ct_parse_nlmsg(const void *nlh_ptr, size_t max_bytes,
                         struct stats_ct_event *out);

#endif
