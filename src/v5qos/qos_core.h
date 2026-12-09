/* v5qos - the egress shaping model, its renderer, and its judgement.
 *
 * The capability this fills: docs/reference/capability-inventory.md row 39 -
 * the vendor image shaped traffic with tc, V4 had none, and V5 had nothing at
 * all while its kernel has carried HTB and fq_codel since the first build
 * (measured 2026-11-20: CONFIG_NET_SCH_HTB=y and CONFIG_NET_SCH_FQ_CODEL=y in
 * the running 6.18.44-v5, and /sbin/tc from iproute2 6.18.0 in the image).
 * What was missing was not the kernel: it was a model, a renderer, a reader
 * and something that keeps the two equal.
 *
 * Kept pure on purpose (no sockets, no exec, no privileges): the host test
 * judges every document, every rendered command and every tc answer without a
 * device, a kernel or root. v5qos.c owns the process, the cadence and the fact.
 *
 * Two shapes, and the document says which one it wants (`mode`):
 *
 *   per-device - the LAN side names *member ports* (eth0, ap-mld0), because a
 *     bridge's forwarded frames leave through the port and not through the
 *     bridge device. Each port then carries its own rate, so N ports is N
 *     times the limit.
 *
 *   aggregate - the limit belongs to the *path*, not to the ports. Download is
 *     mirrored off the uplink's ingress into one ifb stage: an ingress qdisc,
 *     one matchall redirect, htb+fq_codel on the stage, and ifb_ri_tasklet puts
 *     the frame back on the device it arrived on (it restores skb_iif and sets
 *     tc_skip_classify, so the redirect cannot loop). Upload is shaped on the
 *     uplink's own egress. Every LAN port and every client then shares that one
 *     queue, which is what "the house has 100 Mbit" means. The kernel builds
 *     CONFIG_IFB, NET_SCH_INGRESS and NET_CLS_MATCHALL for this from boot-g17
 *     on (ADR-0031); before it, the stage device does not exist and the
 *     aggregate shape is judged no-stage rather than pretended.
 *
 * One limit both shapes state rather than hide: one class per queue, not per
 * client. The running kernel sets no packet classifier (CONFIG_NET_CLS_FW, U32
 * and FLOWER are all unset), so a class nothing can be classified into would be
 * decoration.
 */
#ifndef V5QOS_CORE_H
#define V5QOS_CORE_H

#include <net/if.h>
#include <stddef.h>

#define QOS_MAX_DEVS 8
#define QOS_ERRLEN 512
#define QOS_RENDER_MAX 4096
#define QOS_MAX_KBIT 100000000ULL /* 100 Gbit: far above any link this box has */
#define QOS_DEFAULT_LIMIT 1024
#define QOS_DEFAULT_TARGET_MS 5
#define QOS_DEFAULT_INTERVAL_MS 100
#define QOS_DEFAULT_BURST_MS 10u
#define QOS_DEFAULT_STAGE "ifb0" /* ifb_init_module() makes ifb0/ifb1 at boot */
#define QOS_QUANTUM 1514

enum qos_role {
    QOS_ROLE_LAN = 0,
    QOS_ROLE_WAN,
    QOS_ROLE_STAGE /* the ifb the aggregate download queue lives on */
};

enum qos_mode {
    QOS_MODE_PER_DEVICE = 0,
    QOS_MODE_AGGREGATE
};

struct qos_dev {
    char name[IF_NAMESIZE];
    enum qos_role role;
    unsigned long long rate_kbit; /* 0 = the device must carry no v5 root qdisc */
    int mirror;                   /* 1 = also carry the ingress redirect to the stage */
};

struct qos_model {
    char schema[32];
    int enabled;
    enum qos_mode mode;
    char uplink[IF_NAMESIZE]; /* aggregate: "auto" = the default route's device */
    char stage[IF_NAMESIZE];  /* aggregate: the stage device the download queue uses */
    unsigned long long upload_kbit;
    unsigned long long download_kbit;
    struct qos_dev devs[QOS_MAX_DEVS];
    size_t ndevs;
    int aqm_limit;
    int aqm_target_ms;
    int aqm_interval_ms;
    unsigned burst_ms;
    char err[QOS_ERRLEN];
};

/* What the kernel says about one device, read through tc:
 *   QOS_UNJUDGED  - the answer did not parse; publish nothing at all.
 *   QOS_ABSENT    - no v5 root qdisc, which is right when the rate is 0.
 *   QOS_SHAPED    - an htb root with the leaf and the rate the document asks for.
 *   QOS_DRIFT     - shaped, but not the way the document asks (or a leftover).
 *   QOS_NO_DEVICE - the device is not there (a WAN port the modem has not made),
 *                   or the aggregate stage exists but is down.
 *   QOS_NO_TC     - tc itself is missing: nothing can be rendered.
 *   QOS_NO_UPLINK - the default route leaves through a device the document does
 *                   not list, so the limit it asks for cannot be placed. */
enum qos_state {
    QOS_UNJUDGED = 0,
    QOS_ABSENT,
    QOS_SHAPED,
    QOS_DRIFT,
    QOS_NO_DEVICE,
    QOS_NO_TC,
    QOS_NO_UPLINK
};

struct qos_verdict {
    enum qos_state state;
    const char *code;      /* stable word for a log line and for the fact */
    long long have_kbit;   /* the rate tc reported, -1 when it reported none */
};

/* Construction. |origin| names the document in an error ("/data/v5/etc/qos.json"). */
void qos_init(struct qos_model *m);
int qos_parse(struct qos_model *m, const char *text, size_t len, const char *origin);
int qos_parse_file(struct qos_model *m, const char *path);
int qos_model_json(const struct qos_model *m, char *out, size_t outsz);

/* The per-device plan: every named device with the rate its role earns. */
size_t qos_plan(const struct qos_model *m, struct qos_dev *out, size_t max);

/* The aggregate plan for the uplink this pass resolved ("" = the box has no
 * default route this pass, so nothing is shaped and nothing is a fault): every
 * WAN candidate, with the upload rate only on the uplink and the mirror flag on
 * it when download_kbit is set, then the stage as the last entry carrying the
 * download rate. */
size_t qos_plan_agg(const struct qos_model *m, const char *uplink,
                    struct qos_dev *out, size_t max);

/* The device of the lowest-metric IPv4 default route in /proc/net/route text
 * (the table the arbiter installs into, ADR-0020). Returns 1 when it named one,
 * 0 when there is no default route, -1 when the text did not parse at all. */
int qos_default_dev(const char *route_text, char *out, size_t outsz);

/* The commands that make |want_kbit| true on |dev|, one per line and arguments
 * space-separated (no shell, no quoting). |want_kbit| 0 renders the removal.
 * Returns the number of lines, or -1 when the buffer is too small. */
int qos_render(const struct qos_model *m, const char *dev, unsigned long long want_kbit,
               char *out, size_t outsz);

/* The ingress redirect that turns the uplink's whole input into one queue: the
 * ingress qdisc, then one matchall redirect to the stage (deleted first, because
 * `tc filter replace` refuses with EEXIST on this tc). |want| 0 renders the
 * removal (deleting the ingress qdisc takes its filters with it). Returns the
 * number of lines, or -1 when the buffer is too small. */
int qos_render_mirror(const char *dev, const char *stage, int want, char *out, size_t outsz);

/* Judge the two answers of "tc -o qdisc show dev X" and "tc -o class show dev
 * X" (one line each, records separated by ) against the rate the document
 * asks for. Text rather than JSON because tc's JSON prints an unparsable
 * "[Unknown qdisc, optlen=N]" inside its options for any kind it cannot
 * decode, while the text form always carries kind/handle/parent. */
struct qos_verdict qos_judge(const char *qdisc_text, const char *class_text,
                             unsigned long long want_kbit, int dev_present);

/* The ingress half of the aggregate shape, judged from "tc -o qdisc show dev U"
 * and "tc -o filter show dev U parent ffff:". |stage_up| is IFF_UP of the stage
 * device: a stage that exists but is down queues nothing, and a queue nothing
 * passes through is not the limit the document asked for. */
struct qos_verdict qos_judge_mirror(const char *qdisc_text, const char *filter_text,
                                    const char *stage, int stage_up, int want);

/* Compose the two halves of a mirrored uplink. The egress verdict carries the
 * class rate and the mirror verdict judges the ingress half, so when both are ok
 * the answer is the mirror's (code "mirrored") with the rate the egress read.
 * Dropping it made a shaped uplink report have_kbit -1, which the GUI showed as
 * "-" under "have kbit" (measured on dev.11, 2026-11-20). A failing half is
 * returned unchanged, so its code still names which half failed. */
struct qos_verdict qos_mirror_verdict(struct qos_verdict egress, struct qos_verdict mirror);

/* 1 exactly when the kernel already says what the document says. */
int qos_ok(struct qos_verdict v);

/* 1 when a re-apply could repair this state (drift only: a missing device or a
 * missing tc is a fact about the box, and re-running cannot change it). */
int qos_repairable(struct qos_verdict v);

/* The re-apply budget: repairable, at least |gap_ms| since the last one, and at
 * most |max_per_hour| inside the hour that ends now (<= 0 means no ceiling). */
int qos_may_reapply(struct qos_verdict v, long long now_ms, long long last_ms,
                    long long gap_ms, int applied_in_hour, int max_per_hour);

const char *qos_state_word(enum qos_state s);

#endif /* V5QOS_CORE_H */
