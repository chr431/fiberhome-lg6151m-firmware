/* test_v5qos - the host half of the egress shaping owner.
 *
 * Every decision v5qos makes is in qos_core: what a document means, what
 * commands it renders, and what tc's answer is worth. So this test judges all
 * three without a kernel, a device or root - which is the only way a shape can
 * be trusted on a box whose LAN the operator is reading the page through.
 */
#include "qos_core.h"
#include "lg_util.h"

#include <stdio.h>
#include <string.h>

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
        printf("FAIL line %d: %s:\n  got  '%s'\n  want '%s'\n", line, what,
               got != NULL ? got : "(null)", want);
        failures++;
    }
}

#define CHECK_STR(got, want) check_str((got), (want), #got, __LINE__)

static const char *k_full =
    "{"
    "\"schema\":\"v5.qos.v1\","
    "\"enabled\":true,"
    "\"upload_kbit\":50000,"
    "\"download_kbit\":500000,"
    "\"wan_devices\":[\"wwan0\",\"eth1\"],"
    "\"lan_devices\":[\"eth0\",\"ap-mld0\"],"
    "\"aqm\":{\"kind\":\"fq_codel\",\"limit\":2048,\"target_ms\":4,\"interval_ms\":50},"
    "\"burst_ms\":20"
    "}";

/* Verbatim from the box, 2026-11-20 (tc -o ..., records separated by \r). */
static const char *k_qdisc_shaped =
    "qdisc htb 1: root refcnt 2 r2q 10 default 0x1 direct_packets_stat 0 "
    "direct_qlen 1000\r"
    "qdisc fq_codel 10: parent 1:1 limit 1024p flows 1024 quantum 1514 target 5ms "
    "interval 100ms memory_limit 4Mb ecn drop_batch 64 \r";

static const char *k_class_500m =
    "class htb 1:1 root leaf 10: prio 0 rate 500Mbit ceil 500Mbit burst 1250000b "
    "cburst 1250000b\r";

static void test_parse(void)
{
    struct qos_model m;
    struct qos_dev plan[QOS_MAX_DEVS];

    CHECK(qos_parse(&m, k_full, strlen(k_full), "t.json") == 0);
    CHECK(m.enabled == 1);
    CHECK(m.upload_kbit == 50000);
    CHECK(m.download_kbit == 500000);
    CHECK(m.ndevs == 4);
    CHECK(m.aqm_limit == 2048);
    CHECK(m.aqm_target_ms == 4);
    CHECK(m.aqm_interval_ms == 50);
    CHECK(m.burst_ms == 20);
    CHECK_STR(m.devs[0].name, "wwan0");
    CHECK(m.devs[0].role == QOS_ROLE_WAN);
    CHECK_STR(m.devs[2].name, "eth0");
    CHECK(m.devs[2].role == QOS_ROLE_LAN);

    /* The plan is the document's roles against its rates, and nothing when the
     * document is off: an off document must first *remove* what an earlier one
     * installed, so every device stays in the plan with rate 0. */
    CHECK(qos_plan(&m, plan, QOS_MAX_DEVS) == 4);
    CHECK(plan[0].rate_kbit == 50000);
    CHECK(plan[2].rate_kbit == 500000);
    m.enabled = 0;
    CHECK(qos_plan(&m, plan, QOS_MAX_DEVS) == 4);
    CHECK(plan[0].rate_kbit == 0);
    CHECK(plan[2].rate_kbit == 0);

    /* The shipped default: off, and still a valid document. */
    {
        static const char *off = "{\"schema\":\"v5.qos.v1\",\"enabled\":false}";

        CHECK(qos_parse(&m, off, strlen(off), "d") == 0);
        CHECK(m.enabled == 0);
        CHECK(m.ndevs == 0);
        CHECK(m.aqm_limit == QOS_DEFAULT_LIMIT);
    }
}

static void test_refuse(void)
{
    struct qos_model m;
    static const char *cases[] = {
        "{\"schema\":\"v5.qos.v2\",\"enabled\":false}",
        "{\"schema\":\"v5.qos.v1\",\"upload_kbit\":\"fast\"}",
        "{\"schema\":\"v5.qos.v1\",\"upload_kbit\":999999999999}",
        "{\"schema\":\"v5.qos.v1\",\"enabled\":true,\"upload_kbit\":5000}",
        "{\"schema\":\"v5.qos.v1\",\"enabled\":true,\"download_kbit\":5000}",
        "{\"schema\":\"v5.qos.v1\",\"enabled\":true,\"upload_kbit\":5000,"
        "\"wan_devices\":[\"../etc/passwd\"]}",
        "{\"schema\":\"v5.qos.v1\",\"enabled\":true,\"upload_kbit\":5000,"
        "\"wan_devices\":[\"wwan0\",\"wwan0\"]}",
        "{\"schema\":\"v5.qos.v1\",\"aqm\":{\"kind\":\"cake\"}}",
        "{\"schema\":\"v5.qos.v1\",\"aqm\":{\"limit\":1}}",
        "{\"schema\":\"v5.qos.v1\",\"burst_ms\":0}",
        "{\"schema\":\"v5.qos.v1\",\"burst_ms\":5000}",
        "not json at all",
        "[]"
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int rc = qos_parse(&m, cases[i], strlen(cases[i]), "t.json");

        checks++;
        if (rc == 0) {
            printf("FAIL: case %zu was accepted: %s\n", i, cases[i]);
            failures++;
        } else if (m.err[0] == '\0') {
            printf("FAIL: case %zu was refused without a reason\n", i);
            failures++;
        }
    }
    /* The refusal names the document, so a box with two copies says which. */
    (void)qos_parse(&m, cases[0], strlen(cases[0]), "/data/v5/etc/qos.json");
    CHECK(strstr(m.err, "/data/v5/etc/qos.json") != NULL);
}

static void test_render(void)
{
    struct qos_model m;
    char out[QOS_RENDER_MAX];
    static const char *want =
        "qdisc replace dev eth0 root handle 1: htb default 1\n"
        "class replace dev eth0 parent 1: classid 1:1 htb rate 500000kbit "
        "ceil 500000kbit burst 1250000 cburst 1250000 quantum 1514\n"
        "qdisc replace dev eth0 parent 1:1 handle 10: fq_codel limit 2048 "
        "target 4ms interval 50ms\n";

    CHECK(qos_parse(&m, k_full, strlen(k_full), "t") == 0);
    CHECK(qos_render(&m, "eth0", 500000, out, sizeof(out)) == 3);
    CHECK_STR(out, want);

    /* The removal path is one line, and it names the root (never a handle a
     * foreign qdisc might own). */
    CHECK(qos_render(&m, "eth0", 0, out, sizeof(out)) == 1);
    CHECK_STR(out, "qdisc del dev eth0 root\n");

    /* A small rate keeps a burst big enough for an MTU-sized queue: 1000 kbit
     * at 20 ms is 2500 B, below 10 MTUs, so the floor is what is rendered. */
    CHECK(qos_render(&m, "wwan0", 1000, out, sizeof(out)) == 3);
    CHECK(strstr(out, "burst 15140 cburst 15140") != NULL);
}

static void judge_case(const char *qdisc, const char *klass, unsigned long long want,
                       int present, enum qos_state state, const char *code)
{
    struct qos_verdict v = qos_judge(qdisc, klass, want, present);

    checks++;
    if (v.state != state || strcmp(v.code, code) != 0) {
        printf("FAIL: judge(%llu) got %s/%s want %s/%s\n", want, qos_state_word(v.state),
               v.code, qos_state_word(state), code);
        failures++;
    }
}

static void test_judge(void)
{
    judge_case(k_qdisc_shaped, k_class_500m, 500000, 1, QOS_SHAPED, "shaped");
    /* tc prints rates in whichever unit is shortest, and a shaper set in kbit
     * reads back as Mbit: 8000 kbit is 8Mbit on the box (measured 2026-11-20). */
    judge_case(k_qdisc_shaped, "", 500000, 1, QOS_DRIFT, "no-rate");
    judge_case("qdisc mq 0: root \r", "", 500000, 1, QOS_DRIFT, "missing");
    judge_case(k_qdisc_shaped, k_class_500m, 100000, 1, QOS_DRIFT, "rate");
    judge_case(k_qdisc_shaped, k_class_500m, 0, 1, QOS_DRIFT, "leftover");
    judge_case("qdisc noqueue 0: root refcnt 2 \r", "", 0, 1, QOS_ABSENT, "absent");
    /* A root htb this daemon did not install (handle 2:) is not ours: the
     * disabled document must not delete somebody else's discipline. */
    judge_case("qdisc htb 2: root refcnt 2 r2q 10 default 0x1\r", "", 0, 1,
               QOS_ABSENT, "absent");
    judge_case(k_qdisc_shaped, k_class_500m, 500000, 0, QOS_NO_DEVICE, "no-device");
    /* No device and no limit to enforce is not a fault: an AP that has not come
     * up must not paint this row red while nothing is being shaped. */
    judge_case("", "", 0, 0, QOS_ABSENT, "absent");
    judge_case("garbage", "garbage", 500000, 1, QOS_DRIFT, "missing");
    judge_case("", "", 500000, 1, QOS_UNJUDGED, "unjudged");
    /* Our htb and the right rate, but no AQM leaf: the document asks for a
     * queue with the box's active queue management, and half of it is drift. */
    judge_case("qdisc htb 1: root refcnt 2 r2q 10 default 0x1\r", k_class_500m,
               500000, 1, QOS_DRIFT, "no-aqm");
    /* Records separated by \n work the same as \r: an operator's tty prints one
     * per line, and the parser must not care which. */
    judge_case("qdisc htb 1: root refcnt 2\nqdisc fq_codel 10: parent 1:1\n",
               "class htb 1:1 root leaf 10: prio 0 rate 500Mbit\n", 500000, 1,
               QOS_SHAPED, "shaped");

    {
        struct qos_verdict shaped = qos_judge(k_qdisc_shaped, k_class_500m, 500000, 1);
        struct qos_verdict absent = qos_judge("qdisc noqueue 0: root refcnt 2 \r", "", 0, 1);
        struct qos_verdict nodev = qos_judge("", "", 500000, 0);

        CHECK(qos_ok(shaped) == 1);
        CHECK(qos_ok(absent) == 1);
        CHECK(qos_ok(nodev) == 0);
        CHECK(shaped.have_kbit == 500000);
        CHECK(qos_repairable(shaped) == 0);
        CHECK(qos_repairable(nodev) == 0);
        CHECK(qos_repairable(qos_judge("[]", "[]", 500000, 1)) == 1);
    }
}

static void test_budget(void)
{
    struct qos_verdict drift = qos_judge("qdisc mq 0: root \r", "", 500000, 1);
    struct qos_verdict ok = qos_judge(k_qdisc_shaped, k_class_500m, 500000, 1);

    CHECK(qos_may_reapply(drift, 100000, 0, 5000, 0, 60) == 1);
    CHECK(qos_may_reapply(drift, 100000, 97000, 5000, 0, 60) == 0);
    CHECK(qos_may_reapply(drift, 100000, 90000, 5000, 0, 60) == 1);
    CHECK(qos_may_reapply(drift, 100000, 0, 5000, 60, 60) == 0);
    CHECK(qos_may_reapply(drift, 100000, 0, 5000, 60, 0) == 1);
    CHECK(qos_may_reapply(ok, 100000, 0, 5000, 0, 60) == 0);
}

/* The aggregate shape (ADR-0031, 2026-11-20): the limit belongs to the path the
 * box actually uses, so the document names the devices it may uplink through and
 * /proc/net/route says which one carries it now. */
static const char *k_agg =
    "{"
    "\"schema\":\"v5.qos.v1\","
    "\"enabled\":true,"
    "\"mode\":\"aggregate\","
    "\"uplink\":\"auto\","
    "\"stage\":\"ifb0\","
    "\"upload_kbit\":20000,"
    "\"download_kbit\":100000,"
    "\"wan_devices\":[\"wwan0\",\"eth1\"],"
    "\"aqm\":{\"kind\":\"fq_codel\",\"limit\":1024,\"target_ms\":5,\"interval_ms\":100}"
    "}";

static void test_parse_aggregate(void)
{
    struct qos_model m;

    CHECK(qos_parse(&m, k_agg, strlen(k_agg), "t.json") == 0);
    CHECK(m.mode == QOS_MODE_AGGREGATE);
    CHECK_STR(m.uplink, "auto");
    CHECK_STR(m.stage, "ifb0");
    CHECK(m.upload_kbit == 20000);
    CHECK(m.download_kbit == 100000);

    /* Ports in an aggregate document: the shape would silently do nothing the
     * author expected, so it is refused rather than ignored. */
    {
        const char *lan = "{\"schema\":\"v5.qos.v1\",\"mode\":\"aggregate\","
                          "\"upload_kbit\":1000,\"wan_devices\":[\"wwan0\"],"
                          "\"lan_devices\":[\"eth0\"]}";

        CHECK(qos_parse(&m, lan, strlen(lan), "t.json") != 0);
        CHECK(strstr(m.err, "lan_devices") != NULL);
    }
    {   /* a stage that is also a shaped device would queue its own output */
        const char *dup = "{\"schema\":\"v5.qos.v1\",\"mode\":\"aggregate\","
                          "\"stage\":\"wwan0\",\"upload_kbit\":1000,"
                          "\"wan_devices\":[\"wwan0\"]}";

        CHECK(qos_parse(&m, dup, strlen(dup), "t.json") != 0);
        CHECK(strstr(m.err, "stage") != NULL);
    }
    {   /* an uplink the document does not list cannot be planned for */
        const char *up = "{\"schema\":\"v5.qos.v1\",\"mode\":\"aggregate\","
                         "\"uplink\":\"eth1\",\"upload_kbit\":1000,"
                         "\"wan_devices\":[\"wwan0\"]}";

        CHECK(qos_parse(&m, up, strlen(up), "t.json") != 0);
        CHECK(strstr(m.err, "uplink") != NULL);
    }
    {   /* the aggregate keys in the per-device shape are a mistake, not a hint */
        const char *pd = "{\"schema\":\"v5.qos.v1\",\"uplink\":\"auto\","
                         "\"upload_kbit\":1000,\"wan_devices\":[\"wwan0\"]}";

        CHECK(qos_parse(&m, pd, strlen(pd), "t.json") != 0);
        CHECK(strstr(m.err, "aggregate-mode") != NULL);
    }
    {   /* switched off with no limit is a document, not an error: it is the
         * shape the image ships, and it must parse on a box nobody has asked to
         * shape anything. */
        const char *off = "{\"schema\":\"v5.qos.v1\",\"mode\":\"aggregate\","
                          "\"uplink\":\"auto\",\"stage\":\"ifb0\","
                          "\"wan_devices\":[\"wwan0\",\"eth1\"]}";

        CHECK(qos_parse(&m, off, strlen(off), "t.json") == 0);
        CHECK(m.mode == QOS_MODE_AGGREGATE);
        CHECK(m.enabled == 0);
    }
    {   /* enabled with no limit at all limits nothing: refused */
        const char *no = "{\"schema\":\"v5.qos.v1\",\"enabled\":true,"
                         "\"mode\":\"aggregate\",\"wan_devices\":[\"wwan0\"]}";

        CHECK(qos_parse(&m, no, strlen(no), "t.json") != 0);
    }
    {   /* a v1 document written before this change still parses */
        struct qos_model old;

        CHECK(qos_parse(&old, k_full, strlen(k_full), "t.json") == 0);
        CHECK(old.mode == QOS_MODE_PER_DEVICE);
        CHECK_STR(old.uplink, "");
        CHECK_STR(old.stage, "ifb0");
    }
}

static void test_plan_aggregate(void)
{
    struct qos_model m;
    struct qos_dev plan[QOS_MAX_DEVS + 2];
    size_t n;

    CHECK(qos_parse(&m, k_agg, strlen(k_agg), "t.json") == 0);
    /* The path is wwan0: the rate and the mirror land there, eth1 must carry
     * neither, and the stage carries the download half. */
    n = qos_plan_agg(&m, "wwan0", plan, QOS_MAX_DEVS + 2);
    CHECK(n == 3);
    CHECK_STR(plan[0].name, "wwan0");
    CHECK(plan[0].rate_kbit == 20000);
    CHECK(plan[0].mirror == 1);
    CHECK_STR(plan[1].name, "eth1");
    CHECK(plan[1].rate_kbit == 0);
    CHECK(plan[1].mirror == 0);
    CHECK_STR(plan[2].name, "ifb0");
    CHECK(plan[2].role == QOS_ROLE_STAGE);
    CHECK(plan[2].rate_kbit == 100000);

    /* The path moved: the limit follows it, and the old device is left with
     * nothing to do - which is how a stale shaper gets removed. */
    n = qos_plan_agg(&m, "eth1", plan, QOS_MAX_DEVS + 2);
    CHECK(n == 3);
    CHECK(plan[0].rate_kbit == 0);
    CHECK(plan[0].mirror == 0);
    CHECK(plan[1].rate_kbit == 20000);
    CHECK(plan[1].mirror == 1);

    /* With no path resolved, nothing is shaped and nothing is a fault. */
    n = qos_plan_agg(&m, "", plan, QOS_MAX_DEVS + 2);
    CHECK(n == 3);
    CHECK(plan[0].rate_kbit == 0 && plan[0].mirror == 0);
    CHECK(plan[1].rate_kbit == 0 && plan[1].mirror == 0);
    CHECK(plan[2].rate_kbit == 0);

    /* Switched off: the same, even with a path. */
    m.enabled = 0;
    n = qos_plan_agg(&m, "wwan0", plan, QOS_MAX_DEVS + 2);
    CHECK(n == 3);
    CHECK(plan[0].rate_kbit == 0 && plan[0].mirror == 0);
    CHECK(plan[2].rate_kbit == 0);
}

/* Verbatim shape of /proc/net/route on the box: both WAN devices hold a default
 * route and the arbiter gives the bearer the lower metric (ADR-0020). */
static const char *k_routes =
    "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
    "eth1\t00000000\t0A6F40FE\t0003\t0\t0\t100\t00000000\t0\t0\t0\n"
    "wwan0\t00000000\t0100A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n"
    "eth0\t0000A8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n";

static void test_default_dev(void)
{
    char dev[IF_NAMESIZE];

    CHECK(qos_default_dev(k_routes, dev, sizeof(dev)) == 1);
    CHECK_STR(dev, "wwan0"); /* metric 0 beats eth1's 100 */
    /* A default route with the link down is not a path the box uses. */
    CHECK(qos_default_dev("Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n"
                          "wwan0\t00000000\t0100A8C0\t0002\t0\t0\t0\t00000000\t0\t0\t0\n",
                          dev, sizeof(dev)) == 0);
    CHECK_STR(dev, "");
    /* No default route at all: "no uplink", which is not an error. */
    CHECK(qos_default_dev("Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n"
                          "eth0\t0000A8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n",
                          dev, sizeof(dev)) == 0);
    /* Text that is not a route table is unreadable, never "no uplink". */
    CHECK(qos_default_dev("", dev, sizeof(dev)) == -1);
    CHECK(qos_default_dev(NULL, dev, sizeof(dev)) == -1);
}

static void test_render_mirror(void)
{
    char out[QOS_RENDER_MAX];

    CHECK(qos_render_mirror("eth1", "ifb0", 1, out, sizeof(out)) == 3);
    CHECK(strstr(out, "qdisc replace dev eth1 handle ffff: ingress") != NULL);
    /* Delete then add: `filter replace` answers EEXIST on this tc, measured. */
    CHECK(strstr(out, "filter del dev eth1 parent ffff:") != NULL);
    CHECK(strstr(out, "filter add dev eth1 parent ffff: protocol all prio 1 matchall") != NULL);
    CHECK(strstr(out, "replace dev eth1 parent ffff: protocol") == NULL);
    CHECK(strstr(out, "mirred egress redirect dev ifb0") != NULL);
    CHECK(qos_render_mirror("eth1", "ifb0", 0, out, sizeof(out)) == 1);
    CHECK_STR(out, "qdisc del dev eth1 ingress\n");
    CHECK(qos_render_mirror("eth1", "ifb0", 1, out, 8) == -1);
}

/* Verbatim from 'tc -o qdisc show dev eth1' / 'tc -o filter show dev eth1
 * parent ffff:' on the box, 2026-11-20 (records separated by \r). */
static const char *k_qdisc_ingress =
    "qdisc ingress ffff: parent ffff:fff1 ---------------- \r";
static const char *k_filter_mirror =
    "filter protocol all pref 1 matchall chain 0 \r"
    "filter protocol all pref 1 matchall chain 0 handle 0x1 \r"
    "\tnot_in_hw\r"
    "\taction order 1: mirred (Egress Redirect to device ifb0) stolen\r"
    " \tindex 1 ref 1 bind 1\r";

static void test_judge_mirror(void)
{
    struct qos_verdict v;

    v = qos_judge_mirror(k_qdisc_ingress, k_filter_mirror, "ifb0", 1, 1);
    CHECK(v.state == QOS_SHAPED);
    CHECK_STR(v.code, "mirrored");
    /* A redirect into a different stage is not this document's redirect. */
    v = qos_judge_mirror(k_qdisc_ingress, k_filter_mirror, "ifb1", 1, 1);
    CHECK(v.state == QOS_DRIFT);
    CHECK_STR(v.code, "no-redirect");
    /* An ifb that is down shapes nothing: ifb_open is what starts the tasklet
     * that puts the frame back on its way. */
    v = qos_judge_mirror(k_qdisc_ingress, k_filter_mirror, "ifb0", 0, 1);
    CHECK(v.state == QOS_NO_DEVICE);
    CHECK_STR(v.code, "stage-down");
    /* The hook with no filter: the frames pass unshaped. */
    v = qos_judge_mirror(k_qdisc_ingress, "", "ifb0", 1, 1);
    CHECK(v.state == QOS_DRIFT);
    CHECK_STR(v.code, "no-filter");
    /* Want 0: the ingress qdisc must be gone, and a leftover is drift. */
    v = qos_judge_mirror("qdisc htb 1: root refcnt 2\r", "", "ifb0", 1, 0);
    CHECK(v.state == QOS_ABSENT);
    v = qos_judge_mirror(k_qdisc_ingress, k_filter_mirror, "ifb0", 1, 0);
    CHECK(v.state == QOS_DRIFT);
    CHECK_STR(v.code, "mirror-leftover");
    /* tc said nothing about the device: no verdict, so nothing is published. */
    v = qos_judge_mirror("", "", "ifb0", 1, 1);
    CHECK(v.state == QOS_UNJUDGED);
    CHECK(qos_ok(qos_judge_mirror(k_qdisc_ingress, k_filter_mirror, "ifb0", 1, 1)) == 1);
    CHECK(qos_ok(qos_judge_mirror("", "", "ifb0", 1, 1)) == 0);
    CHECK_STR(qos_state_word(QOS_NO_UPLINK), "no-uplink");
}

/* A mirrored uplink is two judgements, and the class rate belongs to one of
 * them: composing without it made the GUI's "have kbit" read "-" for a shaped
 * device (measured on dev.11, 2026-11-20). */
static void test_mirror_merge(void)
{
    struct qos_verdict egress = qos_judge(k_qdisc_shaped, k_class_500m, 500000, 1);
    struct qos_verdict mirror = qos_judge_mirror(k_qdisc_ingress, k_filter_mirror, "ifb0", 1, 1);
    struct qos_verdict v = qos_mirror_verdict(egress, mirror);

    CHECK(qos_ok(egress) && qos_ok(mirror));
    CHECK_STR(v.code, "mirrored");
    CHECK(v.have_kbit == 500000); /* the class rate survives the composition */
    /* A failed egress is not masked by a good ingress half. */
    v = qos_mirror_verdict(qos_judge(k_qdisc_shaped, "", 500000, 1), mirror);
    CHECK(v.state == QOS_DRIFT);
    CHECK_STR(v.code, "no-rate");
    /* A failed ingress half still names itself. */
    v = qos_mirror_verdict(egress, qos_judge_mirror(k_qdisc_ingress, "", "ifb0", 1, 1));
    CHECK_STR(v.code, "no-filter");
}

int main(void)
{
    test_parse();
    test_refuse();
    test_render();
    test_judge();
    test_budget();
    test_parse_aggregate();
    test_plan_aggregate();
    test_default_dev();
    test_render_mirror();
    test_judge_mirror();
    test_mirror_merge();
    if (failures != 0) {
        printf("test_v5qos: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("test_v5qos: %d checks, 0 failures\n", checks);
    return 0;
}
