/* uplinkdoc - the link document, v5.uplink.doc.v1: parse, check, render, adopt.
 *
 * An uplink a plugin can authenticate is a link: one device, one way to get
 * an address, and one login or none. The document is the truth
 * (/data/v5/etc/uplink.json, ADR-0054); two files the boot chain already
 * reads are rendered from it, the way wifi.json is rendered to wifi.env.
 *
 * Pure logic - no file, no fork, no netlink - so the host tests exercise the
 * rules the box applies: the control plane's checker and this parser are the
 * same code. Original code, MIT.
 */
#ifndef UPLINKDOC_H
#define UPLINKDOC_H

#include <stddef.h>

#include "uplinkplan.h"        /* struct uplink_env: the LAN and the bearer to stay off */

#define UPLINK_DOC_SCHEMA "v5.uplink.doc.v1"
#define UPLINK_DOC_MAX 16384           /* the document, in bytes */
#define UPLINK_ENV_MAX 4096            /* one rendered env file, in bytes */
#define UPLINK_LINK "wan"              /* the one link this round ships */

#define UPLINK_PLUGIN_ID_MAX 24        /* [a-z][a-z0-9-]{1,23}, with the NUL */
#define UPLINK_SETTINGS_MAX 4096       /* login.settings, as JSON text */
#define UPLINK_FIELDS_MAX 16

#define UPLINK_INTERVAL_MIN 30
#define UPLINK_INTERVAL_MAX 3600
#define UPLINK_INTERVAL_DEF 300
#define UPLINK_PREFIX_MIN 8
#define UPLINK_PREFIX_MAX 30
#define UPLINK_MTU_MIN 576
#define UPLINK_MTU_MAX 9000
#define UPLINK_METRIC_MIN 1
#define UPLINK_METRIC_MAX 1000
#define UPLINK_METRIC_DEF 100
#define UPLINK_DNS_MAX 3
#define UPLINK_DNS_LEN 46

enum uplink_addr_mode { UPLINK_ADDR_NONE = 0, UPLINK_ADDR_DHCP = 1, UPLINK_ADDR_STATIC = 2 };
enum uplink_login_mode { UPLINK_LOGIN_NONE = 0, UPLINK_LOGIN_PLUGIN = 1 };

struct uplink_address {
    int mode;
    char address[16];               /* static: a host address */
    int prefix;                     /* static: UPLINK_PREFIX_MIN..MAX */
    char gateway[16];               /* static: inside the subnet */
    char dns[UPLINK_DNS_MAX][UPLINK_DNS_LEN];
    int ndns;
    int mtu;                        /* 0 = unset */
    int metric;                     /* the metric of the link's own default route */
};

struct uplink_login {
    int mode;
    char plugin[UPLINK_PLUGIN_ID_MAX];      /* a package's id */
    int interval_s;                 /* the runner's fallback cadence */
    char settings[UPLINK_SETTINGS_MAX];     /* JSON text; "{}" when none */
};

struct uplink_link {
    char name[8];
    int enable;
    struct uplink_address address;
    struct uplink_login login;
};

struct uplink_doc {
    struct uplink_link links[1];    /* UPLINK_LINK, while the image ships one link */
    int nlinks;
};

const char *uplink_addr_mode_name(int mode);
const char *uplink_login_mode_name(int mode);

/* The image's own link: enabled, unaddressed, no login. */
void uplink_doc_default(struct uplink_doc *doc);

/* Parse and check the document. `env` carries the two networks a static
 * address must stay off (either may be "" / NULL for no guard). 0 when the
 * document is one the box will take; -1 and a reason naming the rule. */
int uplink_doc_parse(struct uplink_doc *doc, const char *text, size_t len,
                     const struct uplink_env *env, char *err, size_t errsz);
const struct uplink_link *uplink_doc_get(const struct uplink_doc *doc, const char *link);

/* The document as the canonical JSON that is written to the disk. */
int uplink_doc_json(const struct uplink_doc *doc, char *out, size_t outsz);

/* Render the two files S36wan sources. `old_wan` is the wan.env found on disk
 * (NULL when there is none): every line that is not one of the seven keys the
 * document owns - a comment, WAN_PREFER - is carried over as it was. */
int uplink_doc_render(const struct uplink_doc *doc, const char *old_wan,
                      char *wan_env, size_t wansz, char *uplink_env, size_t upsz,
                      char *err, size_t errsz);

/* The N-1 files (the charter's rule): no document, a wan.env and maybe an
 * uplink.conf. The address is adopted from the first. AUTHD_CMD and the old cadence
 * are not read: the binary-hook path is gone, so an upgrade
 * adopts no login until the operator chooses a package. A value the document
 * cannot say is refused with the key's name, and nothing is adopted. */
int uplink_doc_adopt(const char *wan_env, const char *uplink_conf,
                     const struct uplink_env *env, struct uplink_doc *doc,
                     char *err, size_t errsz);

/* The two names a document may carry. */
int uplink_plugin_id_ok(const char *id);

#endif /* UPLINKDOC_H */
