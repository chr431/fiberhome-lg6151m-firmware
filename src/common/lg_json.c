/* lg_json - small JSON writer/parser for V5 services. Original code, MIT. */
#define _GNU_SOURCE
#include "lg_json.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ buffer */

void lg_buf_init(struct lg_buf *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->failed = 0;
}

void lg_buf_free(struct lg_buf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->failed = 0;
}

int lg_buf_reserve(struct lg_buf *b, size_t extra)
{
    size_t cap;
    char *grown;

    if (b->failed) {
        return -1;
    }
    if (extra > (size_t)-1 - b->len - 2) {
        b->failed = 1;
        return -1;
    }
    if (b->len + extra + 1 <= b->cap) {
        return 0;
    }
    cap = b->cap == 0 ? 256 : b->cap;
    while (cap < b->len + extra + 1) {
        if (cap > ((size_t)-1) / 2) {
            b->failed = 1;
            return -1;
        }
        cap *= 2;
    }
    grown = realloc(b->data, cap);
    if (grown == NULL) {
        b->failed = 1;
        return -1;
    }
    b->data = grown;
    b->cap = cap;
    return 0;
}

int lg_buf_putc(struct lg_buf *b, char c)
{
    if (lg_buf_reserve(b, 1) != 0) {
        return -1;
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
    return 0;
}

int lg_buf_puts(struct lg_buf *b, const char *s)
{
    size_t n;

    if (s == NULL) {
        return -1;
    }
    n = strlen(s);
    if (lg_buf_reserve(b, n) != 0) {
        return -1;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

int lg_buf_putf(struct lg_buf *b, const char *fmt, ...)
{
    va_list ap;
    va_list copy;
    int need;

    va_start(ap, fmt);
    va_copy(copy, ap);
    need = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (need < 0) {
        va_end(ap);
        b->failed = 1;
        return -1;
    }
    if (lg_buf_reserve(b, (size_t)need) != 0) {
        va_end(ap);
        return -1;
    }
    (void)vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    b->len += (size_t)need;
    return 0;
}

int lg_buf_put_json_string(struct lg_buf *b, const char *s)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)(s == NULL ? "" : s);

    if (lg_buf_putc(b, '"') != 0) {
        return -1;
    }
    for (; *p != '\0'; p++) {
        switch (*p) {
        case '"':
            if (lg_buf_puts(b, "\\\"") != 0) {
                return -1;
            }
            break;
        case '\\':
            if (lg_buf_puts(b, "\\\\") != 0) {
                return -1;
            }
            break;
        case '\n':
            if (lg_buf_puts(b, "\\n") != 0) {
                return -1;
            }
            break;
        case '\r':
            if (lg_buf_puts(b, "\\r") != 0) {
                return -1;
            }
            break;
        case '\t':
            if (lg_buf_puts(b, "\\t") != 0) {
                return -1;
            }
            break;
        default:
            if (*p < 0x20) {
                char esc[7] = { '\\', 'u', '0', '0', hex[*p >> 4], hex[*p & 0x0f], '\0' };
                if (lg_buf_puts(b, esc) != 0) {
                    return -1;
                }
            } else if (lg_buf_putc(b, (char)*p) != 0) {
                return -1;
            }
            break;
        }
    }
    return lg_buf_putc(b, '"');
}

int lg_buf_put_json_int(struct lg_buf *b, long long v)
{
    return lg_buf_putf(b, "%lld", v);
}

const char *lg_buf_cstr(const struct lg_buf *b)
{
    return b->data == NULL ? "" : b->data;
}

/* ------------------------------------------------------------------ parser */

struct parser {
    const char *p;
    const char *start;
    int depth;
    int failed;
    char *err;
    size_t errsz;
};

static void p_error(struct parser *ps, const char *msg)
{
    if (ps->failed) {
        return;
    }
    ps->failed = 1;
    if (ps->err != NULL && ps->errsz > 0) {
        snprintf(ps->err, ps->errsz, "%s at offset %ld", msg, (long)(ps->p - ps->start));
    }
}

static void skip_ws(struct parser *ps)
{
    while (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r') {
        ps->p++;
    }
}

static struct lg_json *parse_value(struct parser *ps);

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static char *parse_raw_string(struct parser *ps, size_t *len_out)
{
    struct lg_buf b;
    char *out;

    if (*ps->p != '"') {
        p_error(ps, "expected string");
        return NULL;
    }
    ps->p++;
    lg_buf_init(&b);
    while (*ps->p != '\0') {
        unsigned char c = (unsigned char)*ps->p;
        if (c == '"') {
            ps->p++;
            *len_out = b.len;
            if (b.data == NULL) {
                out = strdup("");
                if (out == NULL) {
                    p_error(ps, "out of memory");
                }
                return out;
            }
            out = b.data;
            return out;
        }
        if (c == '\\') {
            ps->p++;
            switch (*ps->p) {
            case '"': c = '"'; ps->p++; break;
            case '\\': c = '\\'; ps->p++; break;
            case '/': c = '/'; ps->p++; break;
            case 'b': c = '\b'; ps->p++; break;
            case 'f': c = '\f'; ps->p++; break;
            case 'n': c = '\n'; ps->p++; break;
            case 'r': c = '\r'; ps->p++; break;
            case 't': c = '\t'; ps->p++; break;
            case 'u': {
                unsigned cp = 0;
                ps->p++;
                for (int i = 0; i < 4; i++) {
                    int h = hex_val(*ps->p);
                    if (h < 0) {
                        p_error(ps, "bad unicode escape");
                        lg_buf_free(&b);
                        return NULL;
                    }
                    cp = (cp << 4) | (unsigned)h;
                    ps->p++;
                }
                if (cp < 0x80) {
                    if (lg_buf_putc(&b, (char)cp) != 0) {
                        p_error(ps, "out of memory");
                        lg_buf_free(&b);
                        return NULL;
                    }
                } else if (cp < 0x800) {
                    if (lg_buf_putc(&b, (char)(0xc0 | (cp >> 6))) != 0 ||
                        lg_buf_putc(&b, (char)(0x80 | (cp & 0x3f))) != 0) {
                        p_error(ps, "out of memory");
                        lg_buf_free(&b);
                        return NULL;
                    }
                } else {
                    if (lg_buf_putc(&b, (char)(0xe0 | (cp >> 12))) != 0 ||
                        lg_buf_putc(&b, (char)(0x80 | ((cp >> 6) & 0x3f))) != 0 ||
                        lg_buf_putc(&b, (char)(0x80 | (cp & 0x3f))) != 0) {
                        p_error(ps, "out of memory");
                        lg_buf_free(&b);
                        return NULL;
                    }
                }
                continue;
            }
            default:
                p_error(ps, "bad escape");
                lg_buf_free(&b);
                return NULL;
            }
        } else {
            ps->p++;
        }
        if (lg_buf_putc(&b, (char)c) != 0) {
            p_error(ps, "out of memory");
            lg_buf_free(&b);
            return NULL;
        }
    }
    p_error(ps, "unterminated string");
    lg_buf_free(&b);
    return NULL;
}

static struct lg_json *node_new(enum lg_json_type type)
{
    struct lg_json *j = calloc(1, sizeof(*j));
    if (j != NULL) {
        j->type = type;
    }
    return j;
}

static struct lg_json *parse_object(struct parser *ps)
{
    struct lg_json *obj = node_new(LG_JSON_OBJ);
    size_t cap = 0;

    if (obj == NULL) {
        p_error(ps, "out of memory");
        return NULL;
    }
    ps->p++; /* '{' */
    skip_ws(ps);
    if (*ps->p == '}') {
        ps->p++;
        return obj;
    }
    for (;;) {
        char *key;
        size_t klen = 0;
        struct lg_json *val;
        struct lg_json **grown_vals;
        char **grown_keys;

        skip_ws(ps);
        key = parse_raw_string(ps, &klen);
        if (key == NULL) {
            lg_json_free(obj);
            return NULL;
        }
        skip_ws(ps);
        if (*ps->p != ':') {
            p_error(ps, "expected ':'");
            free(key);
            lg_json_free(obj);
            return NULL;
        }
        ps->p++;
        val = parse_value(ps);
        if (val == NULL) {
            free(key);
            lg_json_free(obj);
            return NULL;
        }
        if (obj->count == cap) {
            size_t new_cap = cap == 0 ? 8 : cap * 2;
            grown_vals = realloc(obj->values, new_cap * sizeof(*obj->values));
            if (grown_vals == NULL) {
                free(key);
                lg_json_free(val);
                p_error(ps, "out of memory");
                lg_json_free(obj);
                return NULL;
            }
            obj->values = grown_vals;
            grown_keys = realloc(obj->keys, new_cap * sizeof(*obj->keys));
            if (grown_keys == NULL) {
                free(key);
                lg_json_free(val);
                p_error(ps, "out of memory");
                lg_json_free(obj);
                return NULL;
            }
            obj->keys = grown_keys;
            cap = new_cap;
        }
        obj->keys[obj->count] = key;
        obj->values[obj->count] = val;
        obj->count++;
        skip_ws(ps);
        if (*ps->p == ',') {
            ps->p++;
            continue;
        }
        if (*ps->p == '}') {
            ps->p++;
            return obj;
        }
        p_error(ps, "expected ',' or '}'");
        lg_json_free(obj);
        return NULL;
    }
}

static struct lg_json *parse_array(struct parser *ps)
{
    struct lg_json *arr = node_new(LG_JSON_ARR);
    size_t cap = 0;

    if (arr == NULL) {
        p_error(ps, "out of memory");
        return NULL;
    }
    ps->p++; /* '[' */
    skip_ws(ps);
    if (*ps->p == ']') {
        ps->p++;
        return arr;
    }
    for (;;) {
        struct lg_json *val = parse_value(ps);
        struct lg_json **grown;
        if (val == NULL) {
            lg_json_free(arr);
            return NULL;
        }
        if (arr->count == cap) {
            size_t new_cap = cap == 0 ? 8 : cap * 2;
            grown = realloc(arr->values, new_cap * sizeof(*arr->values));
            if (grown == NULL) {
                lg_json_free(val);
                p_error(ps, "out of memory");
                lg_json_free(arr);
                return NULL;
            }
            arr->values = grown;
            cap = new_cap;
        }
        arr->values[arr->count++] = val;
        skip_ws(ps);
        if (*ps->p == ',') {
            ps->p++;
            continue;
        }
        if (*ps->p == ']') {
            ps->p++;
            return arr;
        }
        p_error(ps, "expected ',' or ']'");
        lg_json_free(arr);
        return NULL;
    }
}

/* strtod accepts far more than JSON does - hex floats (0x10), inf, nan,
 * a trailing '.' - and a control POST can reach this parser with any of
 * them inside a document (audit A23). The consumed span is re-checked
 * against the JSON number grammar: -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)? */
static int json_number_span_ok(const char *p, const char *end)
{
    const char *s = p;

    if (s < end && *s == '-') {
        s++;
    }
    if (s == end || !(*s >= '0' && *s <= '9')) {
        return 0;
    }
    if (*s == '0') {
        s++;
    } else {
        while (s < end && *s >= '0' && *s <= '9') {
            s++;
        }
    }
    if (s < end && *s == '.') {
        s++;
        if (s == end || !(*s >= '0' && *s <= '9')) {
            return 0;
        }
        while (s < end && *s >= '0' && *s <= '9') {
            s++;
        }
    }
    if (s < end && (*s == 'e' || *s == 'E')) {
        s++;
        if (s < end && (*s == '+' || *s == '-')) {
            s++;
        }
        if (s == end || !(*s >= '0' && *s <= '9')) {
            return 0;
        }
        while (s < end && *s >= '0' && *s <= '9') {
            s++;
        }
    }
    return s == end;
}

static struct lg_json *parse_number(struct parser *ps)
{
    char *end = NULL;
    double value;
    struct lg_json *j;

    errno = 0;
    value = strtod(ps->p, &end);
    if (end == ps->p || errno == ERANGE) {
        p_error(ps, "bad number");
        return NULL;
    }
    if (!json_number_span_ok(ps->p, end)) {
        p_error(ps, "bad number");
        return NULL;
    }
    j = node_new(LG_JSON_NUM);
    if (j == NULL) {
        p_error(ps, "out of memory");
        return NULL;
    }
    j->num = value;
    ps->p = end;
    return j;
}

static struct lg_json *parse_value(struct parser *ps)
{
    struct lg_json *j;

    if (ps->depth >= 24) {
        p_error(ps, "nesting too deep");
        return NULL;
    }
    skip_ws(ps);
    switch (*ps->p) {
    case '{':
        ps->depth++;
        j = parse_object(ps);
        ps->depth--;
        return j;
    case '[':
        ps->depth++;
        j = parse_array(ps);
        ps->depth--;
        return j;
    case '"': {
        size_t len = 0;
        char *s = parse_raw_string(ps, &len);
        (void)len;
        if (s == NULL) {
            return NULL;
        }
        j = node_new(LG_JSON_STR);
        if (j == NULL) {
            free(s);
            p_error(ps, "out of memory");
            return NULL;
        }
        j->str = s;
        return j;
    }
    case 't':
        if (strncmp(ps->p, "true", 4) == 0) {
            ps->p += 4;
            j = node_new(LG_JSON_BOOL);
            if (j != NULL) {
                j->boolean = 1;
            }
            return j;
        }
        p_error(ps, "bad literal");
        return NULL;
    case 'f':
        if (strncmp(ps->p, "false", 5) == 0) {
            ps->p += 5;
            return node_new(LG_JSON_BOOL);
        }
        p_error(ps, "bad literal");
        return NULL;
    case 'n':
        if (strncmp(ps->p, "null", 4) == 0) {
            ps->p += 4;
            return node_new(LG_JSON_NULL);
        }
        p_error(ps, "bad literal");
        return NULL;
    case '\0':
        p_error(ps, "unexpected end");
        return NULL;
    default:
        return parse_number(ps);
    }
}

struct lg_json *lg_json_parse(const char *text, char *err, size_t errsz)
{
    struct parser ps;
    struct lg_json *j;

    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    if (text == NULL) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "null input");
        }
        return NULL;
    }
    ps.p = text;
    ps.start = text;
    ps.depth = 0;
    ps.failed = 0;
    ps.err = err;
    ps.errsz = errsz;
    j = parse_value(&ps);
    if (j == NULL) {
        return NULL;
    }
    skip_ws(&ps);
    if (*ps.p != '\0') {
        p_error(&ps, "trailing data");
        lg_json_free(j);
        return NULL;
    }
    return j;
}

void lg_json_free(struct lg_json *j)
{
    if (j == NULL) {
        return;
    }
    for (size_t i = 0; i < j->count; i++) {
        if (j->keys != NULL) {
            free(j->keys[i]);
        }
        if (j->values != NULL) {
            lg_json_free(j->values[i]);
        }
    }
    free(j->keys);
    free(j->values);
    free(j->str);
    free(j);
}

/* ---------------------------------------------------------------- accessors */

const struct lg_json *lg_json_obj_get(const struct lg_json *obj, const char *key)
{
    if (obj == NULL || obj->type != LG_JSON_OBJ || key == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < obj->count; i++) {
        if (strcmp(obj->keys[i], key) == 0) {
            return obj->values[i];
        }
    }
    return NULL;
}

const struct lg_json *lg_json_obj_get_path(const struct lg_json *obj, const char *dotted)
{
    const struct lg_json *cur = obj;
    const char *p = dotted;

    if (dotted == NULL || *dotted == '\0') {
        return NULL;
    }
    while (cur != NULL && p != NULL && *p != '\0') {
        char seg[96];
        const char *dot = strchr(p, '.');
        size_t n = dot == NULL ? strlen(p) : (size_t)(dot - p);
        if (n == 0 || n >= sizeof(seg)) {
            return NULL;
        }
        memcpy(seg, p, n);
        seg[n] = '\0';
        cur = lg_json_obj_get(cur, seg);
        p = dot == NULL ? NULL : dot + 1;
    }
    return cur;
}

const char *lg_json_get_str(const struct lg_json *obj, const char *key, const char *dflt)
{
    const struct lg_json *v = lg_json_obj_get(obj, key);
    if (v == NULL || v->type != LG_JSON_STR) {
        return dflt;
    }
    return v->str;
}

long long lg_json_get_int(const struct lg_json *obj, const char *key, long long dflt)
{
    const struct lg_json *v = lg_json_obj_get(obj, key);
    if (v == NULL || v->type != LG_JSON_NUM) {
        return dflt;
    }
    return (long long)v->num;
}

int lg_json_get_bool(const struct lg_json *obj, const char *key, int dflt)
{
    const struct lg_json *v = lg_json_obj_get(obj, key);
    if (v == NULL || v->type != LG_JSON_BOOL) {
        return dflt;
    }
    return v->boolean;
}

const char *lg_json_str(const struct lg_json *j)
{
    if (j == NULL || j->type != LG_JSON_STR) {
        return NULL;
    }
    return j->str;
}

long long lg_json_int(const struct lg_json *j, long long dflt)
{
    if (j == NULL || j->type != LG_JSON_NUM) {
        return dflt;
    }
    return (long long)j->num;
}

size_t lg_json_len(const struct lg_json *j)
{
    return j == NULL ? 0 : j->count;
}

const struct lg_json *lg_json_at(const struct lg_json *j, size_t i)
{
    if (j == NULL || i >= j->count) {
        return NULL;
    }
    return j->values[i];
}

const char *lg_json_key_at(const struct lg_json *j, size_t i)
{
    if (j == NULL || j->type != LG_JSON_OBJ || j->keys == NULL || i >= j->count) {
        return NULL;
    }
    return j->keys[i];
}

int lg_json_serialize(const struct lg_json *j, struct lg_buf *out)
{
    if (j == NULL) {
        return lg_buf_puts(out, "null");
    }
    switch (j->type) {
    case LG_JSON_NULL:
        return lg_buf_puts(out, "null");
    case LG_JSON_BOOL:
        return lg_buf_puts(out, j->boolean ? "true" : "false");
    case LG_JSON_NUM: {
        if (j->num > -1.0e15 && j->num < 1.0e15) {
            long long whole = (long long)j->num;
            if ((double)whole == j->num) {
                return lg_buf_put_json_int(out, whole);
            }
        }
        return lg_buf_putf(out, "%.17g", j->num);
    }
    case LG_JSON_STR:
        return lg_buf_put_json_string(out, j->str == NULL ? "" : j->str);
    case LG_JSON_ARR:
        if (lg_buf_putc(out, '[') != 0) {
            return -1;
        }
        for (size_t i = 0; i < j->count; i++) {
            if (i > 0 && lg_buf_putc(out, ',') != 0) {
                return -1;
            }
            if (lg_json_serialize(j->values[i], out) != 0) {
                return -1;
            }
        }
        return lg_buf_putc(out, ']');
    case LG_JSON_OBJ:
        if (lg_buf_putc(out, '{') != 0) {
            return -1;
        }
        for (size_t i = 0; i < j->count; i++) {
            if (i > 0 && lg_buf_putc(out, ',') != 0) {
                return -1;
            }
            if (lg_buf_put_json_string(out, j->keys[i]) != 0 ||
                lg_buf_putc(out, ':') != 0 ||
                lg_json_serialize(j->values[i], out) != 0) {
                return -1;
            }
        }
        return lg_buf_putc(out, '}');
    default:
        return -1;
    }
}

/* ------------------------------------------------------------- constructors */

struct lg_json *lg_json_new_obj(void)
{
    return node_new(LG_JSON_OBJ);
}

struct lg_json *lg_json_new_str(const char *s)
{
    struct lg_json *j = node_new(LG_JSON_STR);
    if (j == NULL) {
        return NULL;
    }
    j->str = strdup(s == NULL ? "" : s);
    if (j->str == NULL) {
        free(j);
        return NULL;
    }
    return j;
}

struct lg_json *lg_json_new_int(long long v)
{
    struct lg_json *j = node_new(LG_JSON_NUM);
    if (j != NULL) {
        j->num = (double)v;
    }
    return j;
}

struct lg_json *lg_json_new_bool(int v)
{
    struct lg_json *j = node_new(LG_JSON_BOOL);
    if (j != NULL) {
        j->boolean = v ? 1 : 0;
    }
    return j;
}

int lg_json_obj_set(struct lg_json *obj, const char *key, struct lg_json *val)
{
    struct lg_json **grown;

    if (obj == NULL || obj->type != LG_JSON_OBJ || key == NULL || val == NULL) {
        return -1;
    }
    for (size_t i = 0; i < obj->count; i++) {
        if (strcmp(obj->keys[i], key) == 0) {
            lg_json_free(obj->values[i]);
            obj->values[i] = val;
            return 0;
        }
    }
    grown = realloc(obj->values, (obj->count + 1) * sizeof(*obj->values));
    if (grown == NULL) {
        return -1;
    }
    obj->values = grown;
    {
        char **grown_keys = realloc(obj->keys, (obj->count + 1) * sizeof(*obj->keys));
        if (grown_keys == NULL) {
            return -1;
        }
        obj->keys = grown_keys;
    }
    obj->keys[obj->count] = strdup(key);
    if (obj->keys[obj->count] == NULL) {
        return -1;
    }
    obj->values[obj->count] = val;
    obj->count++;
    return 0;
}

int lg_json_obj_del(struct lg_json *obj, const char *key)
{
    if (obj == NULL || obj->type != LG_JSON_OBJ || key == NULL) {
        return -1;
    }
    for (size_t i = 0; i < obj->count; i++) {
        if (strcmp(obj->keys[i], key) != 0) {
            continue;
        }
        free(obj->keys[i]);
        lg_json_free(obj->values[i]);
        for (size_t k = i + 1; k < obj->count; k++) {
            obj->keys[k - 1] = obj->keys[k];
            obj->values[k - 1] = obj->values[k];
        }
        obj->count--;
        return 0;
    }
    return -1;
}
