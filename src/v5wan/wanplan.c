/* wanplan - failover state machine and policy-routing plan. MIT. */
#define _GNU_SOURCE
#include "wanplan.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netjson.h"

static int wan_fail(struct wan_model *m, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m->err, sizeof(m->err), fmt, ap);
    va_end(ap);
    return -1;
}

void wan_init(struct wan_model *m)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->schema, sizeof(m->schema), "%s", "v5.wan.v1");
    m->priority_base = 1100;
    m->stickiness_ms = 30000;
    snprintf(m->plan_path, sizeof(m->plan_path), "%s", "/data/v5/run/wan-plan.json");
}

static int parse_num(const struct jval *o, const char *key, long long def, long long *out)
{
    struct jval *v = jobj_get(o, key);
    long long n = 0;
    const char *s = NULL;
    if (v == NULL) {
        *out = def;
        return 0;
    }
    if (jint(v, &n) == 0) {
        *out = n;
        return 0;
    }
    if (jstr(v, &s) == 0) {
        char *end = NULL;
        n = strtoll(s, &end, 0);
        if (end != NULL && *end == '\0') {
            *out = n;
            return 0;
        }
    }
    return -1;
}

static int valid_ipv4(const char *s)
{
    struct in_addr a;
    return s != NULL && inet_pton(AF_INET, s, &a) == 1;
}

int wan_parse(struct wan_model *m, const char *text, size_t len, const char *origin)
{
    struct jdoc *doc;
    struct jval *root, *arr;
    char jerr[256];
    const char *schema;

    wan_init(m);
    doc = jparse(text, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return wan_fail(m, "%s: json: %s", origin, jerr);
    }
    root = jroot(doc);
    if (!jis_obj(root)) {
        jdoc_free(doc);
        return wan_fail(m, "%s: top level must be an object", origin);
    }
    schema = jobj_str(root, "schema", NULL);
    if (schema != NULL) {
        snprintf(m->schema, sizeof(m->schema), "%s", schema);
        if (strncmp(m->schema, "v5.wan.", 7) != 0) {
            jdoc_free(doc);
            return wan_fail(m, "%s: unexpected schema %s", origin, m->schema);
        }
    }
    {
        long long v = 0;
        if (parse_num(root, "priority_base", 1100, &v) != 0 || v < 1 || v > 32765) {
            jdoc_free(doc);
            return wan_fail(m, "%s: invalid priority_base", origin);
        }
        m->priority_base = (int)v;
        if (parse_num(root, "stickiness_ms", 30000, &v) != 0 || v < 0 || v > 3600000) {
            jdoc_free(doc);
            return wan_fail(m, "%s: invalid stickiness_ms", origin);
        }
        m->stickiness_ms = (int)v;
        snprintf(m->plan_path, sizeof(m->plan_path), "%s",
                 jobj_str(root, "plan_path", "/data/v5/run/wan-plan.json"));
    }
    arr = jobj_arr(root, "profiles");
    for (size_t i = 0; i < jarr_len(arr); i++) {
        const struct jval *o = jarr_at(arr, i);
        struct wan_profile *p;
        const char *name, *dev, *gw;
        long long v = 0;
        char ctx[64];

        snprintf(ctx, sizeof(ctx), "%s: profiles[%zu]", origin, i);
        if (!jis_obj(o)) {
            jdoc_free(doc);
            return wan_fail(m, "%s: expected object", ctx);
        }
        if (m->nprofiles >= WAN_MAX_PROFILES) {
            jdoc_free(doc);
            return wan_fail(m, "%s: too many profiles (max %d)", ctx, WAN_MAX_PROFILES);
        }
        p = &m->profiles[m->nprofiles];
        memset(p, 0, sizeof(*p));
        name = jobj_str(o, "name", NULL);
        dev = jobj_str(o, "device", NULL);
        if (name == NULL || strlen(name) >= sizeof(p->name)) {
            jdoc_free(doc);
            return wan_fail(m, "%s: invalid name", ctx);
        }
        if (dev == NULL || strlen(dev) >= IF_NAMESIZE) {
            jdoc_free(doc);
            return wan_fail(m, "%s: invalid device", ctx);
        }
        snprintf(p->name, sizeof(p->name), "%s", name);
        snprintf(p->device, sizeof(p->device), "%s", dev);
        gw = jobj_str(o, "gateway", NULL);
        if (gw != NULL) {
            if (!valid_ipv4(gw)) {
                jdoc_free(doc);
                return wan_fail(m, "%s: invalid gateway", ctx);
            }
            snprintf(p->gateway, sizeof(p->gateway), "%s", gw);
        }
        if (parse_num(o, "table", 100, &v) != 0 || v < 1 || v > 65535) {
            jdoc_free(doc);
            return wan_fail(m, "%s: invalid table", ctx);
        }
        p->table = (int)v;
        if (parse_num(o, "fwmark", 0, &v) != 0 || v < 0 || v > 2147483647LL) {
            jdoc_free(doc);
            return wan_fail(m, "%s: invalid fwmark", ctx);
        }
        p->fwmark = (int)v;
        if (parse_num(o, "metric", 10, &v) != 0 || v < 0 || v > 65535) {
            jdoc_free(doc);
            return wan_fail(m, "%s: invalid metric", ctx);
        }
        p->metric = (int)v;
        if (parse_num(o, "priority", 1, &v) != 0 || v < 1 || v > 255) {
            jdoc_free(doc);
            return wan_fail(m, "%s: invalid priority", ctx);
        }
        p->priority = (int)v;
        {
            const struct jval *po = jobj_obj(o, "probe");
            const struct jval *tarr;
            const char *type;
            if (po == NULL) {
                jdoc_free(doc);
                return wan_fail(m, "%s: missing probe block", ctx);
            }
            type = jobj_str(po, "type", "dns");
            if (strcmp(type, "dns") != 0 && strcmp(type, "tcp") != 0 && strcmp(type, "icmp") != 0) {
                jdoc_free(doc);
                return wan_fail(m, "%s: probe.type must be dns, tcp or icmp", ctx);
            }
            snprintf(p->probe.type, sizeof(p->probe.type), "%s", type);
            tarr = jobj_arr(po, "targets");
            for (size_t k = 0; k < jarr_len(tarr); k++) {
                const char *s = NULL;
                if (jstr(jarr_at(tarr, k), &s) != 0 || !valid_ipv4(s)) {
                    jdoc_free(doc);
                    return wan_fail(m, "%s: invalid probe target", ctx);
                }
                if (p->probe.ntargets >= WAN_MAX_TARGETS) {
                    jdoc_free(doc);
                    return wan_fail(m, "%s: too many probe targets", ctx);
                }
                snprintf(p->probe.targets[p->probe.ntargets], sizeof(p->probe.targets[0]), "%s", s);
                p->probe.ntargets++;
            }
            if (p->probe.ntargets == 0) {
                jdoc_free(doc);
                return wan_fail(m, "%s: probe needs at least one target", ctx);
            }
            if (parse_num(po, "port", 53, &v) != 0 || v < 1 || v > 65535) {
                jdoc_free(doc);
                return wan_fail(m, "%s: invalid probe port", ctx);
            }
            p->probe.port = (int)v;
            if (parse_num(po, "interval_ms", 5000, &v) != 0 || v < 200 || v > 600000) {
                jdoc_free(doc);
                return wan_fail(m, "%s: invalid interval_ms", ctx);
            }
            p->probe.interval_ms = (int)v;
            if (parse_num(po, "timeout_ms", 1000, &v) != 0 || v < 100 || v > 30000) {
                jdoc_free(doc);
                return wan_fail(m, "%s: invalid timeout_ms", ctx);
            }
            p->probe.timeout_ms = (int)v;
            if (parse_num(po, "fail_threshold", 3, &v) != 0 || v < 1 || v > 100) {
                jdoc_free(doc);
                return wan_fail(m, "%s: invalid fail_threshold", ctx);
            }
            p->probe.fail_threshold = (int)v;
            if (parse_num(po, "rise_threshold", 2, &v) != 0 || v < 1 || v > 100) {
                jdoc_free(doc);
                return wan_fail(m, "%s: invalid rise_threshold", ctx);
            }
            p->probe.rise_threshold = (int)v;
        }
        for (size_t k = 0; k < m->nprofiles; k++) {
            if (strcmp(m->profiles[k].name, p->name) == 0) {
                jdoc_free(doc);
                return wan_fail(m, "%s: duplicate profile %s", ctx, p->name);
            }
            if (m->profiles[k].table == p->table) {
                jdoc_free(doc);
                return wan_fail(m, "%s: table %d already used by %s", ctx, p->table,
                                m->profiles[k].name);
            }
        }
        m->nprofiles++;
    }
    if (m->nprofiles == 0) {
        jdoc_free(doc);
        return wan_fail(m, "%s: at least one profile is required", origin);
    }
    jdoc_free(doc);
    return 0;
}

int wan_parse_file(struct wan_model *m, const char *path)
{
    char jerr[320];
    struct jdoc *doc = jparse_file(path, jerr, sizeof(jerr));
    FILE *fp;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    int rc;

    if (doc == NULL) {
        wan_init(m);
        return wan_fail(m, "%s", jerr);
    }
    jdoc_free(doc);
    fp = fopen(path, "rb");
    if (fp == NULL) {
        wan_init(m);
        return wan_fail(m, "%s: cannot open", path);
    }
    for (;;) {
        size_t n;
        if (len + 4096 + 1 > cap) {
            size_t ncap = cap ? cap * 2 : 8192;
            char *nb = realloc(buf, ncap);
            if (nb == NULL) {
                free(buf);
                fclose(fp);
                wan_init(m);
                return wan_fail(m, "out of memory");
            }
            buf = nb;
            cap = ncap;
        }
        n = fread(buf + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0) {
            break;
        }
    }
    fclose(fp);
    if (buf == NULL) {
        wan_init(m);
        return wan_fail(m, "%s: empty", path);
    }
    rc = wan_parse(m, buf, len, path);
    free(buf);
    return rc;
}

int wan_evaluate(const struct wan_model *m, const int reachable[], unsigned long long now_ms,
                 struct wan_profile_state states[], struct wan_decision *out)
{
    int best = -1;
    int previous = out->active;

    /* 1. Per-profile up/down hysteresis. */
    for (size_t i = 0; i < m->nprofiles; i++) {
        struct wan_profile_state *s = &states[i];
        const struct wan_profile *p = &m->profiles[i];
        if (reachable[i]) {
            s->fail_count = 0;
            if (!s->up) {
                s->ok_count++;
                if (s->ok_count >= p->probe.rise_threshold) {
                    s->up = 1;
                    s->ok_count = 0;
                    s->last_change_ms = now_ms;
                }
            }
        } else {
            s->ok_count = 0;
            if (s->up) {
                s->fail_count++;
                if (s->fail_count >= p->probe.fail_threshold) {
                    s->up = 0;
                    s->fail_count = 0;
                    s->last_change_ms = now_ms;
                }
            }
        }
    }
    /* 2. Best eligible profile by priority value, then config order. */
    for (size_t i = 0; i < m->nprofiles; i++) {
        if (!states[i].up) {
            continue;
        }
        if (best < 0 || m->profiles[i].priority < m->profiles[best].priority) {
            best = (int)i;
        }
    }
    /* 3. Stickiness: keep the incumbent while it is healthy and young. */
    if (best >= 0 && previous >= 0 && previous != best && states[previous].up) {
        unsigned long long age = now_ms - states[previous].last_change_ms;
        if (age < (unsigned long long)m->stickiness_ms) {
            out->active = previous;
            snprintf(out->reason, sizeof(out->reason),
                     "sticky: %s healthy for %llums, %s is preferred", m->profiles[previous].name,
                     age, m->profiles[best].name);
            out->changed = (out->active != previous) ? 1 : 0;
            snprintf(out->name, sizeof(out->name), "%s", m->profiles[out->active].name);
            return 0;
        }
    }
    out->active = best;
    out->changed = (best != previous) ? 1 : 0;
    if (best < 0) {
        snprintf(out->name, sizeof(out->name), "%s", "");
        snprintf(out->reason, sizeof(out->reason), "no uplink is up");
        return 0;
    }
    snprintf(out->name, sizeof(out->name), "%s", m->profiles[best].name);
    if (previous < 0 || previous == best) {
        snprintf(out->reason, sizeof(out->reason), "%s is the preferred healthy uplink",
                 m->profiles[best].name);
    } else {
        snprintf(out->reason, sizeof(out->reason), "failover to %s (priority %d)",
                 m->profiles[best].name, m->profiles[best].priority);
    }
    return 0;
}

static int family_rule_prio(const struct wan_model *m, size_t index)
{
    return m->priority_base + (int)index;
}

int wan_plan_render(const struct wan_model *m, const struct wan_decision *d,
                    const struct wan_profile_state states[], const char *generated_at,
                    char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.wan.plan.v1") != 0 ||
        jb_kv_str(&b, "active", d->active >= 0 ? m->profiles[d->active].name : "") != 0 ||
        jb_kv_str(&b, "generated_at", generated_at) != 0 ||
        jb_kv_int(&b, "stickiness_ms", m->stickiness_ms) != 0 ||
        jb_kv_str(&b, "reason", d->reason) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "profiles") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < m->nprofiles; i++) {
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "name", m->profiles[i].name) != 0 ||
                jb_kv_str(&b, "state", states[i].up ? "up" : "down") != 0 ||
                jb_kv_int(&b, "priority", m->profiles[i].priority) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "routes") == 0 && jb_arr(&b) == 0) {
        if (d->active >= 0) {
            const struct wan_profile *p = &m->profiles[d->active];
            /* Per-profile table default route (used by the fwmark rule). */
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "family", "ipv4") != 0 ||
                jb_kv_str(&b, "dst", "default") != 0 ||
                jb_kv_str(&b, "gateway", p->gateway) != 0 ||
                jb_kv_str(&b, "device", p->device) != 0 ||
                jb_kv_int(&b, "table", p->table) != 0 ||
                jb_kv_int(&b, "metric", p->metric) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
            }
            /* Main-table default route to the active uplink. */
            if (rc == 0 && (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                            jb_kv_str(&b, "family", "ipv4") != 0 ||
                            jb_kv_str(&b, "dst", "default") != 0 ||
                            jb_kv_str(&b, "gateway", p->gateway) != 0 ||
                            jb_kv_str(&b, "device", p->device) != 0 ||
                            jb_kv_int(&b, "table", 254) != 0 ||
                            jb_kv_int(&b, "metric", p->metric) != 0 ||
                            jb_obj_end(&b) != 0)) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_key(&b, "rules") == 0 && jb_arr(&b) == 0) {
        if (d->active >= 0) {
            const struct wan_profile *p = &m->profiles[d->active];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "family", "ipv4") != 0 ||
                jb_kv_int(&b, "priority", family_rule_prio(m, (size_t)d->active)) != 0 ||
                jb_kv_int(&b, "table", p->fwmark > 0 ? p->table : p->table) != 0 ||
                jb_kv_int(&b, "fwmark", p->fwmark) != 0 ||
                jb_kv_int(&b, "fwmask", p->fwmark > 0 ? 4294967295LL : 0) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_obj_end(&b) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_lit(&b, "\n") != 0) {
        rc = -1;
    }
    if (rc == 0) {
        if (strlen(jb_cstr(&b)) + 1 > outsz) {
            rc = -1;
        } else {
            snprintf(out, outsz, "%s", jb_cstr(&b));
        }
    }
    jb_free(&b);
    return rc;
}

int wan_model_json(const struct wan_model *m, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.wan.model.v1") != 0 ||
        jb_kv_int(&b, "profiles", (long long)m->nprofiles) != 0 ||
        jb_kv_int(&b, "priority_base", m->priority_base) != 0 ||
        jb_kv_int(&b, "stickiness_ms", m->stickiness_ms) != 0 ||
        jb_kv_str(&b, "plan_path", m->plan_path) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "profile_detail") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < m->nprofiles; i++) {
            const struct wan_profile *p = &m->profiles[i];
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "name", p->name) != 0 ||
                jb_kv_str(&b, "device", p->device) != 0 ||
                jb_kv_str(&b, "gateway", p->gateway) != 0 ||
                jb_kv_int(&b, "table", p->table) != 0 ||
                jb_kv_int(&b, "fwmark", p->fwmark) != 0 ||
                jb_kv_int(&b, "priority", p->priority) != 0 ||
                jb_kv_str(&b, "probe", p->probe.type) != 0 ||
                jb_kv_int(&b, "rule_priority", family_rule_prio(m, i)) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_obj_end(&b) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_lit(&b, "\n") != 0) {
        rc = -1;
    }
    if (rc == 0) {
        if (strlen(jb_cstr(&b)) + 1 > outsz) {
            rc = -1;
        } else {
            snprintf(out, outsz, "%s", jb_cstr(&b));
        }
    }
    jb_free(&b);
    return rc;
}

int wan_decision_json(const struct wan_decision *d, const struct wan_profile_state states[],
                      size_t nprofiles, char *out, size_t outsz)
{
    struct jbuf b;
    int rc = 0;

    jb_init(&b);
    if (b.err) {
        return -1;
    }
    if (jb_obj(&b) != 0 ||
        jb_kv_str(&b, "schema", "v5.wan.decision.v1") != 0 ||
        jb_kv_str(&b, "active", d->name) != 0 ||
        jb_kv_bool(&b, "changed", d->changed) != 0 ||
        jb_kv_str(&b, "reason", d->reason) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_key(&b, "profiles") == 0 && jb_arr(&b) == 0) {
        for (size_t i = 0; i < nprofiles; i++) {
            char fs[32];
            snprintf(fs, sizeof(fs), "%d/%d", states[i].fail_count, states[i].ok_count);
            if (jb_comma(&b) != 0 || jb_obj(&b) != 0 ||
                jb_kv_str(&b, "state", states[i].up ? "up" : "down") != 0 ||
                jb_kv_str(&b, "counters", fs) != 0 ||
                jb_obj_end(&b) != 0) {
                rc = -1;
                break;
            }
        }
        if (jb_arr_end(&b) != 0) {
            rc = -1;
        }
    }
    if (rc == 0 && jb_obj_end(&b) != 0) {
        rc = -1;
    }
    if (rc == 0 && jb_lit(&b, "\n") != 0) {
        rc = -1;
    }
    if (rc == 0) {
        if (strlen(jb_cstr(&b)) + 1 > outsz) {
            rc = -1;
        } else {
            snprintf(out, outsz, "%s", jb_cstr(&b));
        }
    }
    jb_free(&b);
    return rc;
}
