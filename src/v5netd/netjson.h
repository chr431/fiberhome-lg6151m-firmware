/* netjson - minimal JSON DOM + writer for V5 network services.
 *
 * Why a local parser: V5 targets musl static binaries with no third-party
 * runtime dependencies, and every network config surface is small JSON.
 * Original code, MIT.
 */
#ifndef NETJSON_H
#define NETJSON_H

#include <stddef.h>

enum jtype { JNULL = 0, JBOOL, JNUM, JSTR, JARR, JOBJ };

struct jval;

struct jdoc {
    struct jval *root;
    void *arena;
};

/* Parse |text|. Returns NULL and fills |err| ("line N col M: msg") on error. */
struct jdoc *jparse(const char *text, size_t len, char *err, size_t errsz);
struct jdoc *jparse_file(const char *path, char *err, size_t errsz);
void jdoc_free(struct jdoc *doc);
struct jval *jroot(const struct jdoc *doc);

/* Type inspection. */
int jis_null(const struct jval *v);
int jis_bool(const struct jval *v);
int jis_num(const struct jval *v);
int jis_str(const struct jval *v);
int jis_arr(const struct jval *v);
int jis_obj(const struct jval *v);
/* A number the text wrote without a fraction or an exponent. */
int jis_int(const struct jval *v);

/* Scalar extraction. Return 0 on success, -1 on type mismatch. */
int jstr(const struct jval *v, const char **out);
int jint(const struct jval *v, long long *out);
int jbool(const struct jval *v, int *out);
int jdbl(const struct jval *v, double *out);

/* Array access. */
size_t jarr_len(const struct jval *v);
struct jval *jarr_at(const struct jval *v, size_t i);

/* Object access. */
size_t jobj_len(const struct jval *v);
const char *jobj_key(const struct jval *v, size_t i);
struct jval *jobj_val(const struct jval *v, size_t i);
struct jval *jobj_get(const struct jval *v, const char *key);

/* Typed object getters; defaults used when the key is absent or mistyped. */
const char *jobj_str(const struct jval *v, const char *key, const char *def);
long long jobj_int(const struct jval *v, const char *key, long long def);
int jobj_bool(const struct jval *v, const char *key, int def);
struct jval *jobj_obj(const struct jval *v, const char *key);
struct jval *jobj_arr(const struct jval *v, const char *key);

/* ---- Writer ---------------------------------------------------------- */
#define JBUF_DEPTH 24

struct jbuf {
    char *buf;
    size_t len;
    size_t cap;
    int err;
    int depth;
    int first[JBUF_DEPTH];
    int is_array[JBUF_DEPTH];
};

void jb_init(struct jbuf *b);
void jb_free(struct jbuf *b);
void jb_reset(struct jbuf *b);
const char *jb_cstr(const struct jbuf *b);

int jb_lit(struct jbuf *b, const char *text);          /* raw, caller-escaped */
int jb_raw(struct jbuf *b, const char *text, size_t n);
int jb_str(struct jbuf *b, const char *text);          /* quoted + escaped */
int jb_int(struct jbuf *b, long long v);
int jb_uint(struct jbuf *b, unsigned long long v);
int jb_dbl(struct jbuf *b, double v);
int jb_bool(struct jbuf *b, int v);
int jb_null(struct jbuf *b);
/* A parsed value, written back in this writer's own text. */
int jb_val(struct jbuf *b, const struct jval *v);

int jb_obj(struct jbuf *b);
int jb_obj_end(struct jbuf *b);
int jb_arr(struct jbuf *b);
int jb_arr_end(struct jbuf *b);
int jb_key(struct jbuf *b, const char *key);           /* "key": */
/* Compatibility no-op: separators are inserted automatically by jb_* now. */
int jb_comma(struct jbuf *b);

/* Convenience pairs: jb_kv_str(b, "name", "eth0") writes "name":"eth0". */
int jb_kv_str(struct jbuf *b, const char *key, const char *val);
int jb_kv_int(struct jbuf *b, const char *key, long long val);
int jb_kv_bool(struct jbuf *b, const char *key, int val);
int jb_kv_null(struct jbuf *b, const char *key);

#endif /* NETJSON_H */
