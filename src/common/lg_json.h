/* lg_json - small JSON writer/parser for V5 services. Original code, MIT.
 *
 * Scope: bounded, single-threaded, no locale dependence, no floating point
 * output surprises for integers. Not a general purpose JSON library.
 */
#ifndef LG_JSON_H
#define LG_JSON_H

#include <stddef.h>

/* Growable byte buffer used for all serialization. */
struct lg_buf {
    char *data;
    size_t len;
    size_t cap;
    int failed;
};

void lg_buf_init(struct lg_buf *b);
void lg_buf_free(struct lg_buf *b);
int lg_buf_reserve(struct lg_buf *b, size_t extra);
int lg_buf_putc(struct lg_buf *b, char c);
int lg_buf_puts(struct lg_buf *b, const char *s);
int lg_buf_putf(struct lg_buf *b, const char *fmt, ...);
int lg_buf_put_json_string(struct lg_buf *b, const char *s);
int lg_buf_put_json_int(struct lg_buf *b, long long v);
const char *lg_buf_cstr(const struct lg_buf *b);

enum lg_json_type {
    LG_JSON_NULL = 0,
    LG_JSON_BOOL,
    LG_JSON_NUM,
    LG_JSON_STR,
    LG_JSON_ARR,
    LG_JSON_OBJ
};

struct lg_json {
    enum lg_json_type type;
    int boolean;
    double num;
    char *str;
    char **keys;              /* object keys, count entries */
    struct lg_json **values;  /* object values or array items */
    size_t count;
};

/* Parse a complete JSON document. Returns NULL and writes a short reason to
 * err on failure. Depth is bounded to 24; input is bounded by the caller. */
struct lg_json *lg_json_parse(const char *text, char *err, size_t errsz);
void lg_json_free(struct lg_json *j);

const struct lg_json *lg_json_obj_get(const struct lg_json *obj, const char *key);
const struct lg_json *lg_json_obj_get_path(const struct lg_json *obj, const char *dotted);
const char *lg_json_get_str(const struct lg_json *obj, const char *key, const char *dflt);
long long lg_json_get_int(const struct lg_json *obj, const char *key, long long dflt);
int lg_json_get_bool(const struct lg_json *obj, const char *key, int dflt);
const char *lg_json_str(const struct lg_json *j);
long long lg_json_int(const struct lg_json *j, long long dflt);
size_t lg_json_len(const struct lg_json *j);
const struct lg_json *lg_json_at(const struct lg_json *j, size_t i);
const char *lg_json_key_at(const struct lg_json *j, size_t i);
int lg_json_serialize(const struct lg_json *j, struct lg_buf *out);

/* Constructors for writers that build a document incrementally. */
struct lg_json *lg_json_new_obj(void);
struct lg_json *lg_json_new_str(const char *s);
struct lg_json *lg_json_new_int(long long v);
struct lg_json *lg_json_new_bool(int v);
int lg_json_obj_set(struct lg_json *obj, const char *key, struct lg_json *val);
int lg_json_obj_del(struct lg_json *obj, const char *key);

#endif
