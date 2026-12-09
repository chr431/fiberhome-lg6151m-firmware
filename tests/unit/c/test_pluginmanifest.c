/* Host unit test for the plugin manifest: every rule of the plugin design's
 * section 2, each with the reason it is refused by.
 *
 * The manifest is judged the same way on every run and in the control plane,
 * so what is pinned here is behaviour: the smallest manifest is taken, the
 * design's own example is read field by field, and each refusal names its
 * rule. Original code, MIT.
 */
#include "pluginmanifest.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond, name)                                                          \
    do {                                                                           \
        checks++;                                                                  \
        if (cond) {                                                                \
            printf("ok   %s\n", name);                                            \
        } else {                                                                   \
            printf("FAIL %s (line %d)\n", name, __LINE__);                        \
            failures++;                                                            \
        }                                                                          \
    } while (0)

static const char *const LINKS[] = {"wan"};
static struct plugin_manifest m;
static char err[200];
static const char *dir_id = "ab";
static unsigned caps = PLUGIN_CAP_HTTP | PLUGIN_CAP_EAP;

static int parse(const char *text)
{
    memset(&m, 0, sizeof(m));
    err[0] = '\0';
    return plugin_manifest_parse(text, strlen(text), dir_id, LINKS, 1, caps, &m, err,
                                 sizeof(err));
}

#define GOOD(text, name) CHECK(parse(text) == 0, name)
#define BAD(text, needle, name)                                                    \
    do {                                                                           \
        int rc_ = parse(text);                                                     \
        checks++;                                                                  \
        if (rc_ != 0 && strstr(err, needle) != NULL) {                             \
            printf("ok   %s\n", name);                                            \
        } else {                                                                   \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, err);   \
            failures++;                                                            \
        }                                                                          \
    } while (0)

/* The head of a field object, left open for what a case adds: the caller
 * closes the field, the list and the manifest. */
#define FIELD_HEAD(key, type)                                                      \
    "{\"key\":\"" key "\",\"type\":\"" type "\",\"label\":{\"en\":\"F\"}"

/* A settings object judged against the manifest of the last GOOD parse. */
static int settings(const char *text)
{
    struct jdoc *doc = jparse(text, strlen(text), err, sizeof(err));
    int rc;

    if (doc == NULL) {
        return -2;
    }
    err[0] = '\0';
    rc = plugin_settings_check(&m, jroot(doc), err, sizeof(err));
    jdoc_free(doc);
    return rc;
}

#define SGOOD(text, name) CHECK(settings(text) == 0, name)
#define SBAD(text, needle, name)                                                   \
    do {                                                                           \
        int rc_ = settings(text);                                                  \
        checks++;                                                                  \
        if (rc_ != 0 && strstr(err, needle) != NULL) {                             \
            printf("ok   %s\n", name);                                            \
        } else {                                                                   \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, err);   \
            failures++;                                                            \
        }                                                                          \
    } while (0)

/* Which keys have a secret file on the disk, as the caller tells the pure
 * check: a list that ends in NULL. */
static const char *files[8];

static int have_file(void *ctx, const char *key)
{
    (void)ctx;
    for (size_t i = 0; i < 8 && files[i] != NULL; i++) {
        if (strcmp(files[i], key) == 0) {
            return 1;
        }
    }
    return 0;
}

/* A secrets object judged against the manifest of the last GOOD parse. */
static int secrets(const char *text)
{
    struct jdoc *doc = jparse(text, strlen(text), err, sizeof(err));
    int rc;

    if (doc == NULL) {
        return -2;
    }
    err[0] = '\0';
    rc = plugin_secrets_check(&m, jroot(doc), have_file, NULL, err, sizeof(err));
    jdoc_free(doc);
    return rc;
}

#define SECGOOD(text, name) CHECK(secrets(text) == 0, name)
#define SECBAD(text, needle, name)                                                 \
    do {                                                                           \
        int rc_ = secrets(text);                                                   \
        checks++;                                                                  \
        if (rc_ != 0 && strstr(err, needle) != NULL) {                             \
            printf("ok   %s\n", name);                                            \
        } else {                                                                   \
            printf("FAIL %s (line %d): rc %d, %s\n", name, __LINE__, rc_, err);   \
            failures++;                                                            \
        }                                                                          \
    } while (0)

/* The design's own example, section 2. */
#define EXAMPLE_HEAD                                                               \
    "{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"portal-example\",\"name\":\"Example portal\"," \
    "\"version\":\"1.0.0\",\"entry\":\"main.lua\",\"links\":[\"wan\"],"              \
    "\"capabilities\":{\"http\":true,\"eap\":false},\"tls_unsynced\":false,"         \
    "\"fields\":["                                                                  \
    "{\"key\":\"username\",\"type\":\"string\",\"label\":{\"en\":\"User name\",\"zh\":\"\\u8d26\\u53f7\"},\"required\":true}," \
    "{\"key\":\"password\",\"type\":\"password\",\"label\":{\"en\":\"Password\",\"zh\":\"\\u5bc6\\u7801\"},\"required\":true}," \
    "{\"key\":\"login_url\",\"type\":\"string\",\"label\":{\"en\":\"Login URL\"},\"required\":true}," \
    "{\"key\":\"probe_url\",\"type\":\"string\",\"label\":{\"en\":\"Probe URL\"},\"required\":true}," \
    "{\"key\":\"session_ttl_s\",\"type\":\"integer\",\"label\":{\"en\":\"Session lifetime (s)\"},\"min\":60,\"max\":3600,\"default\":600}" \
    "]}"

static int secret_ok(const char *key, const char *value)
{
    const struct plugin_field *f = plugin_manifest_field(&m, key);

    return f != NULL && plugin_value_check(f, value, err, sizeof(err)) == 0;
}

int main(void)
{
    const struct plugin_field *f;
    char long_text[600];

    /* --- taken -------------------------------------------------------------- */
    GOOD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\"}",
         "the smallest manifest is taken");
    CHECK(strcmp(m.id, "ab") == 0 && strcmp(m.name, "ab") == 0 && strcmp(m.version, "1") == 0 &&
          strcmp(m.entry, "main.lua") == 0, "and read as itself, its name being its id");
    CHECK(m.nlinks == 1 && strcmp(m.links[0], "wan") == 0 && m.caps == 0 && m.nfields == 0 &&
          m.tls_unsynced == 0, "on the image's first link, with nothing asked");

    dir_id = "portal-example";
    GOOD(EXAMPLE_HEAD, "the design's example is taken");
    CHECK(strcmp(m.name, "Example portal") == 0 && strcmp(m.version, "1.0.0") == 0,
          "its name and version");
    CHECK(m.caps == PLUGIN_CAP_HTTP && m.nlinks == 1 && plugin_manifest_runs_on(&m, "wan") == 1 &&
          plugin_manifest_runs_on(&m, "wifi") == 0, "it asks for http and runs on wan alone");
    CHECK(m.nfields == 5, "five fields");
    f = plugin_manifest_field(&m, "username");
    CHECK(f != NULL && f->type == PFT_STRING && f->required && !f->has_default &&
          strcmp(f->label_en, "User name") == 0, "a required string, by its label");
    /* label.zh was spelled with escapes: it must have come out as the bytes */
    CHECK(f != NULL && strcmp(f->label_zh, "\xe8\xb4\xa6\xe5\x8f\xb7") == 0,
          "and its Chinese label as UTF-8 bytes");
    f = plugin_manifest_field(&m, "password");
    CHECK(f != NULL && f->type == PFT_PASSWORD && f->required && !f->has_default &&
          f->label_zh[0] != '\0', "a required password");
    f = plugin_manifest_field(&m, "session_ttl_s");
    CHECK(f != NULL && f->type == PFT_INTEGER && f->min == 60 && f->max == 3600 &&
          f->has_default && f->def_int == 600 && !f->required,
          "an integer between its bounds, with a default");
    CHECK(plugin_manifest_field(&m, "nope") == NULL, "a key that is not there is not a field");
    dir_id = "ab";

    /* --- the grammar of names ------------------------------------------------ */
    GOOD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1.2.3-rc.4\",\"entry\":\"main.lua\"}",
         "a version may carry dots and dashes");
    GOOD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"" "1\",\"entry\":\"A-b_9.lua\"}",
         "an entry may carry capitals, a dash and an underscore");

    /* --- refused, by rule ---------------------------------------------------- */
    BAD("{\"schema\":", "not JSON", "text that is not JSON");
    BAD("[]", "not an object", "a manifest that is not an object");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"extra\":1}",
        "unknown key \"extra\"", "an unknown key at the top");
    BAD("{\"schema\":\"v5.uplink.plugin.v2\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\"}",
        "schema is not", "another schema");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"version\":\"1\",\"entry\":\"main.lua\"}",
        "id is not", "a manifest with no id");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"Ab\",\"version\":\"1\",\"entry\":\"main.lua\"}",
        "id is not", "an id with a capital");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"a\",\"version\":\"1\",\"entry\":\"main.lua\"}",
        "id is not", "an id of one character");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"a2345678901234567890123456\",\"version\":\"1\",\"entry\":\"main.lua\"}",
        "id is not", "an id over 24 characters");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"cd\",\"version\":\"1\",\"entry\":\"main.lua\"}",
        "its id is not the package's name \"ab\"", "an id that is not its directory's name");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"name\":5}",
        "name is not a string", "a name that is not a string");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"name\":\"a\\u0001b\"}",
        "name is not text", "a name with a control character");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"entry\":\"main.lua\"}",
        "version is not", "a manifest with no version");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1.0!\",\"entry\":\"main.lua\"}",
        "version is not", "a version with a character of its own");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"12345678901234567\",\"entry\":\"main.lua\"}",
        "version is not", "a version over 16 characters");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\"}",
        "entry is not", "a manifest with no entry");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"sub/main.lua\"}",
        "entry is not", "an entry with a slash");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"..lua\"}",
        "entry is not", "an entry of two dots");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.txt\"}",
        "entry is not", "an entry that is not Lua");
    memset(long_text, 'a', sizeof(long_text));
    long_text[33] = '\0';
    {
        char text[256];

        snprintf(text, sizeof(text),
                 "{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"%.40s.lua\"}",
                 long_text);
        BAD(text, "entry is not", "an entry over 32 characters before .lua");
    }
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"name\":\"a\\u0000b\"}",
        "spells a NUL", "a string that spells a NUL");

    /* links */
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"links\":[]}",
        "at least one link", "an empty links list");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"links\":\"wan\"}",
        "at least one link", "links that is not a list");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"links\":[\"wifi\"]}",
        "a link this image does not have", "the wifi link, which the image does not have");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"links\":[\"wan\",\"wifi\"]}",
        "a link this image does not have", "a good link beside one the image does not have");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"links\":[1]}",
        "not a link's name", "a link that is not a name");

    /* capabilities */
    caps = 0;
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"capabilities\":{\"http\":true}}",
        "asks for the http capability", "http asked of an image without the broker");
    caps = PLUGIN_CAP_HTTP;
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"capabilities\":{\"eap\":true}}",
        "asks for the eap capability", "eap asked of an image with http alone");
    GOOD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"capabilities\":{\"http\":true,\"eap\":false}}",
         "http asked of an image that serves it");
    caps = PLUGIN_CAP_HTTP | PLUGIN_CAP_EAP;
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"capabilities\":{\"ftp\":true}}",
        "capabilities is not an object of http and eap (\"ftp\")", "a capability that does not exist");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"capabilities\":{\"http\":\"yes\"}}",
        "capabilities.http is not true or false", "a capability that is not a switch");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"tls_unsynced\":\"no\"}",
        "tls_unsynced is not true or false", "tls_unsynced that is not a switch");

    /* fields */
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":{}}",
        "fields is not a list", "fields that is not a list");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[1]}",
        "a field is not an object", "a field that is not an object");
    {
        char text[1600];
        size_t n = 0;

        n += (size_t)snprintf(text + n, sizeof(text) - n,
                              "{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[");
        for (int i = 0; i < 17; i++) {
            n += (size_t)snprintf(text + n, sizeof(text) - n,
                                  "%s{\"key\":\"f%d\",\"type\":\"boolean\",\"label\":{\"en\":\"F\"}}",
                                  i > 0 ? "," : "", i);
        }
        snprintf(text + n, sizeof(text) - n, "]}");
        BAD(text, "more than 16 fields", "seventeen fields");
    }
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "string") ",\"placeholder\":\"x\"}]}",
        "unknown key \"placeholder\"", "a field with a key nobody knows");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("User", "string") "}]}",
        "key is not", "a field's key with a capital");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a-b", "string") "}]}",
        "key is not", "a field's key with a dash");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("", "string") "}]}",
        "key is not", "a field's key that is empty");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "string") "}," FIELD_HEAD("a", "boolean") "}]}",
        "two fields with the key \"a\"", "two fields with one key");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[{\"key\":\"a\",\"label\":{\"en\":\"F\"}}]}",
        "has no type", "a field with no type");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "text") "}]}",
        "which is not string, password, integer, boolean or enum", "a type not in the table");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[{\"key\":\"a\",\"type\":\"string\"}]}",
        "has no label object", "a field with no label");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[{\"key\":\"a\",\"type\":\"string\",\"label\":{\"zh\":\"F\"}}]}",
        "has no label.en", "a label with no English");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[{\"key\":\"a\",\"type\":\"string\",\"label\":{\"en\":\"F\",\"de\":\"F\"}}]}",
        "the key \"de\"", "a label in a language the page does not show");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[{\"key\":\"a\",\"type\":\"string\",\"label\":{\"en\":\"A\\u001fB\"}}]}",
        "not text", "a label with a control character");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "string") ",\"required\":\"yes\"}]}",
        "required that is not true or false", "required that is not a switch");

    /* defaults and bounds, by type */
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "string") ",\"default\":5}]}",
        "default that is not a string", "a string with a default that is not one");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "string") ",\"min\":1}]}",
        "has no use for min", "a string with a bound");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "password") ",\"default\":\"x\"}]}",
        "a secret is never in the manifest", "a password with a default");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "password") ",\"values\":[\"a\",\"b\"]}]}",
        "has no use for values", "a password with values");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "integer") "}]}",
        "without both bounds", "an integer with no bounds");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "integer") ",\"min\":1}]}",
        "without both bounds", "an integer with one bound");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "integer") ",\"min\":10,\"max\":5}]}",
        "min over its max", "an integer whose min is over its max");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "integer") ",\"min\":1,\"max\":5,\"default\":9}]}",
        "default outside its bounds", "an integer with a default outside its bounds");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "integer") ",\"min\":1,\"max\":5,\"default\":2.5}]}",
        "default that is not a whole number", "an integer with a default that is not whole");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "integer") ",\"min\":1,\"max\":5,\"values\":[\"a\"]}]}",
        "has no use for values", "an integer with values");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "boolean") ",\"default\":\"yes\"}]}",
        "default that is not true or false", "a boolean with a default that is not a switch");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "enum") "}]}",
        "without two to eight values", "an enum with no values");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "enum") ",\"values\":[\"one\"]}]}",
        "without two to eight values", "an enum with one value");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "enum") ",\"values\":[\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\"]}]}",
        "without two to eight values", "an enum with nine values");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "enum") ",\"values\":[\"one\",\"one\"]}]}",
        "the value \"one\" twice", "an enum with a value twice");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "enum") ",\"values\":[\"one\",\"two\"],\"default\":\"three\"}]}",
        "default that is not one of its values", "an enum with a default outside its values");
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("a", "enum") ",\"values\":[\"one\",\"two\"],\"min\":1}]}",
        "has no use for min", "an enum with a bound");

    /* a directory whose own name breaks the rule */
    dir_id = "Bad";
    BAD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\"}",
        "package's name \"Bad\" is not", "a package directory whose name is not an id");
    dir_id = "ab";

    /* --- settings, judged by the manifest ---------------------------------- */
    GOOD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("user", "string") ",\"required\":true}," FIELD_HEAD("pass", "password") "}," FIELD_HEAD("ttl", "integer") ",\"min\":60,\"max\":600,\"default\":300}," FIELD_HEAD("on", "boolean") "}," FIELD_HEAD("mode", "enum") ",\"values\":[\"a\",\"b\"],\"default\":\"b\"}]}",
         "a manifest with one field of every type");
    SGOOD("{\"user\":\"ann\",\"ttl\":120,\"on\":false,\"mode\":\"a\"}",
          "settings of every type are taken");
    SGOOD("{\"user\":\"ann\"}", "and the rest by their defaults, or absent");
    SBAD("{\"user\":\"ann\",\"who\":\"x\"}", "which the manifest does not declare",
         "a settings key the manifest does not declare");
    SBAD("{\"user\":\"ann\",\"pass\":\"x\"}", "a password is never in the document",
         "a password in the document");
    SBAD("{\"user\":5}", "\"user\" is not a string", "a string given a number");
    SBAD("{\"user\":\"a\\u0007b\"}", "\"user\" is not a string", "a string with a control character");
    SBAD("{\"ttl\":\"120\"}", "\"ttl\" is not a whole number", "an integer given a string");
    SBAD("{\"ttl\":1200}", "\"ttl\" is not a whole number from 60 to 600", "an integer past its max");
    SBAD("{\"ttl\":59}", "from 60 to 600", "an integer under its min");
    SBAD("{\"ttl\":1.5}", "\"ttl\" is not a whole number", "an integer given a fraction");
    SBAD("{\"on\":\"true\"}", "\"on\" is not true or false", "a boolean given a string");
    SBAD("{\"mode\":\"c\"}", "\"mode\" is not one of its values", "an enum given another word");
    SBAD("{\"user\":null}", "\"user\" is not a string", "a string given null");
    SBAD("[\"user\"]", "settings is not an object", "settings that is not an object");
    CHECK(plugin_settings_check(&m, NULL, err, sizeof(err)) != 0,
          "no settings at all leaves a required field out");
    dir_id = "ab";
    GOOD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("user", "string") ",\"required\":true,\"default\":\"ann\"}," FIELD_HEAD("pass", "password") ",\"required\":true}]}",
         "a required field with a default");
    CHECK(plugin_settings_check(&m, NULL, err, sizeof(err)) == 0,
          "and then no settings at all is a document (a required password is a file)");

    /* --- the secrets sent with the settings, judged by the manifest --------- */
    files[0] = NULL;
    SECGOOD("{\"pass\":\"abcd\"}", "a required password, sent as a secret");
    SECGOOD("{\"pass\":\"\xe5\xaf\x86\xe7\xa0\x81\"}", "one in Chinese");
    SECBAD("{}", "\"pass\" is required and is not set", "a required password neither sent nor on the disk");
    files[0] = "pass";
    files[1] = NULL;
    SECGOOD("{}", "a required password that has a file needs none sent");
    SECGOOD("{\"pass\":\"new-pass\"}", "and one sent is taken over the file");
    SECBAD("{\"pass\":\"ab\"}", "the password for \"pass\" is under 4 bytes", "one sent, too short");
    SECBAD("{\"pass\":5}", "the secret \"pass\" is not a string", "a number where a password goes");
    SECBAD("{\"pass\":null}", "the secret \"pass\" is not a string", "null where a password goes");
    SECBAD("{\"who\":\"x\"}", "the secrets have \"who\", which the manifest does not declare",
           "a secret the manifest does not declare");
    SECBAD("{\"user\":\"ann\"}", "\"user\" is not a password: its value belongs in the document",
           "a string's value sent as a secret");
    SECBAD("[\"pass\"]", "the secrets are not an object", "secrets that are not an object");
    files[0] = NULL;
    err[0] = '\0';
    CHECK(plugin_secrets_check(&m, NULL, have_file, NULL, err, sizeof(err)) != 0 &&
          strstr(err, "is required and is not set") != NULL,
          "no secrets sent is judged as none: the required password is still out");
    files[0] = "pass";
    files[1] = NULL;
    err[0] = '\0';
    CHECK(plugin_secrets_check(&m, NULL, have_file, NULL, err, sizeof(err)) == 0,
          "and no secrets sent is fine when the file is there");

    /* --- a secret's text ----------------------------------------------------- */
    dir_id = "ab";
    GOOD("{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"ab\",\"version\":\"1\",\"entry\":\"main.lua\",\"fields\":[" FIELD_HEAD("pass", "password") "}," FIELD_HEAD("user", "string") "}]}",
         "a manifest with a password and a string");
    CHECK(secret_ok("pass", "abcd"), "a password of four bytes is taken");
    CHECK(!secret_ok("pass", "abc"), "one of three is refused");
    memset(long_text, 'p', sizeof(long_text));
    long_text[256] = '\0';
    CHECK(secret_ok("pass", long_text), "one of 256 bytes is taken");
    long_text[256] = 'p';
    long_text[257] = '\0';
    CHECK(!secret_ok("pass", long_text), "one of 257 is refused");
    CHECK(!secret_ok("pass", "ab\tc"), "one with a control character is refused");
    CHECK(!secret_ok("pass", "ab\xc3"), "one that is not UTF-8 is refused");
    CHECK(secret_ok("pass", "\xe5\xaf\x86\xe7\xa0\x81"), "one in Chinese is taken");
    CHECK(secret_ok("user", "ann"), "a string's text is taken");
    CHECK(!secret_ok("user", ""), "an empty string is refused");
    err[0] = '\0';
    CHECK(plugin_value_check(plugin_manifest_field(&m, "pass"), "ab", err, sizeof(err)) != 0 &&
          strstr(err, "under 4 bytes") != NULL, "and the reason says why");

    /* --- a Lua file's name --------------------------------------------------- */
    CHECK(plugin_lua_name_ok("main.lua") && plugin_lua_name_ok("a.lua") &&
          plugin_lua_name_ok("A-b_9.lua") &&
          plugin_lua_name_ok("12345678901234567890123456789012.lua"),
          "a file's name, with its one character and with its 32");
    CHECK(!plugin_lua_name_ok("123456789012345678901234567890123.lua") &&
          !plugin_lua_name_ok("/x.lua") && !plugin_lua_name_ok("../x.lua") &&
          !plugin_lua_name_ok("..lua") && !plugin_lua_name_ok(".lua") &&
          !plugin_lua_name_ok("main.Lua") && !plugin_lua_name_ok("main.lua ") &&
          !plugin_lua_name_ok("main.lua.bak") && !plugin_lua_name_ok("-main.lua"),
          "and nothing else is: no slash, no dot, no path, no room at the end");

    printf("test_pluginmanifest: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
