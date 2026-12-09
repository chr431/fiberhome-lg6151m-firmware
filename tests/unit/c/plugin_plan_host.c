/* A plugin host for the runner's end-to-end suite: the package's one setting,
 * `mode`, chooses a plan, a failure, prose or a slow run. It speaks the real
 * protocol through the real sandbox; only the Lua program is replaced by this
 * deterministic C fixture. */
#define _GNU_SOURCE
#include "pluginproto.h"
#include "pluginseccomp.h"
#include "netjson.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

int main(void)
{
    static char record[PLUGIN_RECORD_MAX + 1];
    static const char net[] = "{\"op\":\"plan\",\"plan\":{\"schema\":\"v5.uplink.plan.v1\","
        "\"address\":\"203.0.113.10\",\"prefix\":24,\"gateway\":\"203.0.113.1\","
        "\"metric\":100,\"note\":\"logged in\"}}";
    static const char session[] = "{\"op\":\"plan\",\"plan\":{\"schema\":\"v5.uplink.plan.v1\",\"ttl_s\":180}}";
    static const char fail[] = "{\"op\":\"fail\",\"text\":\"no server answered\"}";
    static const char prose[] = "{\"op\":\"plan\",\"plan\":{\"note\":\"login ok\"}}";
    char jerr[128], mode[32] = "";
    struct jdoc *doc;
    struct jval *root, *cfg, *v;
    ssize_t n = plugin_recv(PLUGIN_CHAN_FD, record, 5000);
    const char *answer = fail;

    if (n <= 0 || plugin_start_check(record, (size_t)n, jerr, sizeof(jerr)) != 0) {
        return 110;
    }
    doc = jparse(record, (size_t)n, jerr, sizeof(jerr));
    if (doc == NULL) {
        return 111;
    }
    root = jroot(doc);
    cfg = jobj_get(root, "config");
    v = jobj_get(cfg, "mode");
    if (jis_str(v)) {
        const char *s = "";
        (void)jstr(v, &s);
        snprintf(mode, sizeof(mode), "%s", s);
    }
    jdoc_free(doc);
    if (plugin_seccomp_host(PLUGIN_CHAN_FD) != 0) {
        return 112;
    }
    if (strcmp(mode, "net") == 0) {
        answer = net;
    } else if (strcmp(mode, "session") == 0) {
        answer = session;
    } else if (strcmp(mode, "prose") == 0) {
        answer = prose;
    } else if (strcmp(mode, "slow") == 0) {
        struct timespec ts = {5, 0};
        (void)nanosleep(&ts, 0);
        answer = session;
    }
    (void)plugin_send(PLUGIN_CHAN_FD, answer, strlen(answer));
    return 0;
}
