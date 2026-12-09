/* pluginmanifest - the manifest of an uplink plugin, parsed and judged.
 *
 * The rules are the plugin design's section 2 (ADR-0054): a manifest is one
 * JSON object of known keys, and anything it does not say is refused by name,
 * so a package that stops validating is `absent` with the reason in the audit
 * row. Pure: no file, no clock, no state - the same code judges a package on
 * every run, and a link document's settings against it, in the control plane.
 * Original code, MIT.
 */
#ifndef PLUGINMANIFEST_H
#define PLUGINMANIFEST_H

#include <stddef.h>

#include "netjson.h"

/* A package's limits (the design's section 1). */
#define PLUGIN_PKG_LUA_MAX 8
#define PLUGIN_PKG_LUA_BYTES (128 * 1024)
#define PLUGIN_PKG_TOTAL_BYTES (256 * 1024)
#define PLUGIN_MANIFEST_BYTES 8192
#define PLUGIN_MANIFEST_SCHEMA "v5.uplink.plugin.v1"

#define PLUGIN_ID_MAX 24             /* [a-z][a-z0-9-]{1,23} */
#define PLUGIN_VERSION_MAX 16        /* [0-9A-Za-z.-]{1,16} */
#define PLUGIN_LABEL_MAX 64
#define PLUGIN_TEXT_MAX 256          /* a string's or a password's bytes */
#define PLUGIN_PASSWORD_MIN 4
#define PLUGIN_FILE_MAX 37           /* a Lua file's name: 32, ".lua", NUL */
#define PLUGIN_ENUM_MAX 8
#define PLUGIN_ENUM_VALUE_MAX 64
#define PLUGIN_FIELDS_MAX 16
#define PLUGIN_LINKS_MAX 8

/* What an image may serve; the runner says which it does. */
#define PLUGIN_CAP_HTTP 1u
#define PLUGIN_CAP_EAP 2u

enum plugin_field_type {
    PFT_NONE = 0,
    PFT_STRING,
    PFT_PASSWORD,
    PFT_INTEGER,
    PFT_BOOLEAN,
    PFT_ENUM
};

struct plugin_field {
    char key[PLUGIN_ID_MAX + 1];
    int type;
    char label_en[PLUGIN_LABEL_MAX + 1];
    char label_zh[PLUGIN_LABEL_MAX + 1];   /* empty when there is none */
    int required;
    int has_default;
    char def[PLUGIN_TEXT_MAX + 1];         /* a string's, or an enum's */
    long long def_int;
    int def_bool;
    long long min;
    long long max;
    size_t nvalues;
    char values[PLUGIN_ENUM_MAX][PLUGIN_ENUM_VALUE_MAX + 1];
};

struct plugin_manifest {
    char id[PLUGIN_ID_MAX + 1];
    char name[PLUGIN_LABEL_MAX + 1];
    char version[PLUGIN_VERSION_MAX + 1];
    char entry[PLUGIN_FILE_MAX];
    size_t nlinks;                         /* the links it runs on, by name */
    char links[PLUGIN_LINKS_MAX][PLUGIN_ID_MAX + 1];
    unsigned caps;
    int tls_unsynced;
    size_t nfields;
    struct plugin_field fields[PLUGIN_FIELDS_MAX];
};

/* Parse and judge a manifest's text. `dir_id` is the package directory's own
 * name; `links` the links the image has; `caps` the capabilities it serves.
 * 0 with *out filled, or -1 with the reason in err. */
int plugin_manifest_parse(const char *text, size_t len, const char *dir_id,
                          const char *const *links, size_t nlinks, unsigned caps,
                          struct plugin_manifest *out, char *err, size_t errsz);

/* Whether a manifest runs on the link named: 1 or 0. */
int plugin_manifest_runs_on(const struct plugin_manifest *m, const char *link);

/* The field with that key, or NULL. */
const struct plugin_field *plugin_manifest_field(const struct plugin_manifest *m,
                                                 const char *key);

/* Judge a link document's settings against a manifest: every key declared, a
 * password never there (a secret is a file), every value of its field's type,
 * every required field given or defaulted. `settings` may be NULL: none. */
int plugin_settings_check(const struct plugin_manifest *m, const struct jval *settings,
                          char *err, size_t errsz);

/* Judge the secrets a control plane sends with the settings - a JSON object of
 * strings, one per password field, which never enter the document: every key a
 * declared password, every value one a secret file could hold, and every
 * required password either sent here or already in its file (`have_file` says
 * which have one; it may be NULL when the caller knows of none). `secrets` may
 * be NULL: none sent. */
int plugin_secrets_check(const struct plugin_manifest *m, const struct jval *secrets,
                         int (*have_file)(void *ctx, const char *key), void *ctx, char *err,
                         size_t errsz);

/* Judge one text for one field - a secret file's content goes through here. */
int plugin_value_check(const struct plugin_field *f, const char *value, char *err,
                       size_t errsz);

/* A Lua file's name as the package may hold it: [A-Za-z0-9_-]{1,32}\.lua, and
 * nothing else - no slash, no dot but the one before lua. */
int plugin_lua_name_ok(const char *name);

#endif
