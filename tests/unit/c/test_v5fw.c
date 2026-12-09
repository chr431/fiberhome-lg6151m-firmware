/* Host test for fw_core: every answer v5nft can give, with no firewall.
 *
 * The bodies below are copies of what `v5nft status` actually prints on the
 * device (schema v5.nft.status.v1), trimmed. That matters: the first version of
 * this file invented a top-level `converged` field, so the core read None and
 * the row went down on the drill's first boot - the fix is the fixture, and the
 * fixture is copied from the box, not from memory.
 */
#include "fw_core.h"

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

/* `v5nft status --config ... --nft ...` on a converged box, verbatim (the
 * nft path shortened). Note applied:false - the status verb never applies. */
static const char *STATUS_OK =
    "{\"schema\":\"v5.nft.status.v1\",\"version\":\"0.1.0\","
    "\"nft\":\"/usr/sbin/nft\",\"nft_present\":true,"
    "\"nft_version\":\"nftables v1.1.7 (Commodore Bullmoose #8)\","
    "\"table\":\"v5\",\"family\":\"inet\",\"table_present\":true,"
    "\"applied\":false,\"diff\":{\"converged\":true,\"rules_added\":0,"
    "\"rules_missing\":0,\"chains_missing\":0,\"chains_extra\":0,"
    "\"policy_changed\":0},\"blocker\":\"\"}";

/* One rule added by hand (`nft add rule inet v5 input tcp dport 9999
 * accept`): converges false, and the diff names it. */
static const char *STATUS_DRIFT =
    "{\"nft_present\":true,\"table_present\":true,\"applied\":false,"
    "\"diff\":{\"converged\":false,\"rules_added\":1,\"rules_missing\":0,"
    "\"chains_missing\":0,\"chains_extra\":0,\"policy_changed\":0},"
    "\"blocker\":\"\"}";

/* The table is gone: table_present false, and the diff still renders. */
static const char *STATUS_MISSING =
    "{\"nft_present\":true,\"table_present\":false,\"applied\":false,"
    "\"diff\":{\"converged\":false,\"rules_added\":0,\"rules_missing\":0,"
    "\"chains_missing\":1,\"chains_extra\":0,\"policy_changed\":0},"
    "\"blocker\":\"\"}";

/* No nft binary: the model cannot be applied at all. */
static const char *STATUS_NO_NFT =
    "{\"nft_present\":false,\"nft_version\":\"nft: not found\","
    "\"table_present\":false,\"applied\":false,"
    "\"diff\":{\"converged\":false,\"rules_added\":0,\"rules_missing\":0,"
    "\"chains_missing\":1,\"chains_extra\":0,\"policy_changed\":0},"
    "\"blocker\":\"nft-binary-missing\"}";

/* apply ran and its verification failed: the error string is the verdict. */
static const char *STATUS_ERROR =
    "{\"nft_present\":true,\"table_present\":true,\"applied\":true,"
    "\"diff\":{\"converged\":false,\"rules_added\":0,\"rules_missing\":0,"
    "\"chains_missing\":0,\"chains_extra\":0,\"policy_changed\":0},"
    "\"error\":\"nft: syntax error, unexpected newline\",\"blocker\":\"\"}";

static void test_status_answers(void)
{
    struct fw_verdict v;

    v = fw_judge(STATUS_OK);
    CHECK(v.state == FW_OK, "ok body judged %s", v.code);
    CHECK(strcmp(v.code, "ok") == 0, "code %s", v.code);
    CHECK(fw_ok(v) == 1, "ok body should hold the control");
    CHECK(fw_repairable(v) == 0, "ok body needs no repair");

    /* applied:true + converged:false must NOT read ok: `applied` says what the
     * process did, `diff.converged` says what the box is. */
    v = fw_judge(STATUS_DRIFT);
    CHECK(v.state == FW_DRIFT, "drift body judged %s", v.code);
    CHECK(strcmp(v.code, "drift") == 0, "code %s", v.code);
    CHECK(fw_ok(v) == 0, "drift must not read ok");
    CHECK(fw_repairable(v) == 1, "drift is repairable");

    v = fw_judge(STATUS_MISSING);
    CHECK(v.state == FW_MISSING, "missing table judged %s", v.code);
    CHECK(fw_ok(v) == 0, "a missing table is not ok");
    CHECK(fw_repairable(v) == 1, "a missing table can be re-applied");

    v = fw_judge(STATUS_NO_NFT);
    CHECK(v.state == FW_NO_NFT, "absent nft judged %s", v.code);
    CHECK(fw_repairable(v) == 0, "no nft binary is not a drift to re-apply");

    v = fw_judge(STATUS_ERROR);
    CHECK(v.state == FW_ERROR, "an error body judged %s", v.code);
    CHECK(fw_ok(v) == 0, "an unverified apply is not ok");
    CHECK(fw_repairable(v) == 0, "an error is for a human, not another apply");

    /* status without --config: the table is there but nothing compared it */
    v = fw_judge("{\"nft_present\":true,\"table_present\":true,\"applied\":false}");
    CHECK(v.state == FW_NO_FIELD, "no diff judged %s", v.code);
    CHECK(fw_ok(v) == 0, "an uncompared set must not read ok");
    CHECK(fw_repairable(v) == 0, "no-field is a caller defect, not drift");
}

static void test_broken_answers_are_not_verdicts(void)
{
    struct fw_verdict v;

    /* A control that cannot answer must read unknown (no publish), never 0:
     * a fake zero would look like a firewall that drifted when the truth is
     * that nobody asked. */
    v = fw_judge(NULL);
    CHECK(v.state == FW_UNJUDGED, "NULL judged %s", v.code);
    CHECK(fw_ok(v) == 0, "an unjudged answer is not ok");
    CHECK(fw_repairable(v) == 0, "an unjudged answer cannot be repaired");

    v = fw_judge("");
    CHECK(v.state == FW_UNJUDGED, "empty judged %s", v.code);
    CHECK(strcmp(v.code, "unjudged") == 0, "code %s", v.code);

    v = fw_judge("v5nft: cannot open /etc/v5/net/nft.json\n");
    CHECK(v.state == FW_UNJUDGED, "error text judged %s", v.code);

    v = fw_judge("[1,2,3]");
    CHECK(v.state == FW_UNJUDGED, "an array is not a status body (%s)", v.code);

    v = fw_judge("{\"nft_present\":true,");
    CHECK(v.state == FW_UNJUDGED, "truncated body judged %s", v.code);
}

static void test_reapply_budget(void)
{
    struct fw_verdict drift = {FW_DRIFT, "drift"};
    struct fw_verdict ok = {FW_OK, "ok"};

    /* first drift: nothing has been applied yet */
    CHECK(fw_may_reapply(drift, 1000000, 0, 120000, 0, 3) == 1, "first drift");
    /* 30 s later: inside the gap */
    CHECK(fw_may_reapply(drift, 1030000, 1000000, 120000, 1, 3) == 0, "inside gap");
    /* 3 min later: allowed again */
    CHECK(fw_may_reapply(drift, 1180000, 1000000, 120000, 1, 3) == 1, "after gap");
    /* the hourly ceiling is spent */
    CHECK(fw_may_reapply(drift, 2000000, 1000000, 120000, 3, 3) == 0, "ceiling");
    /* no ceiling */
    CHECK(fw_may_reapply(drift, 2000000, 1000000, 120000, 99, 0) == 1, "no ceiling");
    /* a healthy set is never re-applied, budget or not */
    CHECK(fw_may_reapply(ok, 2000000, 0, 0, 0, 0) == 0, "ok needs no apply");
}

int main(void)
{
    test_status_answers();
    test_broken_answers_are_not_verdicts();
    test_reapply_budget();
    printf("test_v5fw: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
