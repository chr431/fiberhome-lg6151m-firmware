/* netjson - minimal JSON DOM + writer. Original code, MIT. */
#define _GNU_SOURCE
#include "netjson.h"

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JMAX_DEPTH 32

struct jval {
    enum jtype type;
    int b;                  /* JBOOL */
    long long i;            /* JNUM, integral */
    double d;               /* JNUM */
    int is_int;             /* JNUM: written/parsed as integer */
    char *s;                /* JSTR, NUL-terminated; JOBJ key storage */
    size_t slen;
    struct jval **items;    /* JARR elements / JOBJ values */
    char **keys;            /* JOBJ keys */
    size_t n;
    size_t cap;
    int line, col;
};

struct jalloc {
    struct jalloc *next;
};

struct arena {
    struct jalloc *head;
};

static void *arena_alloc(struct arena *a, size_t n)
{
    struct jalloc *p = calloc(1, sizeof(*p) + n);
    if (p == NULL) {
        return NULL;
    }
    p->next = a->head;
    a->head = p;
    return (void *)(p + 1);
}

struct parser {
    const char *p;
    const char *end;
    const char *start;
    struct arena *a;
    char *err;
    size_t errsz;
    int depth;
    int failed;
};

static void perr(struct parser *ps, const char *msg)
{
    int line = 1, col = 1;
    for (const char *q = ps->start; q < ps->p && q < ps->end; q++) {
        if (*q == '\n') {
            line++;
            col = 1;
        } else {
            col++;
        }
    }
    if (!ps->failed && ps->err != NULL && ps->errsz > 0) {
        snprintf(ps->err, ps->errsz, "line %d col %d: %s", line, col, msg);
    }
    ps->failed = 1;
}

static void skip_ws(struct parser *ps)
{
    while (ps->p < ps->end) {
        char c = *ps->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ps->p++;
        } else {
            break;
        }
    }
}

static struct jval *jnew(struct parser *ps, enum jtype t)
{
    struct jval *v;
    if ((t == JARR || t == JOBJ) && ++ps->depth > JMAX_DEPTH) {
        perr(ps, "nesting too deep");
        return NULL;
    }
    v = arena_alloc(ps->a, sizeof(*v));
    if (v == NULL) {
        perr(ps, "out of memory");
        return NULL;
    }
    v->type = t;
    return v;
}

static int push_item(struct parser *ps, struct jval *container, char *key, struct jval *item)
{
    if (container->n == container->cap) {
        size_t cap = container->cap ? container->cap * 2 : 8;
        struct jval **ni = arena_alloc(ps->a, cap * sizeof(*ni));
        char **nk = container->type == JOBJ ? arena_alloc(ps->a, cap * sizeof(*nk)) : NULL;
        if (ni == NULL || (container->type == JOBJ && nk == NULL)) {
            perr(ps, "out of memory");
            return -1;
        }
        if (container->items != NULL) {
            memcpy(ni, container->items, container->n * sizeof(*ni));
        }
        if (nk != NULL && container->keys != NULL) {
            memcpy(nk, container->keys, container->n * sizeof(*nk));
        }
        container->items = ni;
        if (nk != NULL) {
            container->keys = nk;
        }
        container->cap = cap;
    }
    container->items[container->n] = item;
    if (container->type == JOBJ) {
        container->keys[container->n] = key;
    }
    container->n++;
    return 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_hex4(struct parser *ps, unsigned *out)
{
    unsigned v = 0;
    if (ps->end - ps->p < 4) {
        perr(ps, "truncated \\u escape");
        return -1;
    }
    for (int i = 0; i < 4; i++) {
        int h = hexval(ps->p[i]);
        if (h < 0) {
            perr(ps, "bad \\u escape");
            return -1;
        }
        v = (v << 4) | (unsigned)h;
    }
    ps->p += 4;
    *out = v;
    return 0;
}

static int utf8_put(char *out, size_t cap, size_t *used, unsigned cp)
{
    if (cp < 0x80) {
        if (*used + 1 >= cap) return -1;
        out[(*used)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*used + 2 >= cap) return -1;
        out[(*used)++] = (char)(0xC0 | (cp >> 6));
        out[(*used)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        if (*used + 3 >= cap) return -1;
        out[(*used)++] = (char)(0xE0 | (cp >> 12));
        out[(*used)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*used)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        if (*used + 4 >= cap) return -1;
        out[(*used)++] = (char)(0xF0 | (cp >> 18));
        out[(*used)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*used)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*used)++] = (char)(0x80 | (cp & 0x3F));
    }
    return 0;
}

static struct jval *parse_value(struct parser *ps);

static struct jval *parse_string(struct parser *ps, char **text_out)
{
    struct jval *v;
    const char *start;
    size_t cap;
    char *out;
    size_t used = 0;

    if (ps->p >= ps->end || *ps->p != '"') {
        perr(ps, "expected string");
        return NULL;
    }
    ps->p++;
    start = ps->p;
    /* Upper bound: escape sequences never expand beyond source length. */
    cap = (size_t)(ps->end - start) + 8;
    out = arena_alloc(ps->a, cap);
    if (out == NULL) {
        perr(ps, "out of memory");
        return NULL;
    }
    while (ps->p < ps->end) {
        unsigned char c = (unsigned char)*ps->p;
        if (c == '"') {
            ps->p++;
            out[used] = '\0';
            if (text_out != NULL) {
                *text_out = out;
                return NULL;
            }
            v = jnew(ps, JSTR);
            if (v == NULL) {
                return NULL;
            }
            v->s = out;
            v->slen = used;
            return v;
        }
        if (c == '\\') {
            ps->p++;
            if (ps->p >= ps->end) {
                perr(ps, "truncated escape");
                return NULL;
            }
            switch (*ps->p) {
            case '"': out[used++] = '"'; ps->p++; break;
            case '\\': out[used++] = '\\'; ps->p++; break;
            case '/': out[used++] = '/'; ps->p++; break;
            case 'b': out[used++] = '\b'; ps->p++; break;
            case 'f': out[used++] = '\f'; ps->p++; break;
            case 'n': out[used++] = '\n'; ps->p++; break;
            case 'r': out[used++] = '\r'; ps->p++; break;
            case 't': out[used++] = '\t'; ps->p++; break;
            case 'u': {
                unsigned cp;
                ps->p++;
                if (parse_hex4(ps, &cp) != 0) {
                    return NULL;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF && ps->end - ps->p >= 6 &&
                    ps->p[0] == '\\' && ps->p[1] == 'u') {
                    unsigned lo;
                    const char *save = ps->p;
                    ps->p += 2;
                    if (parse_hex4(ps, &lo) != 0) {
                        return NULL;
                    }
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else {
                        ps->p = save;
                    }
                }
                if (utf8_put(out, cap, &used, cp) != 0) {
                    perr(ps, "string too long");
                    return NULL;
                }
                break;
            }
            default:
                perr(ps, "bad escape");
                return NULL;
            }
            continue;
        }
        if (c < 0x20) {
            perr(ps, "control character in string");
            return NULL;
        }
        out[used++] = (char)c;
        ps->p++;
        if (used + 8 >= cap) {
            perr(ps, "string too long");
            return NULL;
        }
    }
    perr(ps, "unterminated string");
    return NULL;
}

static struct jval *parse_number(struct parser *ps)
{
    const char *start = ps->p;
    int is_int = 1;
    char tmp[64];
    size_t n;
    struct jval *v;

    if (ps->p < ps->end && (*ps->p == '-' || *ps->p == '+')) {
        ps->p++;
    }
    while (ps->p < ps->end) {
        char c = *ps->p;
        if ((c >= '0' && c <= '9')) {
            ps->p++;
        } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
            if (c == '.' || c == 'e' || c == 'E') {
                is_int = 0;
            }
            ps->p++;
        } else {
            break;
        }
    }
    n = (size_t)(ps->p - start);
    if (n == 0 || n >= sizeof(tmp)) {
        perr(ps, "bad number");
        return NULL;
    }
    memcpy(tmp, start, n);
    tmp[n] = '\0';
    v = jnew(ps, JNUM);
    if (v == NULL) {
        return NULL;
    }
    v->is_int = is_int;
    if (is_int) {
        char *endp = NULL;
        errno = 0;
        v->i = strtoll(tmp, &endp, 10);
        if (errno == ERANGE) {
            perr(ps, "integer out of range");
            return NULL;
        }
        if (endp == tmp || *endp != '\0') {
            /* The scanner's charset admits '+'/'-' mid-token, so "1-2"
             * reaches strtoll, which happily answers 1 and leaves the tail
             * unexamined (audit A23). An integer token consumes entirely
             * or it is not an integer. */
            perr(ps, "bad integer");
            return NULL;
        }
        v->d = (double)v->i;
    } else {
        char *endp = NULL;
        v->d = strtod(tmp, &endp);
        if (endp == NULL || *endp != '\0') {
            perr(ps, "bad number");
            return NULL;
        }
        v->i = (long long)v->d;
    }
    return v;
}

static struct jval *parse_array(struct parser *ps)
{
    struct jval *v = jnew(ps, JARR);
    if (v == NULL) {
        return NULL;
    }
    ps->p++; /* [ */
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == ']') {
        ps->p++;
        ps->depth--;
        return v;
    }
    for (;;) {
        struct jval *item = parse_value(ps);
        if (item == NULL) {
            return NULL;
        }
        if (push_item(ps, v, NULL, item) != 0) {
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end) {
            perr(ps, "unterminated array");
            return NULL;
        }
        if (*ps->p == ',') {
            ps->p++;
            skip_ws(ps);
            continue;
        }
        if (*ps->p == ']') {
            ps->p++;
            ps->depth--;
            return v;
        }
        perr(ps, "expected ',' or ']'");
        return NULL;
    }
}

static struct jval *parse_object(struct parser *ps)
{
    struct jval *v = jnew(ps, JOBJ);
    if (v == NULL) {
        return NULL;
    }
    ps->p++; /* { */
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == '}') {
        ps->p++;
        ps->depth--;
        return v;
    }
    for (;;) {
        char *key = NULL;
        struct jval *item;
        skip_ws(ps);
        if (parse_string(ps, &key) != NULL) {
            return NULL;
        }
        if (ps->failed || key == NULL) {
            if (!ps->failed) {
                perr(ps, "expected object key");
            }
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end || *ps->p != ':') {
            perr(ps, "expected ':'");
            return NULL;
        }
        ps->p++;
        item = parse_value(ps);
        if (item == NULL) {
            return NULL;
        }
        if (push_item(ps, v, key, item) != 0) {
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end) {
            perr(ps, "unterminated object");
            return NULL;
        }
        if (*ps->p == ',') {
            ps->p++;
            continue;
        }
        if (*ps->p == '}') {
            ps->p++;
            ps->depth--;
            return v;
        }
        perr(ps, "expected ',' or '}'");
        return NULL;
    }
}

static struct jval *parse_value(struct parser *ps)
{
    skip_ws(ps);
    if (ps->p >= ps->end) {
        perr(ps, "unexpected end of input");
        return NULL;
    }
    switch (*ps->p) {
    case '{':
        return parse_object(ps);
    case '[':
        return parse_array(ps);
    case '"':
        return parse_string(ps, NULL);
    case 't':
        if (ps->end - ps->p >= 4 && memcmp(ps->p, "true", 4) == 0) {
            struct jval *v = jnew(ps, JBOOL);
            if (v != NULL) {
                v->b = 1;
                ps->p += 4;
            }
            return v;
        }
        perr(ps, "invalid literal");
        return NULL;
    case 'f':
        if (ps->end - ps->p >= 5 && memcmp(ps->p, "false", 5) == 0) {
            struct jval *v = jnew(ps, JBOOL);
            if (v != NULL) {
                v->b = 0;
                ps->p += 5;
            }
            return v;
        }
        perr(ps, "invalid literal");
        return NULL;
    case 'n':
        if (ps->end - ps->p >= 4 && memcmp(ps->p, "null", 4) == 0) {
            struct jval *v = jnew(ps, JNULL);
            if (v != NULL) {
                ps->p += 4;
            }
            return v;
        }
        perr(ps, "invalid literal");
        return NULL;
    default:
        return parse_number(ps);
    }
}

struct jdoc *jparse(const char *text, size_t len, char *err, size_t errsz)
{
    struct parser ps;
    struct arena *a;
    struct jdoc *doc;
    struct jval *root;

    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    if (text == NULL) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "null input");
        }
        return NULL;
    }
    a = calloc(1, sizeof(*a));
    if (a == NULL) {
        return NULL;
    }
    memset(&ps, 0, sizeof(ps));
    ps.p = text;
    ps.start = text;
    ps.end = text + len;
    ps.a = a;
    ps.err = err;
    ps.errsz = errsz;
    if (len >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF) {
        ps.p += 3;
    }
    root = parse_value(&ps);
    if (root != NULL) {
        skip_ws(&ps);
        if (ps.p != ps.end) {
            perr(&ps, "trailing data after document");
            root = NULL;
        }
    }
    if (root == NULL) {
        while (a->head != NULL) {
            struct jalloc *n = a->head->next;
            free(a->head);
            a->head = n;
        }
        free(a);
        return NULL;
    }
    doc = calloc(1, sizeof(*doc));
    if (doc == NULL) {
        while (a->head != NULL) {
            struct jalloc *n = a->head->next;
            free(a->head);
            a->head = n;
        }
        free(a);
        return NULL;
    }
    doc->root = root;
    doc->arena = a;
    return doc;
}

struct jdoc *jparse_file(const char *path, char *err, size_t errsz)
{
    FILE *fp;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    struct jdoc *doc;

    if (err != NULL && errsz > 0) {
        err[0] = '\0';
    }
    fp = fopen(path, "rb");
    if (fp == NULL) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "%s: %s", path, strerror(errno));
        }
        return NULL;
    }
    for (;;) {
        size_t n;
        if (len + 4096 + 1 > cap) {
            size_t ncap = cap ? cap * 2 : 8192;
            char *nb = realloc(buf, ncap);
            if (nb == NULL) {
                free(buf);
                fclose(fp);
                if (err != NULL && errsz > 0) {
                    snprintf(err, errsz, "out of memory");
                }
                return NULL;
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
    if (ferror(fp)) {
        if (err != NULL && errsz > 0) {
            snprintf(err, errsz, "%s: read error", path);
        }
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    if (buf == NULL) {
        buf = calloc(1, 1);
        if (buf == NULL) {
            return NULL;
        }
    }
    doc = jparse(buf, len, err, errsz);
    free(buf);
    return doc;
}

void jdoc_free(struct jdoc *doc)
{
    struct arena *a;
    if (doc == NULL) {
        return;
    }
    a = doc->arena;
    if (a != NULL) {
        while (a->head != NULL) {
            struct jalloc *n = a->head->next;
            free(a->head);
            a->head = n;
        }
        free(a);
    }
    free(doc);
}

struct jval *jroot(const struct jdoc *doc)
{
    return doc != NULL ? doc->root : NULL;
}

int jis_null(const struct jval *v) { return v != NULL && v->type == JNULL; }
int jis_bool(const struct jval *v) { return v != NULL && v->type == JBOOL; }
int jis_num(const struct jval *v) { return v != NULL && v->type == JNUM; }
int jis_str(const struct jval *v) { return v != NULL && v->type == JSTR; }
int jis_arr(const struct jval *v) { return v != NULL && v->type == JARR; }
int jis_obj(const struct jval *v) { return v != NULL && v->type == JOBJ; }
int jis_int(const struct jval *v) { return v != NULL && v->type == JNUM && v->is_int; }

int jstr(const struct jval *v, const char **out)
{
    if (v == NULL || v->type != JSTR) {
        return -1;
    }
    if (out != NULL) {
        *out = v->s;
    }
    return 0;
}

int jint(const struct jval *v, long long *out)
{
    if (v == NULL || v->type != JNUM) {
        return -1;
    }
    if (out != NULL) {
        *out = v->is_int ? v->i : (long long)v->d;
    }
    return 0;
}

int jbool(const struct jval *v, int *out)
{
    if (v == NULL || v->type != JBOOL) {
        return -1;
    }
    if (out != NULL) {
        *out = v->b;
    }
    return 0;
}

int jdbl(const struct jval *v, double *out)
{
    if (v == NULL || v->type != JNUM) {
        return -1;
    }
    if (out != NULL) {
        *out = v->is_int ? (double)v->i : v->d;
    }
    return 0;
}

size_t jarr_len(const struct jval *v)
{
    return (v != NULL && v->type == JARR) ? v->n : 0;
}

struct jval *jarr_at(const struct jval *v, size_t i)
{
    if (v == NULL || v->type != JARR || i >= v->n) {
        return NULL;
    }
    return v->items[i];
}

size_t jobj_len(const struct jval *v)
{
    return (v != NULL && v->type == JOBJ) ? v->n : 0;
}

const char *jobj_key(const struct jval *v, size_t i)
{
    if (v == NULL || v->type != JOBJ || i >= v->n) {
        return NULL;
    }
    return v->keys[i];
}

struct jval *jobj_val(const struct jval *v, size_t i)
{
    if (v == NULL || v->type != JOBJ || i >= v->n) {
        return NULL;
    }
    return v->items[i];
}

struct jval *jobj_get(const struct jval *v, const char *key)
{
    if (v == NULL || v->type != JOBJ || key == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < v->n; i++) {
        if (v->keys[i] != NULL && strcmp(v->keys[i], key) == 0) {
            return v->items[i];
        }
    }
    return NULL;
}

const char *jobj_str(const struct jval *v, const char *key, const char *def)
{
    struct jval *x = jobj_get(v, key);
    const char *s = NULL;
    if (x == NULL || jstr(x, &s) != 0) {
        return def;
    }
    return s;
}

long long jobj_int(const struct jval *v, const char *key, long long def)
{
    struct jval *x = jobj_get(v, key);
    long long i = 0;
    if (x == NULL || jint(x, &i) != 0) {
        return def;
    }
    return i;
}

int jobj_bool(const struct jval *v, const char *key, int def)
{
    struct jval *x = jobj_get(v, key);
    int b = 0;
    if (x == NULL || jbool(x, &b) != 0) {
        return def;
    }
    return b;
}

struct jval *jobj_obj(const struct jval *v, const char *key)
{
    struct jval *x = jobj_get(v, key);
    return jis_obj(x) ? x : NULL;
}

struct jval *jobj_arr(const struct jval *v, const char *key)
{
    struct jval *x = jobj_get(v, key);
    return jis_arr(x) ? x : NULL;
}

/* ---- Writer ---------------------------------------------------------- */

void jb_init(struct jbuf *b)
{
    memset(b, 0, sizeof(*b));
    b->cap = 512;
    b->buf = malloc(b->cap);
    if (b->buf == NULL) {
        b->err = 1;
        b->cap = 0;
        return;
    }
    b->buf[0] = '\0';
    b->first[0] = 1;
}

void jb_free(struct jbuf *b)
{
    if (b == NULL) {
        return;
    }
    free(b->buf);
    b->buf = NULL;
    b->len = b->cap = 0;
}

void jb_reset(struct jbuf *b)
{
    b->len = 0;
    b->err = 0;
    b->depth = 0;
    b->first[0] = 1;
    b->is_array[0] = 0;
    if (b->buf != NULL && b->cap > 0) {
        b->buf[0] = '\0';
    }
}

const char *jb_cstr(const struct jbuf *b)
{
    return (b != NULL && b->buf != NULL) ? b->buf : "";
}

static int jb_need(struct jbuf *b, size_t extra)
{
    if (b->err) {
        return -1;
    }
    if (b->len + extra + 1 <= b->cap) {
        return 0;
    }
    {
        size_t ncap = b->cap ? b->cap : 256;
        char *nb;
        while (ncap < b->len + extra + 1) {
            ncap *= 2;
        }
        nb = realloc(b->buf, ncap);
        if (nb == NULL) {
            b->err = 1;
            return -1;
        }
        b->buf = nb;
        b->cap = ncap;
    }
    return 0;
}

int jb_raw(struct jbuf *b, const char *text, size_t n)
{
    if (jb_need(b, n) != 0) {
        return -1;
    }
    memcpy(b->buf + b->len, text, n);
    b->len += n;
    b->buf[b->len] = '\0';
    return 0;
}

int jb_lit(struct jbuf *b, const char *text)
{
    return jb_raw(b, text, strlen(text));
}

/* Separators are implicit: array values and object keys insert their own
 * comma from the container kind and the per-depth first flag. jb_comma() is
 * kept as a no-op for callers written against the older explicit style. */
static int jb_value_prefix(struct jbuf *b)
{
    if (b->depth < 0 || b->depth >= JBUF_DEPTH) {
        b->err = 1;
        return -1;
    }
    if (!b->is_array[b->depth]) {
        return 0;
    }
    if (!b->first[b->depth]) {
        if (jb_lit(b, ",") != 0) {
            return -1;
        }
    }
    b->first[b->depth] = 0;
    return 0;
}

int jb_comma(struct jbuf *b)
{
    (void)b;
    return 0;
}

int jb_str(struct jbuf *b, const char *text)
{
    static const char hex[] = "0123456789abcdef";
    if (jb_value_prefix(b) != 0) {
        return -1;
    }
    if (jb_lit(b, "\"") != 0) {
        return -1;
    }
    for (const unsigned char *p = (const unsigned char *)text; *p != 0; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"': if (jb_lit(b, "\\\"") != 0) return -1; break;
        case '\\': if (jb_lit(b, "\\\\") != 0) return -1; break;
        case '\n': if (jb_lit(b, "\\n") != 0) return -1; break;
        case '\r': if (jb_lit(b, "\\r") != 0) return -1; break;
        case '\t': if (jb_lit(b, "\\t") != 0) return -1; break;
        case '\b': if (jb_lit(b, "\\b") != 0) return -1; break;
        case '\f': if (jb_lit(b, "\\f") != 0) return -1; break;
        default:
            if (c < 0x20) {
                char esc[7] = { '\\', 'u', '0', '0', hex[(c >> 4) & 0xF], hex[c & 0xF], 0 };
                if (jb_lit(b, esc) != 0) return -1;
            } else {
                if (jb_raw(b, (const char *)p, 1) != 0) return -1;
            }
            break;
        }
    }
    return jb_lit(b, "\"");
}

int jb_int(struct jbuf *b, long long v)
{
    char tmp[32];
    if (jb_value_prefix(b) != 0) {
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%lld", v);
    return jb_lit(b, tmp);
}

int jb_uint(struct jbuf *b, unsigned long long v)
{
    char tmp[32];
    if (jb_value_prefix(b) != 0) {
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%llu", v);
    return jb_lit(b, tmp);
}

int jb_dbl(struct jbuf *b, double v)
{
    char tmp[64];
    if (jb_value_prefix(b) != 0) {
        return -1;
    }
    if (v == (double)(long long)v) {
        snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    } else {
        snprintf(tmp, sizeof(tmp), "%.6f", v);
    }
    return jb_lit(b, tmp);
}

/* A parsed value, written back in this writer's own text. */
int jb_val(struct jbuf *b, const struct jval *v)
{
    if (jis_null(v)) {
        return jb_null(b);
    }
    if (jis_bool(v)) {
        int x = 0;
        if (jbool(v, &x) != 0) {
            return -1;
        }
        return jb_bool(b, x);
    }
    if (jis_num(v)) {
        long long i;
        double d;

        if (jis_int(v) && jint(v, &i) == 0) {
            return jb_int(b, i);
        }
        if (jdbl(v, &d) != 0) {
            return -1;
        }
        return jb_dbl(b, d);
    }
    if (jis_str(v)) {
        const char *s = NULL;
        if (jstr(v, &s) != 0) {
            return -1;
        }
        return jb_str(b, s);
    }
    if (jis_arr(v)) {
        size_t n = jarr_len(v);
        if (jb_arr(b) != 0) {
            return -1;
        }
        for (size_t i = 0; i < n; i++) {
            if (jb_val(b, jarr_at(v, i)) != 0) {
                return -1;
            }
        }
        return jb_arr_end(b);
    }
    if (jis_obj(v)) {
        size_t n = jobj_len(v);
        if (jb_obj(b) != 0) {
            return -1;
        }
        for (size_t i = 0; i < n; i++) {
            if (jb_key(b, jobj_key(v, i)) != 0 || jb_val(b, jobj_val(v, i)) != 0) {
                return -1;
            }
        }
        return jb_obj_end(b);
    }
    return -1;
}

int jb_bool(struct jbuf *b, int v)
{
    if (jb_value_prefix(b) != 0) {
        return -1;
    }
    return jb_lit(b, v ? "true" : "false");
}

int jb_null(struct jbuf *b)
{
    if (jb_value_prefix(b) != 0) {
        return -1;
    }
    return jb_lit(b, "null");
}

int jb_obj(struct jbuf *b)
{
    if (jb_value_prefix(b) != 0) {
        return -1;
    }
    if (jb_lit(b, "{") != 0) {
        return -1;
    }
    if (b->depth + 1 >= JBUF_DEPTH) {
        b->err = 1;
        return -1;
    }
    b->depth++;
    b->first[b->depth] = 1;
    b->is_array[b->depth] = 0;
    return 0;
}

int jb_obj_end(struct jbuf *b)
{
    if (b->depth <= 0) {
        b->err = 1;
        return -1;
    }
    b->depth--;
    return jb_lit(b, "}");
}

int jb_arr(struct jbuf *b)
{
    if (jb_value_prefix(b) != 0) {
        return -1;
    }
    if (jb_lit(b, "[") != 0) {
        return -1;
    }
    if (b->depth + 1 >= JBUF_DEPTH) {
        b->err = 1;
        return -1;
    }
    b->depth++;
    b->first[b->depth] = 1;
    b->is_array[b->depth] = 1;
    return 0;
}

int jb_arr_end(struct jbuf *b)
{
    if (b->depth <= 0) {
        b->err = 1;
        return -1;
    }
    b->depth--;
    return jb_lit(b, "]");
}

int jb_key(struct jbuf *b, const char *key)
{
    if (b->depth < 0 || b->depth >= JBUF_DEPTH) {
        b->err = 1;
        return -1;
    }
    if (!b->first[b->depth]) {
        if (jb_lit(b, ",") != 0) {
            return -1;
        }
    }
    b->first[b->depth] = 0;
    if (jb_str(b, key) != 0) {
        return -1;
    }
    return jb_lit(b, ":");
}

int jb_kv_str(struct jbuf *b, const char *key, const char *val)
{
    if (jb_key(b, key) != 0) {
        return -1;
    }
    return val != NULL ? jb_str(b, val) : jb_null(b);
}

int jb_kv_int(struct jbuf *b, const char *key, long long val)
{
    if (jb_key(b, key) != 0) {
        return -1;
    }
    return jb_int(b, val);
}

int jb_kv_bool(struct jbuf *b, const char *key, int val)
{
    if (jb_key(b, key) != 0) {
        return -1;
    }
    return jb_bool(b, val);
}

int jb_kv_null(struct jbuf *b, const char *key)
{
    if (jb_key(b, key) != 0) {
        return -1;
    }
    return jb_null(b);
}
