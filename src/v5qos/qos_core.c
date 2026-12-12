/* v5qos core - the document, the commands and the judgement, without a device.
 *
 * The shapes this file speaks, all of them measured or read out of the tools:
 *   - the document is v5.qos.v1 (configs/net/qos.json, and the operator's copy
 *     at /data/v5/etc/qos.json);
 *   - the commands are iproute2's own words, one argv per line: qdisc, class,
 *     fq_codel. tc is the canonical encoder for queue disciplines exactly as
 *     nft is for the ruleset (v5nft execs nft for the same reason);
 *   - the answers are 'tc -o qdisc show dev X', 'tc -o class show dev X' and,
 *     for the aggregate shape, 'tc -o filter show dev X parent ffff:' - text,
 *     because tc's JSON prints "[Unknown qdisc, optlen=N]" inside its options
 *     object whenever the running binary cannot decode a kind.
 */
#include "qos_core.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lg_json.h"
#include "lg_util.h"

#define QOS_HANDLE "1:"
#define QOS_CLASS "1:1"

void qos_init(struct qos_model *m)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->schema, sizeof(m->schema), "v5.qos.v1");
    m->enabled = 0;
    m->mode = QOS_MODE_PER_DEVICE;
    snprintf(m->stage, sizeof(m->stage), "%s", QOS_DEFAULT_STAGE);
    m->aqm_limit = QOS_DEFAULT_LIMIT;
    m->aqm_target_ms = QOS_DEFAULT_TARGET_MS;
    m->aqm_interval_ms = QOS_DEFAULT_INTERVAL_MS;
    m->burst_ms = QOS_DEFAULT_BURST_MS;
}

static int qos_fail(struct qos_model *m, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(m->err, sizeof(m->err), fmt, ap);
    va_end(ap);
    return -1;
}

static int dev_name_ok(const char *name)
{
    size_t n = strlen(name);

    if (n < 1 || n >= IF_NAMESIZE) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

static int dev_known(const struct qos_model *m, const char *name)
{
    for (size_t i = 0; i < m->ndevs; i++) {
        if (strcmp(m->devs[i].name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int parse_kbit(struct qos_model *m, const struct lg_json *root, const char *key,
                      unsigned long long *out, const char *origin)
{
    const struct lg_json *v = lg_json_obj_get(root, key);
    long long n;

    if (v == NULL) {
        return 0;
    }
    if (v->type != LG_JSON_NUM) {
        return qos_fail(m, "%s: %s must be an integer number of kbit/s", origin, key);
    }
    n = lg_json_get_int(root, key, -1);
    if (n < 0 || (unsigned long long)n > QOS_MAX_KBIT) {
        return qos_fail(m, "%s: %s must be within [0,%llu] kbit/s (0 = no limit)",
                        origin, key, QOS_MAX_KBIT);
    }
    *out = (unsigned long long)n;
    return 0;
}

static int parse_devs(struct qos_model *m, const struct lg_json *root, const char *key,
                      enum qos_role role, const char *origin)
{
    const struct lg_json *arr = lg_json_obj_get(root, key);

    if (arr == NULL) {
        return 0;
    }
    if (arr->type != LG_JSON_ARR) {
        return qos_fail(m, "%s: %s must be an array of interface names", origin, key);
    }
    for (size_t i = 0; i < arr->count; i++) {
        const struct lg_json *item = lg_json_at(arr, i);
        const char *name = lg_json_str(item);

        if (name == NULL || !dev_name_ok(name)) {
            return qos_fail(m, "%s: %s[%zu] is not an interface name "
                            "(1..%d of A-Z a-z 0-9 . _ -)",
                            origin, key, i, IF_NAMESIZE - 1);
        }
        if (dev_known(m, name)) {
            return qos_fail(m, "%s: %s[%zu]: %s is named twice", origin, key, i, name);
        }
        if (m->ndevs >= QOS_MAX_DEVS) {
            return qos_fail(m, "%s: too many devices (max %d)", origin, QOS_MAX_DEVS);
        }
        snprintf(m->devs[m->ndevs].name, IF_NAMESIZE, "%s", name);
        m->devs[m->ndevs].role = role;
        m->ndevs++;
    }
    return 0;
}

static int parse_aqm(struct qos_model *m, const struct lg_json *root, const char *origin)
{
    const struct lg_json *aqm = lg_json_obj_get(root, "aqm");
    const char *kind;
    long long v;

    if (aqm == NULL) {
        return 0;
    }
    if (aqm->type != LG_JSON_OBJ) {
        return qos_fail(m, "%s: aqm must be an object", origin);
    }
    kind = lg_json_get_str(aqm, "kind", "fq_codel");
    if (strcmp(kind, "fq_codel") != 0) {
        return qos_fail(m, "%s: aqm.kind: this kernel builds fq_codel only "
                        "(CONFIG_NET_SCH_FQ_CODEL=y; TBF, CAKE and the others are "
                        "not set)", origin);
    }
    v = lg_json_get_int(aqm, "limit", QOS_DEFAULT_LIMIT);
    if (v < 16 || v > 65536) {
        return qos_fail(m, "%s: aqm.limit must be within [16,65536] packets", origin);
    }
    m->aqm_limit = (int)v;
    v = lg_json_get_int(aqm, "target_ms", QOS_DEFAULT_TARGET_MS);
    if (v < 1 || v > 1000) {
        return qos_fail(m, "%s: aqm.target_ms must be within [1,1000]", origin);
    }
    m->aqm_target_ms = (int)v;
    v = lg_json_get_int(aqm, "interval_ms", QOS_DEFAULT_INTERVAL_MS);
    if (v < 1 || v > 1000) {
        return qos_fail(m, "%s: aqm.interval_ms must be within [1,1000]", origin);
    }
    m->aqm_interval_ms = (int)v;
    return 0;
}

int qos_parse(struct qos_model *m, const char *text, size_t len, const char *origin)
{
    struct lg_json *root;
    char err[160] = "";
    const char *schema;
    const char *where = origin != NULL ? origin : "the document";
    long long burst;

    qos_init(m);
    if (text == NULL || len == 0) {
        return qos_fail(m, "%s: empty", where);
    }
    root = lg_json_parse(text, err, sizeof(err));
    if (root == NULL) {
        return qos_fail(m, "%s: %s", where, err[0] != '\0' ? err : "not JSON");
    }
    if (root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        return qos_fail(m, "%s: the document must be a JSON object", where);
    }
    schema = lg_json_get_str(root, "schema", "");
    if (strcmp(schema, "v5.qos.v1") != 0) {
        lg_json_free(root);
        return qos_fail(m, "%s: schema must be \"v5.qos.v1\" (got \"%s\")", where, schema);
    }
    m->enabled = lg_json_get_bool(root, "enabled", 0);
    if (parse_kbit(m, root, "upload_kbit", &m->upload_kbit, where) != 0 ||
        parse_kbit(m, root, "download_kbit", &m->download_kbit, where) != 0 ||
        parse_devs(m, root, "wan_devices", QOS_ROLE_WAN, where) != 0 ||
        parse_devs(m, root, "lan_devices", QOS_ROLE_LAN, where) != 0 ||
        parse_aqm(m, root, where) != 0) {
        lg_json_free(root);
        return -1;
    }
    burst = lg_json_get_int(root, "burst_ms", (long long)QOS_DEFAULT_BURST_MS);
    if (burst < 1 || burst > 1000) {
        lg_json_free(root);
        return qos_fail(m, "%s: burst_ms must be within [1,1000]", where);
    }
    m->burst_ms = (unsigned)burst;
    {
        const char *mode = lg_json_get_str(root, "mode", "per-device");
        const struct lg_json *node_uplink = lg_json_obj_get(root, "uplink");
        const struct lg_json *node_stage = lg_json_obj_get(root, "stage");
        size_t nwan = 0;
        size_t nlan = 0;

        for (size_t i = 0; i < m->ndevs; i++) {
            if (m->devs[i].role == QOS_ROLE_WAN) {
                nwan++;
            } else {
                nlan++;
            }
        }
        if (strcmp(mode, "per-device") == 0) {
            m->mode = QOS_MODE_PER_DEVICE;
            if (node_uplink != NULL || node_stage != NULL) {
                lg_json_free(root);
                return qos_fail(m, "%s: uplink and stage are aggregate-mode keys, "
                                "but mode is \"per-device\"", where);
            }
            if (m->upload_kbit > 0 && nwan == 0) {
                lg_json_free(root);
                return qos_fail(m, "%s: upload_kbit is set but wan_devices names no device",
                                where);
            }
            if (m->download_kbit > 0 && nlan == 0) {
                lg_json_free(root);
                return qos_fail(m, "%s: download_kbit is set but lan_devices names no device",
                                where);
            }
        } else if (strcmp(mode, "aggregate") == 0) {
            const char *up = lg_json_get_str(root, "uplink", "auto");
            const char *stage = lg_json_get_str(root, "stage", QOS_DEFAULT_STAGE);

            m->mode = QOS_MODE_AGGREGATE;
            if (nlan != 0) {
                lg_json_free(root);
                return qos_fail(m, "%s: aggregate shapes the uplink, not the ports: "
                                "lan_devices belongs to mode \"per-device\"", where);
            }
            if (nwan == 0) {
                lg_json_free(root);
                return qos_fail(m, "%s: aggregate needs wan_devices, the devices the "
                                "uplink may be on", where);
            }
            if (!dev_name_ok(stage)) {
                lg_json_free(root);
                return qos_fail(m, "%s: stage must be an interface name", where);
            }
            if (dev_known(m, stage)) {
                lg_json_free(root);
                return qos_fail(m, "%s: stage %s is also a shaped device", where, stage);
            }
            if (strcmp(up, "auto") != 0 && (!dev_name_ok(up) || !dev_known(m, up))) {
                lg_json_free(root);
                return qos_fail(m, "%s: uplink must be \"auto\" or one of wan_devices "
                                "(got \"%s\")", where, up);
            }
            if (m->enabled && m->upload_kbit == 0 && m->download_kbit == 0) {
                lg_json_free(root);
                return qos_fail(m, "%s: aggregate with no upload_kbit and no "
                                "download_kbit shapes nothing", where);
            }
            snprintf(m->uplink, sizeof(m->uplink), "%s", up);
            snprintf(m->stage, sizeof(m->stage), "%s", stage);
        } else {
            lg_json_free(root);
            return qos_fail(m, "%s: mode must be \"per-device\" or \"aggregate\" "
                            "(got \"%s\")", where, mode);
        }
    }
    lg_json_free(root);
    return 0;
}

int qos_parse_file(struct qos_model *m, const char *path)
{
    char *text = malloc(65536);
    size_t len = 0;
    int rc;

    if (text == NULL) {
        return qos_fail(m, "%s: out of memory", path);
    }
    if (lg_read_file(path, text, 65536, &len) != 0) {
        free(text);
        return qos_fail(m, "%s: cannot read the document", path);
    }
    rc = qos_parse(m, text, len, path);
    free(text);
    return rc;
}

size_t qos_plan(const struct qos_model *m, struct qos_dev *out, size_t max)
{
    size_t n = 0;

    for (size_t i = 0; i < m->ndevs && n < max; i++) {
        out[n] = m->devs[i];
        out[n].rate_kbit = 0;
        if (m->enabled) {
            out[n].rate_kbit = m->devs[i].role == QOS_ROLE_WAN ? m->upload_kbit
                                                              : m->download_kbit;
        }
        n++;
    }
    return n;
}

size_t qos_plan_agg(const struct qos_model *m, const char *uplink,
                    struct qos_dev *out, size_t max)
{
    size_t n = 0;
    int have = uplink != NULL && uplink[0] != '\0';

    for (size_t i = 0; i < m->ndevs && n < max; i++) {
        if (m->devs[i].role != QOS_ROLE_WAN) {
            continue;
        }
        out[n] = m->devs[i];
        out[n].rate_kbit = 0;
        out[n].mirror = 0;
        if (m->enabled && have && strcmp(m->devs[i].name, uplink) == 0) {
            /* The limit belongs to the path: only the device carrying it now
             * gets a rate, and every other candidate must carry none, which is
             * how a path change removes the shaping the old device had. */
            out[n].rate_kbit = m->upload_kbit;
            out[n].mirror = m->download_kbit > 0;
        }
        n++;
    }
    if (n < max && m->stage[0] != '\0') {
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].name, IF_NAMESIZE, "%s", m->stage);
        out[n].role = QOS_ROLE_STAGE;
        out[n].rate_kbit = (m->enabled && have) ? m->download_kbit : 0;
        out[n].mirror = 0;
        n++;
    }
    return n;
}

int qos_default_dev(const char *text, char *out, size_t outsz)
{
    const char *p = text;
    char best[IF_NAMESIZE] = "";
    long best_metric = -1;
    int nrows = 0;

    if (out != NULL && outsz > 0) {
        out[0] = '\0';
    }
    if (text == NULL || out == NULL || outsz == 0) {
        return -1;
    }
    while (*p != '\0') {
        char line[256];
        const char *q = p;
        char *field[11];
        size_t nf = 0;
        char *s;

        while (*q != '\0' && *q != '\n') {
            q++;
        }
        if ((size_t)(q - p) < sizeof(line)) {
            size_t len = (size_t)(q - p);

            memcpy(line, p, len);
            line[len] = '\0';
            s = line;
            while (nf < 11) {
                while (*s == ' ' || *s == '\t') {
                    s++;
                }
                if (*s == '\0') {
                    break;
                }
                field[nf++] = s;
                while (*s != '\0' && *s != ' ' && *s != '\t') {
                    s++;
                }
                if (*s != '\0') {
                    *s++ = '\0';
                }
            }
            /* /proc/net/route: Iface Destination Gateway Flags RefCnt Use Metric
             * Mask MTU Window IRTT. A default route is destination 0.0.0.0 with
             * mask 0.0.0.0 and the up flag; the arbiter gives them metrics, and
             * the lowest metric is the one the box actually uses (ADR-0020). */
            if (nf >= 8 && strcmp(field[0], "Iface") != 0) {
                unsigned long flags = strtoul(field[3], NULL, 16);

                nrows++;
                if (strcmp(field[1], "00000000") == 0 &&
                    strcmp(field[7], "00000000") == 0 && (flags & 0x1UL) != 0) {
                    long metric = strtol(field[6], NULL, 10);

                    if (best_metric < 0 || metric < best_metric) {
                        best_metric = metric;
                        snprintf(best, sizeof(best), "%s", field[0]);
                    }
                }
            }
        }
        p = *q == '\n' ? q + 1 : q;
    }
    if (nrows == 0) {
        return -1;
    }
    if (best_metric < 0) {
        return 0;
    }
    snprintf(out, outsz, "%s", best);
    return 1;
}

static unsigned long long burst_bytes(const struct qos_model *m,
                                      unsigned long long kbit)
{
    unsigned long long bytes;

    /* The rule tc itself uses for a shaper: one burst interval at the rate, and
     * never less than what an MTU-sized queue of frames needs. */
    bytes = kbit * (unsigned long long)m->burst_ms / 8ULL;
    if (bytes < (unsigned long long)QOS_QUANTUM * 10ULL) {
        bytes = (unsigned long long)QOS_QUANTUM * 10ULL;
    }
    if (bytes > 8ULL * 1024ULL * 1024ULL) {
        bytes = 8ULL * 1024ULL * 1024ULL;
    }
    return bytes;
}

int qos_render(const struct qos_model *m, const char *dev, unsigned long long want_kbit,
               char *out, size_t outsz)
{
    int n;

    if (out == NULL || outsz == 0) {
        return -1;
    }
    if (want_kbit == 0) {
        n = snprintf(out, outsz, "qdisc del dev %s root\n", dev);
        return n > 0 && (size_t)n < outsz ? 1 : -1;
    }
    n = snprintf(out, outsz,
                 "qdisc replace dev %s root handle " QOS_HANDLE " htb default 1\n"
                 "class replace dev %s parent " QOS_HANDLE " classid " QOS_CLASS
                 " htb rate %llukbit ceil %llukbit burst %llu cburst %llu quantum %d\n"
                 "qdisc replace dev %s parent " QOS_CLASS " handle 10: fq_codel "
                 "limit %d target %dms interval %dms\n",
                 dev, dev, want_kbit, want_kbit, burst_bytes(m, want_kbit),
                 burst_bytes(m, want_kbit), QOS_QUANTUM, dev, m->aqm_limit,
                 m->aqm_target_ms, m->aqm_interval_ms);
    if (n <= 0 || (size_t)n >= outsz) {
        return -1;
    }
    return 3;
}

int qos_render_mirror(const char *dev, const char *stage, int want, char *out, size_t outsz)
{
    int n;

    if (out == NULL || outsz == 0 || dev == NULL || stage == NULL) {
        return -1;
    }
    if (!want) {
        /* Deleting the ingress qdisc takes its filters with it: one command
         * removes the redirect and the hook it hung on. */
        n = snprintf(out, outsz, "qdisc del dev %s ingress\n", dev);
        return n > 0 && (size_t)n < outsz ? 1 : -1;
    }
    /* Three commands, not two: the ingress qdisc is replaced (which works -
     * measured on the box), and the filter is deleted and added rather than
     * "replaced", because `tc filter replace` answers EEXIST the moment the
     * filter is there ("RTNETLINK answers: File exists", rc 2, measured
     * 2026-11-20), and a redirect that is never installed leaves the download
     * side unlimited while the egress half looks right. The delete on an empty
     * parent answers an error this daemon ignores, which is why the render is
     * idempotent in both directions. */
    n = snprintf(out, outsz,
                 "qdisc replace dev %s handle ffff: ingress\n"
                 "filter del dev %s parent ffff:\n"
                 "filter add dev %s parent ffff: protocol all prio 1 matchall "
                 "action mirred egress redirect dev %s\n",
                 dev, dev, dev, stage);
    if (n <= 0 || (size_t)n >= outsz) {
        return -1;
    }
    return 3;
}

/* tc prints a rate as "<number><unit>" with the unit in bit, Kbit, Mbit or
 * Gbit, and it may print a fraction (4.8Mbit). Convert to kbit. */
static int rate_to_kbit(const char *text, long long *out)
{
    char *end = NULL;
    double value;
    double mult;
    size_t n;

    if (text == NULL || text[0] == '\0') {
        return -1;
    }
    value = strtod(text, &end);
    if (end == NULL || end == text || value < 0.0) {
        return -1;
    }
    while (*end == ' ') {
        end++;
    }
    n = strlen(end);
    if (n == 0) {
        mult = 0.001; /* bare bits per second */
    } else if (strcmp(end, "bit") == 0 || strcmp(end, "bps") == 0) {
        mult = 0.001;
    } else if (strcmp(end, "Kbit") == 0 || strcmp(end, "kbit") == 0 ||
               strcmp(end, "Kbps") == 0 || strcmp(end, "kbps") == 0) {
        mult = 1.0;
    } else if (strcmp(end, "Mbit") == 0 || strcmp(end, "mbit") == 0 ||
               strcmp(end, "Mbps") == 0 || strcmp(end, "mbps") == 0) {
        mult = 1000.0;
    } else if (strcmp(end, "Gbit") == 0 || strcmp(end, "gbit") == 0 ||
               strcmp(end, "Gbps") == 0 || strcmp(end, "gbps") == 0) {
        mult = 1000000.0;
    } else {
        return -1;
    }
    *out = (long long)(value * mult + 0.5);
    return 0;
}

/* Text, not "-j": the JSON writer prints "[Unknown qdisc, optlen=64]" inside its
 * options object whenever the running tc does not know a kind, which is not
 * JSON at all - and on this image it did not know any kind (see
 * tools/build/iproute2_build.sh: a static tc has no module registry). The
 * one-line text form ("tc -o ...", records separated by \r) carries the kind,
 * the handle and the parent whatever the encoder can decode, and the class's
 * rate once it can. */
static const char *record_next(const char *p, size_t *len)
{
    const char *q;

    while (*p == '\n' || *p == '\r') {
        p++;
    }
    if (*p == '\0') {
        return NULL;
    }
    q = p;
    while (*q != '\0' && *q != '\n' && *q != '\r') {
        q++;
    }
    *len = (size_t)(q - p);
    return p;
}

static int record_has(const char *rec, size_t len, const char *needle, size_t nlen)
{
    if (nlen > len) {
        return 0;
    }
    for (size_t i = 0; i + nlen <= len; i++) {
        if (memcmp(rec + i, needle, nlen) == 0) {
            return 1;
        }
    }
    return 0;
}

struct qos_verdict qos_judge(const char *qdisc_text, const char *class_text,
                             unsigned long long want_kbit, int dev_present)
{
    struct qos_verdict v = {QOS_UNJUDGED, "unjudged", -1};
    int ours = 0;
    int leaf = 0;

    if (!dev_present) {
        /* A missing device is only a failure when the document asks it to carry
         * a limit. With rate 0 there is nothing to enforce, so a box whose AP
         * has not come up (ap-mld0) must not read a shaping fault for a limit
         * nobody set - that is a false red on a row about queueing. */
        if (want_kbit == 0) {
            v.state = QOS_ABSENT;
            v.code = "absent";
        } else {
            v.state = QOS_NO_DEVICE;
            v.code = "no-device";
        }
        return v;
    }
    if (qdisc_text == NULL || qdisc_text[0] == '\0') {
        /* tc said nothing about the device it was asked about: no verdict. */
        return v;
    }
    for (const char *p = qdisc_text; p != NULL && *p != '\0';) {
        size_t len = 0;
        const char *rec = record_next(p, &len);

        if (rec == NULL) {
            break;
        }
        if (record_has(rec, len, "qdisc htb 1:", 12) &&
            record_has(rec, len, " root", 5)) {
            ours = 1;
        }
        if (record_has(rec, len, "qdisc fq_codel 10:", 17) &&
            record_has(rec, len, " parent 1:1", 11)) {
            leaf = 1;
        }
        p = rec + len;
    }
    if (want_kbit == 0) {
        if (ours) {
            v.state = QOS_DRIFT;
            v.code = "leftover";
        } else {
            v.state = QOS_ABSENT;
            v.code = "absent";
        }
        return v;
    }
    if (!ours) {
        v.state = QOS_DRIFT;
        v.code = "missing";
        return v;
    }
    for (const char *p = class_text; p != NULL && *p != '\0';) {
        size_t len = 0;
        const char *rec = record_next(p, &len);
        char line[256];
        char *rate;
        size_t n;

        if (rec == NULL) {
            break;
        }
        p = rec + len;
        n = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        memcpy(line, rec, n);
        line[n] = '\0';
        if (strstr(line, "class htb 1:1") == NULL) {
            continue;
        }
        rate = strstr(line, " rate ");
        if (rate == NULL) {
            continue;
        }
        rate += 6;
        n = 0;
        while (rate[n] != '\0' && rate[n] != ' ') {
            n++;
        }
        rate[n] = '\0';
        if (rate_to_kbit(rate, &v.have_kbit) == 0) {
            break;
        }
    }
    if (v.have_kbit < 0) {
        /* An htb root with no readable class rate is not the document either:
         * the rate is the whole point of the shape. A tc that cannot print the
         * options (or one that never got them) lands here. */
        v.state = QOS_DRIFT;
        v.code = "no-rate";
        return v;
    }
    {
        long long want = (long long)want_kbit;
        long long tol = want / 100 + 1;

        if (v.have_kbit < want - tol || v.have_kbit > want + tol) {
            v.state = QOS_DRIFT;
            v.code = "rate";
            return v;
        }
    }
    if (!leaf) {
        v.state = QOS_DRIFT;
        v.code = "no-aqm";
        return v;
    }
    v.state = QOS_SHAPED;
    v.code = "shaped";
    return v;
}

struct qos_verdict qos_judge_mirror(const char *qdisc_text, const char *filter_text,
                                    const char *stage, int stage_up, int want)
{
    struct qos_verdict v = {QOS_UNJUDGED, "unjudged", -1};
    int ingress = 0;
    int matchall = 0;
    int redirect = 0;

    if (qdisc_text == NULL || qdisc_text[0] == '\0') {
        /* tc said nothing about the device it was asked about: no verdict. */
        return v;
    }
    for (const char *p = qdisc_text; *p != '\0';) {
        size_t len = 0;
        const char *rec = record_next(p, &len);

        if (rec == NULL) {
            break;
        }
        if (record_has(rec, len, "qdisc ingress ffff:", sizeof("qdisc ingress ffff:") - 1)) {
            ingress = 1;
        }
        p = rec + len;
    }
    if (!want) {
        if (ingress) {
            v.state = QOS_DRIFT;
            v.code = "mirror-leftover";
        } else {
            v.state = QOS_ABSENT;
            v.code = "absent";
        }
        return v;
    }
    if (!stage_up) {
        /* An ifb that is absent or administratively down transmits nothing
         * (ifb_open is what starts the tasklet that puts a frame back on its
         * way), so a queue on it would shape packets nobody receives. Named
         * before the redirect, because installing the redirect first would be a
         * repair that cannot help. v5netd holds the stage up; the stage's own
         * entry says "no-device" when it is missing altogether. */
        v.state = QOS_NO_DEVICE;
        v.code = "stage-down";
        return v;
    }
    if (!ingress) {
        /* The hook the redirect hangs on is not there, so nothing the uplink
         * receives passes the stage: the download limit is not in force. */
        v.state = QOS_DRIFT;
        v.code = "no-ingress";
        return v;
    }
    if (filter_text != NULL) {
        for (const char *p = filter_text; *p != '\0';) {
            size_t len = 0;
            const char *rec = record_next(p, &len);

            if (rec == NULL) {
                break;
            }
            if (record_has(rec, len, "matchall", sizeof("matchall") - 1)) {
                matchall = 1;
            }
            if (record_has(rec, len, "mirred", sizeof("mirred") - 1) &&
                record_has(rec, len, stage, strlen(stage))) {
                redirect = 1;
            }
            p = rec + len;
        }
    }
    if (!matchall) {
        v.state = QOS_DRIFT;
        v.code = "no-filter";
        return v;
    }
    if (!redirect) {
        v.state = QOS_DRIFT;
        v.code = "no-redirect";
        return v;
    }
    v.state = QOS_SHAPED;
    v.code = "mirrored";
    return v;
}

struct qos_verdict qos_mirror_verdict(struct qos_verdict egress, struct qos_verdict mirror)
{
    if (!qos_ok(egress)) {
        return egress;
    }
    if (qos_ok(mirror)) {
        mirror.have_kbit = egress.have_kbit;
    }
    return mirror;
}

int qos_ok(struct qos_verdict v)
{
    if (v.state == QOS_SHAPED) {
        return 1;
    }
    return v.state == QOS_ABSENT;
}

int qos_repairable(struct qos_verdict v)
{
    return v.state == QOS_DRIFT;
}

int qos_may_reapply(struct qos_verdict v, long long now_ms, long long last_ms,
                    long long gap_ms, int applied_in_hour, int max_per_hour)
{
    if (!qos_repairable(v)) {
        return 0;
    }
    if (max_per_hour > 0 && applied_in_hour >= max_per_hour) {
        return 0;
    }
    if (last_ms > 0 && now_ms - last_ms < gap_ms) {
        return 0;
    }
    return 1;
}

const char *qos_state_word(enum qos_state s)
{
    switch (s) {
    case QOS_ABSENT:
        return "absent";
    case QOS_SHAPED:
        return "shaped";
    case QOS_DRIFT:
        return "drift";
    case QOS_NO_DEVICE:
        return "no-device";
    case QOS_NO_TC:
        return "no-tc";
    case QOS_NO_UPLINK:
        return "no-uplink";
    case QOS_UNJUDGED:
    default:
        return "unjudged";
    }
}

int qos_model_json(const struct qos_model *m, char *out, size_t outsz)
{
    struct lg_buf b;

    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":\"v5.qos.model.v1\",\"version\":1,\"enabled\":");
    lg_buf_puts(&b, m->enabled ? "true" : "false");
    lg_buf_puts(&b, ",\"mode\":");
    lg_buf_put_json_string(&b, m->mode == QOS_MODE_AGGREGATE ? "aggregate" : "per-device");
    lg_buf_puts(&b, ",\"uplink\":");
    lg_buf_put_json_string(&b, m->uplink);
    lg_buf_puts(&b, ",\"stage\":");
    lg_buf_put_json_string(&b, m->stage);
    lg_buf_puts(&b, ",\"upload_kbit\":");
    lg_buf_putf(&b, "%llu", m->upload_kbit);
    lg_buf_puts(&b, ",\"download_kbit\":");
    lg_buf_putf(&b, "%llu", m->download_kbit);
    lg_buf_puts(&b, ",\"devices\":[");
    for (size_t i = 0; i < m->ndevs; i++) {
        if (i > 0) {
            lg_buf_putc(&b, ',');
        }
        lg_buf_puts(&b, "{\"name\":");
        lg_buf_put_json_string(&b, m->devs[i].name);
        lg_buf_puts(&b, ",\"role\":\"");
        lg_buf_puts(&b, m->devs[i].role == QOS_ROLE_WAN ? "wan" : "lan");
        lg_buf_puts(&b, "\"}");
    }
    lg_buf_puts(&b, "],\"aqm\":{\"kind\":\"fq_codel\",\"limit\":");
    lg_buf_putf(&b, "%d", m->aqm_limit);
    lg_buf_puts(&b, ",\"target_ms\":");
    lg_buf_putf(&b, "%d", m->aqm_target_ms);
    lg_buf_puts(&b, ",\"interval_ms\":");
    lg_buf_putf(&b, "%d", m->aqm_interval_ms);
    lg_buf_puts(&b, "},\"burst_ms\":");
    lg_buf_putf(&b, "%u", m->burst_ms);
    lg_buf_puts(&b, "}");
    if (b.failed || b.len + 1 > outsz) {
        lg_buf_free(&b);
        if (outsz > 0) {
            out[0] = '\0';
        }
        return -1;
    }
    memcpy(out, b.data, b.len);
    out[b.len] = '\0';
    lg_buf_free(&b);
    return 0;
}
