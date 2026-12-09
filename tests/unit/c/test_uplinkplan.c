/* Host test for uplinkplan: what V5 accepts from an uplink plugin.
 *
 * These are the rules of ADR-0019 as code: a plan is an address, a gateway and
 * a metric, it may not name another interface, it may not overlap the LAN or
 * the bearer, and everything else is refused with a reason. No fork, no socket,
 * no kernel: the same functions run on the box.
 */
#include "uplinkplan.h"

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

static int parse(const char *text, struct uplink_plan *p, char *err, size_t errsz)
{
    return uplink_plan_parse(p, text, strlen(text), &ENV, err, errsz);
}

int main(void)
{
    struct uplink_plan p;
    char err[UPLINK_ERRLEN];
    char out[UPLINK_OUTPUT_MAX];
    const char *good =
        "{\"schema\":\"v5.uplink.plan.v1\",\"address\":\"203.0.113.10\",\"prefix\":24,"
        "\"gateway\":\"203.0.113.1\",\"metric\":100,\"note\":\"logged in\"}";

    printf("uplinkplan selftest\n");

    /* A complete plan becomes the fragment v5netd merges. */
    err[0] = '\0';
    CHECK(parse(good, &p, err, sizeof(err)) == 0, "valid plan refused: %s", err);
    CHECK(strcmp(p.device, "eth1") == 0, "device defaulted to %s", p.device);
    CHECK(p.prefix == 24 && p.metric == 100, "prefix %d metric %d", p.prefix, p.metric);
    CHECK(strcmp(p.note, "logged in") == 0, "note %s", p.note);
    err[0] = '\0';
    CHECK(uplink_plan_render(&p, &ENV, "acme", "2026-01-01T00:00:00Z", out, sizeof(out),
                             err, sizeof(err)) == 0, "render failed: %s", err);
    CHECK(strstr(out, "\"schema\":\"v5.net.uplink.v1\"") != NULL, "no netd schema: %s", out);
    CHECK(strstr(out, "\"interface\":\"eth1\"") != NULL, "no address interface: %s", out);
    CHECK(strstr(out, "\"address\":\"203.0.113.10\"") != NULL, "no address: %s", out);
    CHECK(strstr(out, "\"gateway\":\"203.0.113.1\"") != NULL, "no gateway: %s", out);
    CHECK(strstr(out, "\"metric\":100") != NULL, "no metric: %s", out);
    CHECK(strstr(out, "\"table\":254") != NULL, "the default route must live in main: %s", out);

    /* A plan may leave the address alone: the link already holds one. */
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"gateway\":\"198.51.100.1\",\"metric\":5}",
                &p, err, sizeof(err)) == 0, "address-less plan refused: %s", err);
    CHECK(p.prefix == 0 && p.address[0] == '\0', "address-less plan invented an address");
    CHECK(uplink_plan_render(&p, &ENV, "acme", "t", out, sizeof(out), err, sizeof(err)) == 0,
          "render failed: %s", err);
    CHECK(strstr(out, "\"addresses\":[]") != NULL, "address-less plan rendered an address: %s", out);

    /* A session plan: authenticated at layer two, nothing to install. */
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"ttl_s\":180}", &p, err, sizeof(err)) == 0,
          "a session plan was refused: %s", err);
    CHECK(p.ttl_s == 180 && p.gateway[0] == '\0' && p.metric == 0,
          "session plan fields: ttl %d gateway \"%s\" metric %d", p.ttl_s, p.gateway, p.metric);
    err[0] = '\0';
    CHECK(uplink_plan_render(&p, &ENV, "acme", "t", out, sizeof(out), err, sizeof(err)) != 0,
          "a session plan rendered a route table entry");
    CHECK(strstr(err, "session") != NULL, "the session refusal is not named: %s", err);
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"ttl_s\":180,\"metric\":100}", &p, err,
                sizeof(err)) != 0, "a session plan carrying a metric was accepted");
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\"}", &p, err, sizeof(err)) != 0,
          "a plan that asserts nothing was accepted");
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"ttl_s\":0}", &p, err, sizeof(err)) != 0,
          "ttl_s 0 was accepted");
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"gateway\":\"203.0.113.1\",\"metric\":100,"
                "\"ttl_s\":180}", &p, err, sizeof(err)) != 0,
          "a plan that both installs and asserts was accepted");

    /* A hook that cannot speak still owns its interface: the withdrawal names
     * eth1 and declares nothing, which is how the address it installed last
     * round gets reaped. */
    err[0] = '\0';
    CHECK(uplink_plan_render_withdraw(&ENV, "acme", "2026-01-01T00:00:00Z", out, sizeof(out),
                                      err, sizeof(err)) == 0, "withdraw render failed: %s", err);
    CHECK(strstr(out, "\"interfaces\":[\"eth1\"]") != NULL, "no interface in the withdrawal: %s", out);
    CHECK(strstr(out, "\"addresses\":[]") != NULL, "a withdrawal must declare no address: %s", out);
    CHECK(strstr(out, "\"routes\":[]") != NULL, "a withdrawal must declare no route: %s", out);
    CHECK(strstr(out, "withdrawn") != NULL, "the withdrawal does not say what it is: %s", out);

    /* Everything outside the contract is refused, with a reason. */
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v2\",\"gateway\":\"203.0.113.1\",\"metric\":100}",
                &p, err, sizeof(err)) != 0, "a foreign schema was accepted");
    CHECK(strstr(err, "schema") != NULL, "schema refusal does not name the schema: %s", err);

    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"gateway\":\"203.0.113.1\",\"metric\":100,"
                "\"rules\":[]}", &p, err, sizeof(err)) != 0, "an unknown field was accepted");
    CHECK(strstr(err, "rules") != NULL, "unknown-field refusal does not name the field: %s", err);

    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"device\":\"eth0\",\"gateway\":\"203.0.113.1\","
                "\"metric\":100}", &p, err, sizeof(err)) != 0, "a foreign device was accepted");
    CHECK(strstr(err, "eth1") != NULL, "device refusal does not name the owned device: %s", err);

    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"metric\":100}", &p, err, sizeof(err)) != 0,
          "a plan with no gateway was accepted");
    CHECK(strstr(err, "gateway") != NULL, "gateway refusal is not named: %s", err);

    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"address\":\"203.0.113.10\",\"prefix\":24,"
                "\"gateway\":\"203.0.114.1\",\"metric\":100}", &p, err, sizeof(err)) != 0,
          "an off-link gateway was accepted");
    CHECK(strstr(err, "inside") != NULL, "off-link refusal is not named: %s", err);

    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"address\":\"192.168.9.50\",\"prefix\":24,"
                "\"gateway\":\"192.168.9.1\",\"metric\":100}", &p, err, sizeof(err)) != 0,
          "an address inside the LAN was accepted");
    CHECK(strstr(err, "LAN") != NULL, "LAN overlap refusal is not named: %s", err);

    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"address\":\"10.35.131.90\",\"prefix\":28,"
                "\"gateway\":\"10.35.131.89\",\"metric\":100}", &p, err, sizeof(err)) != 0,
          "an address inside the bearer's subnet was accepted");
    CHECK(strstr(err, "bearer") != NULL, "bearer overlap refusal is not named: %s", err);

    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"address\":\"127.0.0.1\",\"prefix\":8,"
                "\"gateway\":\"127.0.0.1\",\"metric\":100}", &p, err, sizeof(err)) != 0,
          "a loopback address was accepted");

    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"address\":\"203.0.113.10\",\"prefix\":24,"
                "\"gateway\":\"203.0.113.1\",\"metric\":0}", &p, err, sizeof(err)) != 0,
          "metric 0 was accepted");
    CHECK(strstr(err, "metric") != NULL, "metric refusal is not named: %s", err);
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"gateway\":\"203.0.113.1\",\"metric\":1001}",
                &p, err, sizeof(err)) != 0, "metric 1001 was accepted");
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"prefix\":24,\"gateway\":\"203.0.113.1\","
                "\"metric\":100}", &p, err, sizeof(err)) != 0, "a prefix without an address was accepted");
    err[0] = '\0';
    CHECK(parse("{\"schema\":\"v5.uplink.plan.v1\",\"address\":\"203.0.113.10\",\"prefix\":33,"
                "\"gateway\":\"203.0.113.1\",\"metric\":100}", &p, err, sizeof(err)) != 0,
          "prefix 33 was accepted");

    /* A plugin that prints prose, or too much, is not a plan. */
    err[0] = '\0';
    CHECK(parse("login ok\n", &p, err, sizeof(err)) != 0, "prose was accepted as a plan");
    CHECK(err[0] != '\0', "a refusal left the reason empty");
    err[0] = '\0';
    CHECK(uplink_plan_parse(&p, "", 0, &ENV, err, sizeof(err)) != 0, "an empty plan was accepted");
    {
        static char big[UPLINK_OUTPUT_MAX + 64];
        memset(big, ' ', sizeof(big));
        memcpy(big, "{\"schema\":\"v5.uplink.plan.v1\"}", 30);
        err[0] = '\0';
        CHECK(uplink_plan_parse(&p, big, sizeof(big), &ENV, err, sizeof(err)) != 0,
              "an oversized plan was accepted");
        CHECK(strstr(err, "cap") != NULL, "the size refusal is not named: %s", err);
    }

    /* The guards are only as good as their parse: an unreadable CIDR must
     * refuse the plan, never silently pass it. */
    {
        struct uplink_env broken = ENV;
        broken.lan_cidr = "not-a-cidr";
        err[0] = '\0';
        CHECK(uplink_plan_parse(&p, good, strlen(good), &broken, err, sizeof(err)) != 0,
              "a plan passed while the LAN guard was unreadable");
    }

    /* The supervisor's cadence. A session plan renews at half its lifetime, so
     * a session that would expire between two rounds is renewed before it
     * does; a network plan uses the operator's interval; a nonsense interval
     * falls back to the default instead of spinning. */
    CHECK(uplink_next_wake(300, 0) == 300, "a network plan did not use the interval");
    CHECK(uplink_next_wake(300, 600) == 300, "half a 600 s session is 300 s");
    CHECK(uplink_next_wake(900, 600) == 300, "a session ttl must win over the interval");
    CHECK(uplink_next_wake(600, 20) == UPLINK_WAKE_MIN, "a 20 s session must clamp to the floor");
    CHECK(uplink_next_wake(600, 7200) == UPLINK_WAKE_MAX, "a long session must clamp to the ceiling");
    CHECK(uplink_next_wake(1, 0) == UPLINK_WAKE_DEF, "a one-second interval must fall back");
    CHECK(uplink_next_wake(99999, 0) == UPLINK_WAKE_DEF, "an absurd interval must fall back");

    printf("test_uplinkplan: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
