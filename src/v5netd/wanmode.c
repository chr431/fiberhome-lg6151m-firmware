/* wanmode - the egress plan's document and vocabulary (ADR-0032).
 *
 * Original code, MIT. No libc beyond stdio/string: this module is compiled
 * into the daemon and into the host self-test (tests/c/p3net_selftest.c).
 */
#include "wanmode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *nm_wan_mode_name(enum nm_wan_mode m)
{
    switch (m) {
    case NM_WAN_CELLULAR_ONLY:
        return "cellular_only";
    case NM_WAN_CELLULAR_PREFERRED:
        return "cellular_preferred";
    case NM_WAN_ETHERNET_ONLY:
        return "ethernet_only";
    case NM_WAN_ETHERNET_PREFERRED:
        return "ethernet_preferred";
    case NM_WAN_SPLIT:
        return "split";
    }
    return "?";
}

int nm_wan_mode_from_name(const char *s, enum nm_wan_mode *out)
{
    if (s == NULL || s[0] == '\0' || out == NULL) {
        return -1;
    }
    /* The V5 names, then V4's five (a migrated config keeps its meaning). */
    if (strcmp(s, "cellular_only") == 0 || strcmp(s, "cell_only") == 0) {
        *out = NM_WAN_CELLULAR_ONLY;
    } else if (strcmp(s, "cellular_preferred") == 0 || strcmp(s, "cell_prio") == 0 ||
               strcmp(s, "bearer") == 0) {
        *out = NM_WAN_CELLULAR_PREFERRED;
    } else if (strcmp(s, "ethernet_only") == 0 || strcmp(s, "eth_only") == 0) {
        *out = NM_WAN_ETHERNET_ONLY;
    } else if (strcmp(s, "ethernet_preferred") == 0 || strcmp(s, "eth_prio") == 0 ||
               strcmp(s, "wire") == 0) {
        *out = NM_WAN_ETHERNET_PREFERRED;
    } else if (strcmp(s, "split") == 0 || strcmp(s, "weight") == 0 || strcmp(s, "ratio") == 0) {
        *out = NM_WAN_SPLIT;
    } else {
        return -1;
    }
    return 0;
}

void nm_wan_policy_defaults(struct nm_wan_policy *p)
{
    if (p == NULL) {
        return;
    }
    memset(p, 0, sizeof(*p));
    p->mode = NM_WAN_CELLULAR_PREFERRED;
    p->weight = NM_WAN_WEIGHT_DEFAULT;
}

/* One key=value token at a time. The first writer of this file put both pairs
 * on one line, so the scanner is whitespace-delimited, not line-based (the
 * lesson the ADR-0021 parser records). */
static const char *scan_token(const char *p, char *key, size_t keysz, char *val, size_t valsz)
{
    size_t kn = 0, vn = 0;

    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    while (*p != '\0' && *p != '=' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
        if (kn + 1 < keysz) {
            key[kn++] = *p;
        }
        p++;
    }
    key[kn] = '\0';
    val[0] = '\0';
    if (*p == '=') {
        p++;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            if (vn + 1 < valsz) {
                val[vn++] = *p;
            }
            p++;
        }
    }
    val[vn] = '\0';
    return p;
}

int nm_wan_policy_parse(const char *text, struct nm_wan_policy *p)
{
    const char *cur;
    int saw_mode = 0;

    nm_wan_policy_defaults(p);
    if (text != NULL) {
        p->present = 1;
    }
    for (cur = text; cur != NULL && *cur != '\0';) {
        char key[32];
        char val[64];

        cur = scan_token(cur, key, sizeof(key), val, sizeof(val));
        if (key[0] == '\0') {
            continue;
        }
        if (strcmp(key, "mode") == 0) {
            enum nm_wan_mode m;
            if (nm_wan_mode_from_name(val, &m) != 0) {
                nm_wan_policy_defaults(p);
                snprintf(p->err, sizeof(p->err),
                         "mode '%s' is not one of cellular_only|cellular_preferred|"
                         "ethernet_only|ethernet_preferred|split",
                         val);
                return -1;
            }
            p->mode = m;
            saw_mode = 1;
        } else if (strcmp(key, "prefer") == 0) {
            enum nm_wan_mode m;
            /* Legacy alias: only the two preferred modes. Anything else is a
             * typo the old parser would have silently read as "bearer". */
            if (nm_wan_mode_from_name(val, &m) != 0 || (m != NM_WAN_CELLULAR_PREFERRED &&
                                                        m != NM_WAN_ETHERNET_PREFERRED)) {
                nm_wan_policy_defaults(p);
                snprintf(p->err, sizeof(p->err), "prefer '%s' is not bearer|wire", val);
                return -1;
            }
            if (!saw_mode) {
                p->mode = m;
            }
        } else if (strcmp(key, "weight") == 0) {
            char *end = NULL;
            long w = strtol(val, &end, 10);
            if (val[0] == '\0' || end == NULL || *end != '\0' ||
                w < NM_WAN_WEIGHT_MIN || w > NM_WAN_WEIGHT_MAX) {
                nm_wan_policy_defaults(p);
                snprintf(p->err, sizeof(p->err), "weight '%s' is not %d..%d", val,
                         NM_WAN_WEIGHT_MIN, NM_WAN_WEIGHT_MAX);
                return -1;
            }
            p->weight = (int)w;
        } else if (strcmp(key, "wire") == 0) {
            /* A device name that does not fit IF_NAMESIZE cannot be an
             * interface; refuse rather than truncate it into another one. */
            if (strlen(val) >= sizeof(p->wire)) {
                nm_wan_policy_defaults(p);
                snprintf(p->err, sizeof(p->err), "wire '%s' is not an interface name", val);
                return -1;
            }
            memcpy(p->wire, val, strlen(val) + 1);
        } else if (strcmp(key, "bearer") == 0) {
            if (strlen(val) >= sizeof(p->bearer)) {
                nm_wan_policy_defaults(p);
                snprintf(p->err, sizeof(p->err), "bearer '%s' is not an interface name", val);
                return -1;
            }
            memcpy(p->bearer, val, strlen(val) + 1);
        } else if (key[0] == '#') {
            /* a comment: skip to the end of the line */
            while (*cur != '\0' && *cur != '\n') {
                cur++;
            }
        }
        /* Unknown keys are ignored on purpose: the file is shared with the boot
         * script, and a key this daemon does not know is the script's. */
    }
    return 0;
}

int nm_wan_policy_read(const char *path, struct nm_wan_policy *p)
{
    char text[1024];
    size_t got = 0;
    FILE *f;

    nm_wan_policy_defaults(p);
    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    f = fopen(path, "r");
    if (f == NULL) {
        return 0; /* absent: the defaults hold, and that is not an error */
    }
    got = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[got] = '\0';
    if (nm_wan_policy_parse(text, p) != 0) {
        return -1;
    }
    p->present = 1;
    return 0;
}

int nm_wan_policy_json(const struct nm_wan_policy *p, char *out, size_t outsz)
{
    return snprintf(out, outsz,
                    "{\"present\":%s,\"mode\":\"%s\",\"weight\":%d,\"wire\":\"%s\","
                    "\"bearer\":\"%s\",\"error\":\"%s\"}",
                    p->present ? "true" : "false", nm_wan_mode_name(p->mode), p->weight,
                    p->wire, p->bearer, p->err);
}
