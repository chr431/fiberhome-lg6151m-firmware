/* v5json - small JSON writer/parser for V5 services. Original code, MIT.
 *
 * Scope: bounded, single-threaded, no locale dependence, no floating point
 * output surprises for integers. Not a general purpose JSON library.
 */
#ifndef V5JSON_H
#define V5JSON_H

#include <stddef.h>

/* Growable byte buffer used for all serialization. */
struct v5_buf {
    char *data;
    size_t len;
    size_t cap;
    int failed;
};

void v5_buf_init(struct v5_buf *b);
void v5_buf_free(struct v5_buf *b);
int v5_buf_reserve(struct v5_buf *b, size_t extra);
int v5_buf_putc(struct v5_buf *b, char c);
int v5_buf_puts(struct v5_buf *b, const char *s);
int v5_buf_putf(struct v5_buf *b, const char *fmt, ...);
int v5_buf_put_json_string(struct v5_buf *b, const char *s);
int v5_buf_put_json_int(struct v5_buf *b, long long v);
const char *v5_buf_cstr(const struct v5_buf *b);

enum v5_json_type {
    V5_JSON_NULL = 0,
    V5_JSON_BOOL,
    V5_JSON_NUM,
    V5_JSON_STR,
    V5_JSON_ARR,
    V5_JSON_OBJ
};

struct v5_json {
    enum v5_json_type type;
    int boolean;
    double num;
    char *str;
    char **keys;              /* object keys, count entries */
    struct v5_json **values;  /* object values or array items */
    size_t count;
};

/* Parse a complete JSON document. Returns NULL and writes a short reason to
 * err on failure. Depth is bounded to 24; input is bounded by the caller. */
struct v5_json *v5_json_parse(const char *text, char *err, size_t errsz);
void v5_json_free(struct v5_json *j);

const struct v5_json *v5_json_obj_get(const struct v5_json *obj, const char *key);
const struct v5_json *v5_json_obj_get_path(const struct v5_json *obj, const char *dotted);
const char *v5_json_get_str(const struct v5_json *obj, const char *key, const char *dflt);
long long v5_json_get_int(const struct v5_json *obj, const char *key, long long dflt);
int v5_json_get_bool(const struct v5_json *obj, const char *key, int dflt);
const char *v5_json_str(const struct v5_json *j);
long long v5_json_int(const struct v5_json *j, long long dflt);
size_t v5_json_len(const struct v5_json *j);
const struct v5_json *v5_json_at(const struct v5_json *j, size_t i);
const char *v5_json_key_at(const struct v5_json *j, size_t i);
int v5_json_serialize(const struct v5_json *j, struct v5_buf *out);

/* Constructors for writers that build a document incrementally. */
struct v5_json *v5_json_new_obj(void);
struct v5_json *v5_json_new_str(const char *s);
struct v5_json *v5_json_new_int(long long v);
struct v5_json *v5_json_new_bool(int v);
int v5_json_obj_set(struct v5_json *obj, const char *key, struct v5_json *val);
int v5_json_obj_del(struct v5_json *obj, const char *key);

#endif
