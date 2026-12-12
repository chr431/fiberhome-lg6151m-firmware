/* v5fw core - what `v5nft status` means, answered without a device.
 *
 * The schema is v5.nft.status.v1 (src/v5nft/v5nft.c, status_json): nft_present
 * and table_present are top level, the verdict is nested at diff.converged, and
 * `error` appears only when something failed. `applied` is 0 on the status verb
 * by construction - it records that THIS run applied the set, so it is not a
 * fact about the box and is deliberately not judged here.
 */
#include "fw_core.h"

#include <stddef.h>

#include "lg_json.h"

struct fw_verdict fw_judge(const char *status_json)
{
    struct fw_verdict v = {FW_UNJUDGED, "unjudged"};
    struct lg_json *doc;
    const struct lg_json *converged;
    const char *error;
    char err[128] = "";

    if (status_json == NULL) {
        return v;
    }
    doc = lg_json_parse(status_json, err, sizeof(err));
    if (doc == NULL || doc->type != LG_JSON_OBJ) {
        lg_json_free(doc);
        return v;
    }

    error = lg_json_get_str(doc, "error", "");
    /* Order matters: an absent nft binary is a different failure from an
     * absent table, and neither is drift. The log says which. */
    if (!lg_json_get_bool(doc, "nft_present", 0)) {
        v.state = FW_NO_NFT;
        v.code = "no-nft";
    } else if (error != NULL && error[0] != '\0') {
        v.state = FW_ERROR;
        v.code = "error";
    } else if (!lg_json_get_bool(doc, "table_present", 0)) {
        v.state = FW_MISSING;
        v.code = "missing";
    } else {
        converged = lg_json_obj_get_path(doc, "diff.converged");
        if (converged == NULL || converged->type != LG_JSON_BOOL) {
            /* status without --config: nothing compares the set to the model. */
            v.state = FW_NO_FIELD;
            v.code = "no-field";
        } else if (converged->boolean) {
            v.state = FW_OK;
            v.code = "ok";
        } else {
            v.state = FW_DRIFT;
            v.code = "drift";
        }
    }
    lg_json_free(doc);
    return v;
}

int fw_ok(struct fw_verdict v)
{
    return v.state == FW_OK;
}

int fw_repairable(struct fw_verdict v)
{
    return v.state == FW_DRIFT || v.state == FW_MISSING;
}

int fw_may_reapply(struct fw_verdict v, long long now_ms, long long last_ms,
                   long long gap_ms, int applied_in_hour, int max_per_hour)
{
    if (!fw_repairable(v)) {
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
