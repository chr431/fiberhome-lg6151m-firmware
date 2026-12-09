/* pluginmanifest - see pluginmanifest.h. Original code, MIT. */
#include "pluginmanifest.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int refuse(char *err, size_t errsz, const char *fmt, ...)
{
    va_list ap;

    if (err != NULL && errsz > 0) {
        va_start(ap, fmt);
        (void)vsnprintf(err, errsz, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* ---- the small grammars -------------------------------------------------- */

static int is_lower(char c)
{
    return c >= 'a' && c <= 'z';
}

static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}

/* [a-z] and then lower-case letters, digits and one more character - the
 * dash for an id, the underscore for a field's key. */
static int word_ok(const char *s, size_t min_len, size_t max_len, char extra)
{
    size_t n = strlen(s);

    if (n < min_len || n > max_len || !is_lower(s[0])) {
        return 0;
    }
    for (size_t i = 1; i < n; i++) {
        if (!is_lower(s[i]) && !is_digit(s[i]) && s[i] != extra) {
            return 0;
        }
    }
    return 1;
}

static int version_ok(const char *s)
{
    size_t n = strlen(s);

    if (n < 1 || n > PLUGIN_VERSION_MAX) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (!is_lower(s[i]) && !is_digit(s[i]) && !(s[i] >= 'A' && s[i] <= 'Z') &&
            s[i] != '.' && s[i] != '-') {
            return 0;
        }
    }
    return 1;
}

static int file_char(char c, int first)
{
    return is_lower(c) || (c >= 'A' && c <= 'Z') || is_digit(c) || c == '_' ||
           (c == '-' && !first);
}

int plugin_lua_name_ok(const char *name)
{
    size_t n = strlen(name);
    size_t stem;

    if (n < 5 || n > PLUGIN_FILE_MAX - 1 || strcmp(name + n - 4, ".lua") != 0) {
        return 0;
    }
    stem = n - 4;
    if (stem < 1 || stem > 32 || !file_char(name[0], 1)) {
        return 0;
    }
    for (size_t i = 1; i < stem; i++) {
        if (!file_char(name[i], 0)) {
            return 0;
        }
    }
    return 1;
}

/* UTF-8, well formed, with no control character, within its bytes. A C
 * string holds no NUL of its own; the one JSON can spell is refused before
 * the text is parsed. */
static int text_ok(const char *s, size_t min_bytes, size_t max_bytes)
{
    size_t len = strlen(s);

    if (len < min_bytes || len > max_bytes) {
        return 0;
    }
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)s[i];
        size_t n;

        if (c < 0x20 || c == 0x7f) {
            return 0;
        }
        if (c < 0x80) {
            n = 1;
        } else if ((c & 0xe0) == 0xc0) {
            if (c < 0xc2) {
                return 0;              /* overlong */
            }
            n = 2;
        } else if ((c & 0xf0) == 0xe0) {
            n = 3;
        } else if ((c & 0xf8) == 0xf0) {
            if (c > 0xf4) {
                return 0;
            }
            n = 4;
        } else {
            return 0;
        }
        if (i + n > len) {
            return 0;
        }
        for (size_t j = 1; j < n; j++) {
            if (((unsigned char)s[i + j] & 0xc0) != 0x80) {
                return 0;
            }
        }
        /* a surrogate, or past the last code point */
        if (n == 3 && c == 0xed && (unsigned char)s[i + 1] >= 0xa0) {
            return 0;
        }
        if (n == 4 && c == 0xf4 && (unsigned char)s[i + 1] >= 0x90) {
            return 0;
        }
        i += n;
    }
    return 1;
}

static int nul_escape(const char *text, size_t len)
{
    for (size_t i = 0; i + 6 <= len; i++) {
        if (text[i] == '\\' && text[i + 1] == 'u' && text[i + 2] == '0' && text[i + 3] == '0' &&
            text[i + 4] == '0' && text[i + 5] == '0') {
            return 1;
        }
    }
    return 0;
}

/* Every key of an object is one of the allowed: 1 when so, else 0 and *bad
 * is the first that is not. */
static int keys_known(const struct jval *obj, const char *const *allowed, size_t n,
                      const char **bad)
{
    size_t len = jobj_len(obj);

    for (size_t i = 0; i < len; i++) {
        const char *k = jobj_key(obj, i);
        int found = 0;

        if (k == NULL) {
            continue;
        }
        for (size_t j = 0; j < n && !found; j++) {
            found = strcmp(allowed[j], k) == 0;
        }
        if (!found) {
            *bad = k;
            return 0;
        }
    }
    return 1;
}

/* A whole number, or -1. */
static int get_int(const struct jval *v, long long *out)
{
    if (!jis_int(v)) {
        return -1;
    }
    return jint(v, out);
}

static int copy_bounded(char *dst, size_t dstsz, const char *src)
{
    size_t n = strlen(src);

    if (n >= dstsz) {
        return -1;
    }
    memcpy(dst, src, n + 1);
    return 0;
}

static const char *type_name(int type)
{
    switch (type) {
    case PFT_STRING:
        return "string";
    case PFT_PASSWORD:
        return "password";
    case PFT_INTEGER:
        return "integer";
    case PFT_BOOLEAN:
        return "boolean";
    case PFT_ENUM:
        return "enum";
    default:
        return "none";
    }
}

/* ---- one field ----------------------------------------------------------- */

static const char *const FIELD_KEYS[] = {"key", "type", "label", "required", "default",
                                         "min", "max", "values"};
static const char *const LABEL_KEYS[] = {"en", "zh"};

/* A key the field's type has no use for, or NULL. */
static const char *useless_key(const struct jval *o, int type)
{
    static const char *const none_text[] = {"min", "max", "values"};
    static const char *const none_plain[] = {"min", "max"};

    if (type == PFT_STRING || type == PFT_PASSWORD) {
        for (size_t i = 0; i < 3; i++) {
            if (jobj_get(o, none_text[i]) != NULL) {
                return none_text[i];
            }
        }
    }
    if (type == PFT_BOOLEAN || type == PFT_ENUM) {
        for (size_t i = 0; i < 2; i++) {
            if (jobj_get(o, none_plain[i]) != NULL) {
                return none_plain[i];
            }
        }
    }
    if (type == PFT_INTEGER && jobj_get(o, "values") != NULL) {
        return "values";
    }
    return NULL;
}

static int parse_field(const struct jval *o, const struct plugin_field *before, size_t nbefore,
                       struct plugin_field *f, char *err, size_t errsz)
{
    const char *bad = NULL;
    const char *s;
    const char *useless;
    struct jval *label, *v;
    int type = PFT_NONE;
    int has_default = 0;

    memset(f, 0, sizeof(*f));
    if (!jis_obj(o)) {
        return refuse(err, errsz, "a field is not an object");
    }
    if (!keys_known(o, FIELD_KEYS, sizeof(FIELD_KEYS) / sizeof(FIELD_KEYS[0]), &bad)) {
        return refuse(err, errsz, "a field has the unknown key \"%s\"", bad);
    }
    if (jstr(jobj_get(o, "key"), &s) != 0 || !word_ok(s, 1, PLUGIN_ID_MAX, '_')) {
        return refuse(err, errsz, "a field's key is not [a-z][a-z0-9_]{0,23}");
    }
    for (size_t i = 0; i < nbefore; i++) {
        if (strcmp(before[i].key, s) == 0) {
            return refuse(err, errsz, "two fields with the key \"%s\"", s);
        }
    }
    (void)copy_bounded(f->key, sizeof(f->key), s);

    if (jstr(jobj_get(o, "type"), &s) != 0) {
        return refuse(err, errsz, "field \"%s\" has no type", f->key);
    }
    for (type = PFT_STRING; type <= PFT_ENUM && strcmp(type_name(type), s) != 0; type++) {
        ;
    }
    if (type > PFT_ENUM) {
        return refuse(err, errsz,
                      "field \"%s\" has the type \"%s\", which is not string, password, "
                      "integer, boolean or enum", f->key, s);
    }
    f->type = type;

    label = jobj_get(o, "label");
    if (!jis_obj(label) || !keys_known(label, LABEL_KEYS, 2, &bad)) {
        return refuse(err, errsz, "field \"%s\" has no label object, or one with the key \"%s\"",
                      f->key, bad != NULL ? bad : "");
    }
    if (jstr(jobj_get(label, "en"), &s) != 0 || !text_ok(s, 1, PLUGIN_LABEL_MAX)) {
        return refuse(err, errsz, "field \"%s\" has no label.en, or one that is not text of %d "
                      "bytes", f->key, PLUGIN_LABEL_MAX);
    }
    (void)copy_bounded(f->label_en, sizeof(f->label_en), s);
    if (jis_str(jobj_get(label, "zh"))) {
        (void)jstr(jobj_get(label, "zh"), &s);
        if (!text_ok(s, 1, PLUGIN_LABEL_MAX)) {
            return refuse(err, errsz, "field \"%s\" has a label.zh that is not text of %d bytes",
                          f->key, PLUGIN_LABEL_MAX);
        }
        (void)copy_bounded(f->label_zh, sizeof(f->label_zh), s);
    }
    v = jobj_get(o, "required");
    if (v != NULL && !jis_null(v)) {
        if (!jis_bool(v)) {
            return refuse(err, errsz, "field \"%s\" has a required that is not true or false",
                          f->key);
        }
        (void)jbool(v, &f->required);
    }

    /* The default: never for a password, of the field's own type otherwise. */
    v = jobj_get(o, "default");
    has_default = v != NULL && !jis_null(v);
    if (has_default && type == PFT_PASSWORD) {
        return refuse(err, errsz,
                      "field \"%s\" is a password: a secret is never in the manifest", f->key);
    }
    if (has_default) {
        switch (type) {
        case PFT_STRING:
            if (jstr(v, &s) != 0 || !text_ok(s, 1, PLUGIN_TEXT_MAX)) {
                return refuse(err, errsz, "field \"%s\" has a default that is not a string",
                              f->key);
            }
            (void)copy_bounded(f->def, sizeof(f->def), s);
            break;
        case PFT_INTEGER:
            if (get_int(v, &f->def_int) != 0) {
                return refuse(err, errsz, "field \"%s\" has a default that is not a whole number",
                              f->key);
            }
            break;
        case PFT_BOOLEAN:
            if (!jis_bool(v)) {
                return refuse(err, errsz, "field \"%s\" has a default that is not true or false",
                              f->key);
            }
            (void)jbool(v, &f->def_bool);
            break;
        default:
            break;                   /* an enum's: checked against its values below */
        }
    }
    f->has_default = has_default;

    useless = useless_key(o, type);
    if (useless != NULL) {
        return refuse(err, errsz, "field \"%s\" is a %s and has no use for %s", f->key,
                      type_name(type), useless);
    }
    if (type == PFT_INTEGER) {
        if (get_int(jobj_get(o, "min"), &f->min) != 0 ||
            get_int(jobj_get(o, "max"), &f->max) != 0) {
            return refuse(err, errsz, "field \"%s\" is an integer without both bounds", f->key);
        }
        if (f->min > f->max) {
            return refuse(err, errsz, "field \"%s\" has a min over its max", f->key);
        }
        if (has_default && (f->def_int < f->min || f->def_int > f->max)) {
            return refuse(err, errsz, "field \"%s\" has a default outside its bounds", f->key);
        }
    }
    if (type == PFT_ENUM) {
        struct jval *vals = jobj_arr(o, "values");
        size_t nv = jis_arr(vals) ? jarr_len(vals) : 0;

        if (nv < 2 || nv > PLUGIN_ENUM_MAX) {
            return refuse(err, errsz, "field \"%s\" is an enum without two to eight values",
                          f->key);
        }
        for (size_t i = 0; i < nv; i++) {
            if (jstr(jarr_at(vals, i), &s) != 0 || !text_ok(s, 1, PLUGIN_ENUM_VALUE_MAX)) {
                return refuse(err, errsz,
                              "field \"%s\" has a value that is not text of %d bytes", f->key,
                              PLUGIN_ENUM_VALUE_MAX);
            }
            for (size_t j = 0; j < i; j++) {
                if (strcmp(f->values[j], s) == 0) {
                    return refuse(err, errsz, "field \"%s\" has the value \"%s\" twice", f->key, s);
                }
            }
            if (copy_bounded(f->values[i], sizeof(f->values[i]), s) != 0) {
                return refuse(err, errsz, "field \"%s\" has a value that is too long", f->key);
            }
        }
        f->nvalues = nv;
        if (has_default) {
            size_t i;

            if (jstr(v, &s) != 0) {
                return refuse(err, errsz, "field \"%s\" has a default that is not one of its values",
                              f->key);
            }
            for (i = 0; i < nv && strcmp(f->values[i], s) != 0; i++) {
                ;
            }
            if (i == nv) {
                return refuse(err, errsz, "field \"%s\" has a default that is not one of its values",
                              f->key);
            }
            (void)copy_bounded(f->def, sizeof(f->def), s);
        }
    }
    return 0;
}

/* ---- the manifest -------------------------------------------------------- */

static const char *const TOP_KEYS[] = {"schema", "id", "name", "version", "entry", "links",
                                       "capabilities", "tls_unsynced", "fields"};
static const char *const CAP_KEYS[] = {"http", "eap"};
static const unsigned CAP_BITS[] = {PLUGIN_CAP_HTTP, PLUGIN_CAP_EAP};

int plugin_manifest_parse(const char *text, size_t len, const char *dir_id,
                          const char *const *links, size_t nlinks, unsigned caps,
                          struct plugin_manifest *out, char *err, size_t errsz)
{
    char jerr[96];
    struct jdoc *doc;
    struct jval *root, *v;
    const char *bad = NULL;
    const char *s;
    int rc = -1;

    memset(out, 0, sizeof(*out));
    if (dir_id == NULL || !word_ok(dir_id, 2, PLUGIN_ID_MAX, '-')) {
        return refuse(err, errsz, "the package's name \"%s\" is not [a-z][a-z0-9-]{1,23}",
                      dir_id != NULL ? dir_id : "");
    }
    if (nul_escape(text, len)) {
        return refuse(err, errsz, "a string in the manifest spells a NUL");
    }
    doc = jparse(text, len, jerr, sizeof(jerr));
    if (doc == NULL) {
        return refuse(err, errsz, "not JSON: %s", jerr);
    }
    root = jroot(doc);
    if (!jis_obj(root)) {
        refuse(err, errsz, "the manifest is not an object");
        goto out;
    }
    if (!keys_known(root, TOP_KEYS, sizeof(TOP_KEYS) / sizeof(TOP_KEYS[0]), &bad)) {
        refuse(err, errsz, "the unknown key \"%s\"", bad);
        goto out;
    }
    if (jstr(jobj_get(root, "schema"), &s) != 0 || strcmp(s, PLUGIN_MANIFEST_SCHEMA) != 0) {
        refuse(err, errsz, "the schema is not %s", PLUGIN_MANIFEST_SCHEMA);
        goto out;
    }
    if (jstr(jobj_get(root, "id"), &s) != 0 || !word_ok(s, 2, PLUGIN_ID_MAX, '-')) {
        refuse(err, errsz, "the id is not [a-z][a-z0-9-]{1,23}");
        goto out;
    }
    if (strcmp(s, dir_id) != 0) {
        refuse(err, errsz, "its id is not the package's name \"%s\"", dir_id);
        goto out;
    }
    (void)copy_bounded(out->id, sizeof(out->id), s);

    /* name: shown on the page; the id when the manifest gives none. */
    v = jobj_get(root, "name");
    if (jis_str(v)) {
        (void)jstr(v, &s);
        if (!text_ok(s, 1, PLUGIN_LABEL_MAX)) {
            refuse(err, errsz, "the name is not text of %d bytes", PLUGIN_LABEL_MAX);
            goto out;
        }
    } else if (v != NULL && !jis_null(v)) {
        refuse(err, errsz, "the name is not a string");
        goto out;
    } else {
        s = out->id;
    }
    (void)copy_bounded(out->name, sizeof(out->name), s);

    if (jstr(jobj_get(root, "version"), &s) != 0 || !version_ok(s)) {
        refuse(err, errsz, "the version is not [0-9A-Za-z.-]{1,16}");
        goto out;
    }
    (void)copy_bounded(out->version, sizeof(out->version), s);
    if (jstr(jobj_get(root, "entry"), &s) != 0 || !plugin_lua_name_ok(s)) {
        refuse(err, errsz, "the entry is not a Lua file's name, [A-Za-z0-9_-]{1,32}.lua");
        goto out;
    }
    (void)copy_bounded(out->entry, sizeof(out->entry), s);

    /* The links: the first one the image has when the manifest names none. */
    v = jobj_get(root, "links");
    if (v != NULL && !jis_null(v)) {
        if (!jis_arr(v) || jarr_len(v) == 0) {
            refuse(err, errsz, "links is not a list with at least one link");
            goto out;
        }
        for (size_t i = 0; i < jarr_len(v); i++) {
            size_t j;

            if (jstr(jarr_at(v, i), &s) != 0) {
                refuse(err, errsz, "links has an entry that is not a link's name");
                goto out;
            }
            for (j = 0; j < nlinks && strcmp(links[j], s) != 0; j++) {
                ;
            }
            if (j == nlinks) {
                refuse(err, errsz, "it runs on \"%s\", a link this image does not have", s);
                goto out;
            }
            if (out->nlinks == PLUGIN_LINKS_MAX) {
                refuse(err, errsz, "it runs on more than %d links", PLUGIN_LINKS_MAX);
                goto out;
            }
            (void)copy_bounded(out->links[out->nlinks], sizeof(out->links[0]), s);
            out->nlinks++;
        }
    } else {
        if (nlinks == 0) {
            refuse(err, errsz, "the image has no link for a plugin to run on");
            goto out;
        }
        (void)copy_bounded(out->links[0], sizeof(out->links[0]), links[0]);
        out->nlinks = 1;
    }

    v = jobj_get(root, "capabilities");
    if (v != NULL && !jis_null(v)) {
        if (!jis_obj(v) || !keys_known(v, CAP_KEYS, 2, &bad)) {
            refuse(err, errsz, "capabilities is not an object of http and eap (\"%s\")",
                   bad != NULL ? bad : "");
            goto out;
        }
        for (size_t j = 0; j < 2; j++) {
            struct jval *c = jobj_get(v, CAP_KEYS[j]);
            int on = 0;

            if (c == NULL || jis_null(c)) {
                continue;
            }
            if (!jis_bool(c)) {
                refuse(err, errsz, "capabilities.%s is not true or false", CAP_KEYS[j]);
                goto out;
            }
            (void)jbool(c, &on);
            if (on) {
                if ((caps & CAP_BITS[j]) == 0) {
                    refuse(err, errsz, "it asks for the %s capability, which this image does not have",
                           CAP_KEYS[j]);
                    goto out;
                }
                out->caps |= CAP_BITS[j];
            }
        }
    }
    v = jobj_get(root, "tls_unsynced");
    if (v != NULL && !jis_null(v)) {
        if (!jis_bool(v)) {
            refuse(err, errsz, "tls_unsynced is not true or false");
            goto out;
        }
        (void)jbool(v, &out->tls_unsynced);
    }

    v = jobj_get(root, "fields");
    if (v != NULL && !jis_null(v)) {
        if (!jis_arr(v)) {
            refuse(err, errsz, "fields is not a list");
            goto out;
        }
        if (jarr_len(v) > PLUGIN_FIELDS_MAX) {
            refuse(err, errsz, "more than %d fields", PLUGIN_FIELDS_MAX);
            goto out;
        }
        for (size_t i = 0; i < jarr_len(v); i++) {
            if (parse_field(jarr_at(v, i), out->fields, i, &out->fields[i], err, errsz) != 0) {
                goto out;
            }
            out->nfields++;
        }
    }
    rc = 0;
out:
    jdoc_free(doc);
    return rc;
}

int plugin_manifest_runs_on(const struct plugin_manifest *m, const char *link)
{
    if (m == NULL || link == NULL) {
        return 0;
    }
    for (size_t i = 0; i < m->nlinks; i++) {
        if (strcmp(m->links[i], link) == 0) {
            return 1;
        }
    }
    return 0;
}

const struct plugin_field *plugin_manifest_field(const struct plugin_manifest *m, const char *key)
{
    if (m == NULL || key == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < m->nfields; i++) {
        if (strcmp(m->fields[i].key, key) == 0) {
            return &m->fields[i];
        }
    }
    return NULL;
}

/* ---- settings ------------------------------------------------------------ */

/* One value for one field, by the field's type. */
static int value_ok(const struct plugin_field *f, const struct jval *v, char *err, size_t errsz)
{
    const char *s;
    long long n;

    switch (f->type) {
    case PFT_STRING:
        if (!jis_str(v) || jstr(v, &s) != 0 || !text_ok(s, 1, PLUGIN_TEXT_MAX)) {
            return refuse(err, errsz, "\"%s\" is not a string of 1 to %d bytes", f->key,
                          PLUGIN_TEXT_MAX);
        }
        return 0;
    case PFT_INTEGER:
        if (get_int(v, &n) != 0 || n < f->min || n > f->max) {
            return refuse(err, errsz, "\"%s\" is not a whole number from %lld to %lld", f->key,
                          f->min, f->max);
        }
        return 0;
    case PFT_BOOLEAN:
        if (!jis_bool(v)) {
            return refuse(err, errsz, "\"%s\" is not true or false", f->key);
        }
        return 0;
    case PFT_ENUM:
        if (!jis_str(v) || jstr(v, &s) != 0) {
            return refuse(err, errsz, "\"%s\" is not one of its values", f->key);
        }
        for (size_t i = 0; i < f->nvalues; i++) {
            if (strcmp(f->values[i], s) == 0) {
                return 0;
            }
        }
        return refuse(err, errsz, "\"%s\" is not one of its values", f->key);
    default:
        return refuse(err, errsz, "\"%s\" is a %s and takes no value in a document", f->key,
                      type_name(f->type));
    }
}

int plugin_settings_check(const struct plugin_manifest *m, const struct jval *settings,
                          char *err, size_t errsz)
{
    size_t n = 0;

    if (settings != NULL) {
        if (!jis_obj(settings)) {
            return refuse(err, errsz, "settings is not an object");
        }
        n = jobj_len(settings);
    }
    for (size_t i = 0; i < n; i++) {
        const char *k = jobj_key(settings, i);
        struct jval *v = jobj_val(settings, i);
        const struct plugin_field *f = plugin_manifest_field(m, k);

        if (k == NULL) {
            continue;
        }
        if (f == NULL) {
            return refuse(err, errsz, "settings has \"%s\", which the manifest does not declare", k);
        }
        if (f->type == PFT_PASSWORD) {
            return refuse(err, errsz,
                          "settings has \"%s\": a password is never in the document, only in "
                          "its file", k);
        }
        if (value_ok(f, v, err, errsz) != 0) {
            return -1;
        }
    }
    for (size_t i = 0; i < m->nfields; i++) {
        const struct plugin_field *f = &m->fields[i];

        if (f->required && !f->has_default && f->type != PFT_PASSWORD &&
            (settings == NULL || jobj_get(settings, f->key) == NULL)) {
            return refuse(err, errsz, "\"%s\" is required and has no default", f->key);
        }
    }
    return 0;
}

int plugin_secrets_check(const struct plugin_manifest *m, const struct jval *secrets,
                         int (*have_file)(void *ctx, const char *key), void *ctx, char *err,
                         size_t errsz)
{
    size_t n = 0;

    if (secrets != NULL) {
        if (!jis_obj(secrets)) {
            return refuse(err, errsz, "the secrets are not an object");
        }
        n = jobj_len(secrets);
    }
    /* What is sent: one declared password field per key, and a value a secret
     * file could hold. The caller writes the files after this; nothing here
     * knows a path. */
    for (size_t i = 0; i < n; i++) {
        const char *k = jobj_key(secrets, i);
        const struct jval *v = jobj_val(secrets, i);
        const struct plugin_field *f = k != NULL ? plugin_manifest_field(m, k) : NULL;
        const char *s = NULL;

        if (k == NULL) {
            continue;
        }
        if (f == NULL) {
            return refuse(err, errsz, "the secrets have \"%s\", which the manifest does not declare",
                          k);
        }
        if (f->type != PFT_PASSWORD) {
            return refuse(err, errsz, "\"%s\" is not a password: its value belongs in the document",
                          k);
        }
        if (!jis_str(v) || jstr(v, &s) != 0) {
            return refuse(err, errsz, "the secret \"%s\" is not a string", k);
        }
        if (plugin_value_check(f, s, err, errsz) != 0) {
            return -1;
        }
    }
    /* And what a run will need: a required password is sent here, or is in
     * its file already. */
    for (size_t i = 0; i < m->nfields; i++) {
        const struct plugin_field *f = &m->fields[i];

        if (f->type == PFT_PASSWORD && f->required &&
            (secrets == NULL || jobj_get(secrets, f->key) == NULL) &&
            (have_file == NULL || !have_file(ctx, f->key))) {
            return refuse(err, errsz, "\"%s\" is required and is not set", f->key);
        }
    }
    return 0;
}

int plugin_value_check(const struct plugin_field *f, const char *value, char *err, size_t errsz)
{
    if (f->type == PFT_PASSWORD) {
        if (strlen(value) < PLUGIN_PASSWORD_MIN) {
            return refuse(err, errsz, "the password for \"%s\" is under %d bytes", f->key,
                          PLUGIN_PASSWORD_MIN);
        }
        if (!text_ok(value, PLUGIN_PASSWORD_MIN, PLUGIN_TEXT_MAX)) {
            return refuse(err, errsz,
                          "the password for \"%s\" has a control character, is not UTF-8, or is "
                          "over %d bytes", f->key, PLUGIN_TEXT_MAX);
        }
        return 0;
    }
    if (f->type == PFT_STRING) {
        if (!text_ok(value, 1, PLUGIN_TEXT_MAX)) {
            return refuse(err, errsz, "the value for \"%s\" is not a string of 1 to %d bytes",
                          f->key, PLUGIN_TEXT_MAX);
        }
        return 0;
    }
    return refuse(err, errsz, "\"%s\" is a %s and takes no text", f->key, type_name(f->type));
}
