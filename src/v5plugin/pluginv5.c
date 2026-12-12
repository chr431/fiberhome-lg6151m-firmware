/* v5plugin - the v5 table (ADR-0054, the design's section 3).
 *
 * What a script can reach is this table and the libraries the host opened.
 * The pure calls - the hashes, the codecs, the random bytes, the clock - are
 * done here. Everything that touches the world is a record to the runner,
 * which owns the limit and does the work. A refusal is a Lua error whose
 * message is the refusal's code and its text, so pcall catches it - unless
 * the runner names a limit: that ends the run, and the script cannot run on.
 * Original code, MIT. */
#define _GNU_SOURCE
#include "pluginhost.h"

#include "lg_codec.h"
#include "lg_hash.h"

#include <sys/random.h>

#include <stdarg.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define V5_DEPTH_MAX 16           /* how deep a value goes between Lua and JSON */
#define V5_CALL_TEXT (4 * 1024)   /* of one text, what the host passes on */
#define V5_EAP_BYTES 1500
#define V5_EAP_WAIT_MS 15000

/* ---- Lua and JSON --------------------------------------------------------- */

int host_json_to_lua(lua_State *L, const struct jval *v, int depth, char *err, size_t errsz)
{
    size_t i, n;
    long long i64;
    double d;
    int b;
    const char *s;

    if (v == NULL || jis_null(v)) {
        lua_pushnil(L);
        return 0;
    }
    if (depth > V5_DEPTH_MAX) {
        snprintf(err, errsz, "a value nested deeper than %d levels", V5_DEPTH_MAX);
        return -1;
    }
    if (jis_bool(v)) {
        (void)jbool(v, &b);
        lua_pushboolean(L, b);
        return 0;
    }
    if (jis_num(v)) {
        if (jis_int(v)) {
            (void)jint(v, &i64);
            lua_pushinteger(L, (lua_Integer)i64);
        } else {
            (void)jdbl(v, &d);
            lua_pushnumber(L, d);
        }
        return 0;
    }
    if (jis_str(v)) {
        (void)jstr(v, &s);
        lua_pushstring(L, s);
        return 0;
    }
    n = jis_arr(v) ? jarr_len(v) : jobj_len(v);
    lua_createtable(L, jis_arr(v) ? (int)n : 0, jis_arr(v) ? 0 : (int)n);
    for (i = 0; i < n; i++) {
        if (jis_arr(v)) {
            lua_pushinteger(L, (lua_Integer)i + 1);
            if (host_json_to_lua(L, jarr_at(v, i), depth + 1, err, errsz) != 0) {
                break;
            }
        } else {
            lua_pushstring(L, jobj_key(v, i));
            if (host_json_to_lua(L, jobj_val(v, i), depth + 1, err, errsz) != 0) {
                break;
            }
        }
        lua_rawset(L, -3);
    }
    if (i < n) {
        lua_pop(L, 2);
        return -1;
    }
    return 0;
}

/* A string of the script's as JSON has no NUL in it: JSON would hide one in
 * an escape, and every reader here is a C string. */
static int lua_string_ok(lua_State *L, int idx, const char **s, char *err, size_t errsz)
{
    size_t len;

    *s = lua_tolstring(L, idx, &len);
    if (*s == NULL || memchr(*s, 0, len) != NULL) {
        snprintf(err, errsz, "a string with a NUL byte in it");
        return -1;
    }
    return 0;
}

/* One raw pass over a table - a metamethod hides nothing and runs nothing:
 * 1 when its keys are 1 to n with no place empty, 0 when all are strings,
 * -1 when neither. */
static int table_kind(lua_State *L, int idx, size_t *n)
{
    int all_int = 1;
    int all_str = 1;
    size_t count = 0;

    *n = lua_rawlen(L, idx);
    lua_pushvalue(L, idx);
    lua_pushnil(L);
    while (lua_next(L, -2) != 0) {
        if (lua_isinteger(L, -2)) {
            lua_Integer k = lua_tointeger(L, -2);

            if (k < 1 || (unsigned long long)k > *n) {
                all_int = 0;
            }
            all_str = 0;
        } else if (lua_type(L, -2) != LUA_TSTRING) {
            all_int = 0;
            all_str = 0;
        } else {
            all_int = 0;
        }
        count++;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    if (all_int && count == *n && count > 0) {
        return 1;
    }
    return all_str ? 0 : -1;
}

static int lua_to_json_lim(lua_State *L, int idx, struct jbuf *b, int depth, size_t *nodes,
                           char *err, size_t errsz)
{
    const char *s;
    size_t n, i;
    double d;
    int kind;

    if (depth > V5_DEPTH_MAX) {
        snprintf(err, errsz, "a value nested deeper than %d levels", V5_DEPTH_MAX);
        return -1;
    }
    if (++(*nodes) > 8192 || b->len > HOST_CODE_BYTES) {
        snprintf(err, errsz, "the JSON is over %d bytes", HOST_CODE_BYTES);
        return -1;
    }
    idx = lua_absindex(L, idx);
    switch (lua_type(L, idx)) {
    case LUA_TNIL:
        return jb_null(b);
    case LUA_TBOOLEAN:
        return jb_bool(b, lua_toboolean(L, idx));
    case LUA_TNUMBER:
        if (lua_isinteger(L, idx)) {
            return jb_int(b, (long long)lua_tointeger(L, idx));
        }
        d = (double)lua_tonumber(L, idx);
        if (!(d == d) || d == (double)INFINITY || d == -(double)INFINITY) {
            snprintf(err, errsz, "a number JSON cannot write (not finite)");
            return -1;
        }
        return jb_dbl(b, d);
    case LUA_TSTRING:
        if (lua_string_ok(L, idx, &s, err, errsz) != 0) {
            return -1;
        }
        return jb_str(b, s);
    case LUA_TTABLE:
        break;
    default:
        snprintf(err, errsz, "a value JSON cannot write (%s)", luaL_typename(L, idx));
        return -1;
    }

    kind = table_kind(L, idx, &n);
    if (kind < 0) {
        snprintf(err, errsz, "a table JSON cannot write: its keys are neither all strings "
                             "nor a whole array");
        return -1;
    }
    if (kind > 0) {
        if (jb_arr(b) != 0) {
            return -1;
        }
        for (i = 0; i < n; i++) {
            lua_rawgeti(L, idx, (lua_Integer)i + 1);
            if (lua_to_json_lim(L, -1, b, depth + 1, nodes, err, errsz) != 0) {
                lua_pop(L, 1);
                return -1;
            }
            lua_pop(L, 1);
        }
        return jb_arr_end(b);
    }
    if (jb_obj(b) != 0) {
        return -1;
    }
    lua_pushvalue(L, idx);
    lua_pushnil(L);
    while (lua_next(L, -2) != 0) {
        if (lua_string_ok(L, -2, &s, err, errsz) != 0 || jb_key(b, s) != 0 ||
            lua_to_json_lim(L, -1, b, depth + 1, nodes, err, errsz) != 0) {
            lua_pop(L, 3);
            return -1;
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return jb_obj_end(b);
}

int host_lua_to_json(lua_State *L, int idx, struct jbuf *b, int depth, char *err, size_t errsz)
{
    size_t nodes = 0;

    return lua_to_json_lim(L, idx, b, depth, &nodes, err, errsz);
}

/* The answer's members but the protocol's own, as a table. */
static int answer_to_lua(lua_State *L, struct jval *root, char *err, size_t errsz)
{
    size_t i, n = jobj_len(root);
    const char *k;

    lua_createtable(L, 0, (int)n);
    for (i = 0; i < n; i++) {
        k = jobj_key(root, i);
        if (k == NULL || strcmp(k, "id") == 0 || strcmp(k, "ok") == 0 ||
            strcmp(k, "budget") == 0) {
            continue;
        }
        lua_pushstring(L, k);
        if (host_json_to_lua(L, jobj_val(root, i), 1, err, errsz) != 0) {
            lua_pop(L, 2);
            return -1;
        }
        lua_rawset(L, -3);
    }
    return 0;
}

/* A deep copy of the value at `idx`, on the top: what is handed out is never
 * what is kept. On -1 nothing is pushed higher than the caller's own stack:
 * the Lua error that follows unwinds it. */
static int copy_value(lua_State *L, int idx, int depth)
{
    int copy;

    idx = lua_absindex(L, idx);
    if (lua_type(L, idx) != LUA_TTABLE) {
        lua_pushvalue(L, idx);
        return 0;
    }
    if (depth > V5_DEPTH_MAX) {
        return -1;
    }
    lua_newtable(L);
    copy = lua_gettop(L);
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        lua_pushvalue(L, -2);
        if (copy_value(L, -2, depth + 1) != 0) {
            return -1;
        }
        lua_rawset(L, copy);
        lua_pop(L, 1);
    }
    return 0;
}

/* ---- the link, the clock, the state --------------------------------------- */

static struct jval *start_root(void)
{
    return jroot(host()->start);
}

static int v5_link(lua_State *L)
{
    char err[128];

    if (host_json_to_lua(L, jobj_obj(start_root(), "link"), 0, err, sizeof(err)) != 0) {
        return host_refuse(L, "value_error", "%s", err);
    }
    return 1;
}

static int v5_now(lua_State *L)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return host_refuse(L, "forbidden", "the clock would not answer");
    }
    lua_pushinteger(L, (lua_Integer)ts.tv_sec);
    return 1;
}

static int v5_random(lua_State *L)
{
    unsigned char buf[HOST_RANDOM_MAX];
    lua_Integer n = luaL_checkinteger(L, 1);

    if (n < 0 || n > HOST_RANDOM_MAX) {
        return host_refuse(L, "value_error", "v5.random takes 0 to %d bytes", HOST_RANDOM_MAX);
    }
    if (n > 0 && getrandom(buf, (size_t)n, 0) != (ssize_t)n) {
        return host_refuse(L, "forbidden", "the kernel would not give random bytes");
    }
    lua_pushlstring(L, (const char *)buf, (size_t)n);
    return 1;
}

static int v5_get_state(lua_State *L)
{
    struct host *h = host();

    lua_rawgeti(L, LUA_REGISTRYINDEX, h->state_ref);
    if (copy_value(L, -1, 0) != 0) {
        return host_refuse(L, "value_error", "the state is deeper than %d levels", V5_DEPTH_MAX);
    }
    lua_insert(L, -2);
    lua_pop(L, 1);
    return 1;
}

static int v5_set_state(lua_State *L)
{
    struct host *h = host();
    struct jbuf *b;
    char err[128];

    luaL_checktype(L, 1, LUA_TTABLE);
    b = host_call_begin("state_set");
    jb_key(b, "value");
    if (host_lua_to_json(L, 1, b, 0, err, sizeof(err)) != 0) {
        return host_refuse(L, "value_error", "%s", err);
    }
    (void)host_call(L);
    /* Kept as its own copy: what the script does to its table afterwards is
     * not the state. */
    lua_pushvalue(L, 1);
    if (copy_value(L, -1, 0) != 0) {
        return host_refuse(L, "value_error", "the state is deeper than %d levels", V5_DEPTH_MAX);
    }
    lua_rawseti(L, LUA_REGISTRYINDEX, h->state_ref);
    lua_pop(L, 1);
    return 0;
}

/* ---- the records ---------------------------------------------------------- */

static int v5_sleep(lua_State *L)
{
    lua_Integer ms = luaL_checkinteger(L, 1);

    if (ms < 1 || ms > 60000) {
        return host_refuse(L, "value_error", "v5.sleep takes 1 to 60000 milliseconds");
    }
    jb_kv_int(host_call_begin("sleep"), "ms", (long long)ms);
    (void)host_call(L);
    return 0;
}

/* A text the script hands over: a string, or a number as it prints. NULL
 * when it is neither. */
static const char *text_arg(lua_State *L, int idx, size_t *len)
{
    int t = lua_type(L, idx);

    return (t == LUA_TSTRING || t == LUA_TNUMBER) ? lua_tolstring(L, idx, len) : NULL;
}

static int v5_log(lua_State *L)
{
    struct jbuf *b;
    size_t len;
    const char *s = text_arg(L, 1, &len);

    if (s == NULL) {
        return host_refuse(L, "value_error", "v5.log takes a string");
    }
    if (memchr(s, 0, len) != NULL) {
        return host_refuse(L, "value_error", "a text with a NUL byte in it");
    }
    /* The runner redacts the whole text before it cuts the line; a text this
     * long is cut here, far past where that cut falls. */
    if (len > V5_CALL_TEXT) {
        lua_pushlstring(L, s, V5_CALL_TEXT);
        s = lua_tostring(L, -1);
    }
    b = host_call_begin("log");
    jb_kv_str(b, "text", s);
    (void)host_call(L);
    return 0;
}

static int v5_fail(lua_State *L)
{
    struct host *h = host();
    size_t len;
    const char *s = text_arg(L, 1, &len);

    if (s == NULL) {
        return host_refuse(L, "value_error", "v5.fail takes a string");
    }
    if (memchr(s, 0, len) != NULL) {
        return host_refuse(L, "value_error", "a text with a NUL byte in it");
    }
    snprintf(h->fail_text, sizeof(h->fail_text), "%s", s);
    return host_end_fail(L);
}

static int v5_plan(lua_State *L)
{
    struct host *h = host();
    struct jbuf b;
    char err[128];
    size_t len;
    int rc;

    luaL_checktype(L, 1, LUA_TTABLE);
    jb_init(&b);
    rc = host_lua_to_json(L, 1, &b, 0, err, sizeof(err));
    len = strlen(jb_cstr(&b));
    if (rc == 0 && len > HOST_PLAN_BYTES) {
        rc = -1;
        snprintf(err, sizeof(err), "a plan is at most %d bytes", HOST_PLAN_BYTES);
    }
    if (rc == 0) {
        memcpy(h->plan, jb_cstr(&b), len + 1);
    }
    jb_free(&b);
    if (rc != 0) {
        return host_refuse(L, "plan_refused", "%s", err);
    }
    return host_end_plan(L);
}

/* An include's error, as the host's other refusals are written: by C's
 * printf, for Lua's own has no field widths. */
static int include_error(lua_State *L, const char *fmt, ...)
{
    char text[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    return luaL_error(L, "include: %s", text);
}

static int v5_include(lua_State *L)
{
    struct host *h = host();
    const char *name = luaL_checkstring(L, 1);
    char *text;
    char err[256];
    char chunkname[PLUGIN_FILE_MAX + 2];
    int i, n, rc;

    if (plugin_lua_name_ok(name) == 0) {
        return include_error(L, "%s is not a file of the package ([A-Za-z0-9_-]{1,32}.lua)",
                             name);
    }
    for (i = 0; i < h->nincluded; i++) {
        if (strcmp(h->included[i], name) == 0) {
            if (h->include_state[i] == 2) {
                return luaL_error(L, "include cycle: %s", name);
            }
            lua_rawgeti(L, LUA_REGISTRYINDEX, h->include_ref[i]);
            return 1;
        }
    }
    if (h->nincluded >= PLUGIN_PKG_LUA_MAX) {
        return include_error(L, "the package has more than %d files", PLUGIN_PKG_LUA_MAX);
    }
    /* The file's text is the host's buffer, not the interpreter's: it is no
     * string of the script's until the chunk is made of it. */
    text = malloc(PLUGIN_PKG_LUA_BYTES + 1);
    if (text == NULL) {
        return host_refuse(L, "forbidden", "the host is out of memory");
    }
    n = host_read_file(name, text, PLUGIN_PKG_LUA_BYTES + 1, err, sizeof(err));
    if (n < 0) {
        free(text);
        return include_error(L, "%s", err);
    }
    i = h->nincluded;
    h->nincluded++;
    snprintf(h->included[i], sizeof(h->included[i]), "%s", name);
    h->include_state[i] = 2;
    snprintf(chunkname, sizeof(chunkname), "@%s", name);
    rc = luaL_loadbufferx(L, text, (size_t)n, chunkname, "t");
    free(text);
    if (rc != 0) {
        h->nincluded = i;
        return lua_error(L);
    }
    rc = lua_pcall(L, 0, 1, 0);
    if (rc != 0) {
        /* A file that failed is not loaded: a later include tries again. */
        h->nincluded = i;
        return lua_error(L);
    }
    h->include_ref[i] = luaL_ref(L, LUA_REGISTRYINDEX);
    h->include_state[i] = 1;
    lua_rawgeti(L, LUA_REGISTRYINDEX, h->include_ref[i]);
    return 1;
}

/* ---- http and eap --------------------------------------------------------- */

static int http_request(lua_State *L, const char *method, int url_i, int body_i, int headers_i)
{
    struct jbuf *b;
    struct jval *root;
    const char *url;
    const char *body;
    char err[128];

    if (lua_string_ok(L, url_i, &url, err, sizeof(err)) != 0) {
        return host_refuse(L, "value_error", "the url is %s", err);
    }
    b = host_call_begin("http");
    jb_kv_str(b, "method", method);
    jb_kv_str(b, "url", url);
    if (headers_i > 0 && !lua_isnoneornil(L, headers_i)) {
        luaL_checktype(L, headers_i, LUA_TTABLE);
        jb_key(b, "headers");
        if (host_lua_to_json(L, headers_i, b, 0, err, sizeof(err)) != 0) {
            return host_refuse(L, "value_error", "the headers: %s", err);
        }
    }
    if (body_i > 0 && !lua_isnoneornil(L, body_i)) {
        if (lua_string_ok(L, body_i, &body, err, sizeof(err)) != 0) {
            return host_refuse(L, "value_error", "the body is %s", err);
        }
        jb_kv_str(b, "body", body);
    }
    root = host_call(L);
    if (answer_to_lua(L, root, err, sizeof(err)) != 0) {
        return host_refuse(L, "value_error", "%s", err);
    }
    return 1;
}

static int v5_http_get(lua_State *L)
{
    return http_request(L, "GET", 1, 0, 2);
}

static int v5_http_post(lua_State *L)
{
    return http_request(L, "POST", 1, 2, 3);
}

static int v5_http_request(lua_State *L)
{
    int top = lua_gettop(L);
    const char *method;
    char err[128];
    int rc;

    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, "method");
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushstring(L, "GET");
    }
    if (lua_type(L, top + 1) != LUA_TSTRING ||
        lua_string_ok(L, top + 1, &method, err, sizeof(err)) != 0) {
        return host_refuse(L, "value_error", "method is a string");
    }
    lua_getfield(L, 1, "url");
    lua_getfield(L, 1, "headers");
    lua_getfield(L, 1, "body");
    rc = http_request(L, method, top + 2, top + 4, top + 3);
    if (rc != 1) {
        return rc;
    }
    /* The answer takes the place of the four values read out of the table. */
    lua_rotate(L, top + 1, 1);
    lua_settop(L, top + 1);
    return 1;
}

static int v5_eap_send(lua_State *L)
{
    const char *s;
    size_t len, cap;
    char *b64;

    /* The body is binary, a NUL in it and all: it goes as base64. */
    s = luaL_checklstring(L, 1, &len);
    if (len > V5_EAP_BYTES) {
        return host_refuse(L, "value_error", "an EAPOL body is at most %d bytes", V5_EAP_BYTES);
    }
    cap = 4 * ((len + 2) / 3) + 1;
    b64 = lua_newuserdatauv(L, cap, 0);
    if (lg_b64_encode(b64, cap, (const unsigned char *)s, len, LG_B64_PADDED) < 0) {
        return host_refuse(L, "forbidden", "the body would not encode");
    }
    jb_kv_str(host_call_begin("eap_send"), "data", b64);
    (void)host_call(L);
    return 0;
}

static int v5_eap_recv(lua_State *L)
{
    lua_Integer ms = luaL_checkinteger(L, 1);
    struct jval *root, *v;
    const char *s;
    char *out;
    size_t len;
    int n;

    if (ms < 0 || ms > V5_EAP_WAIT_MS) {
        return host_refuse(L, "value_error", "v5.eap.recv waits 0 to %d milliseconds",
                           V5_EAP_WAIT_MS);
    }
    jb_kv_int(host_call_begin("eap_recv"), "timeout_ms", (long long)ms);
    root = host_call(L);
    v = jobj_get(root, "data");
    if (v == NULL || jis_null(v)) {
        lua_pushnil(L);
        return 1;
    }
    if (!jis_str(v)) {
        return host_refuse(L, "value_error", "the answer's data is not a string");
    }
    (void)jstr(v, &s);
    len = strlen(s);
    out = lua_newuserdatauv(L, len + 1, 0);
    n = lg_b64_decode(s, len, out, len);
    if (n < 0) {
        return host_refuse(L, "value_error", "the answer's data is not base64");
    }
    lua_pushlstring(L, out, (size_t)n);
    lua_replace(L, -2);
    return 1;
}

/* ---- the hashes ----------------------------------------------------------- */

static int hash_digest(lua_State *L, int alg)
{
    char hex[LG_HASH_MAX_DIGEST * 2 + 1];
    const char *s;
    size_t len;

    s = luaL_checklstring(L, 1, &len);
    if (len > HOST_HASH_BYTES) {
        return host_refuse(L, "value_error", "a hash takes at most %d bytes", HOST_HASH_BYTES);
    }
    lg_hash_hex(alg, s, len, hex);
    lua_pushstring(L, hex);
    return 1;
}

static int hash_mac(lua_State *L, int alg)
{
    char hex[LG_HASH_MAX_DIGEST * 2 + 1];
    const char *key, *s;
    size_t key_len, len;

    key = luaL_checklstring(L, 1, &key_len);
    s = luaL_checklstring(L, 2, &len);
    if (key_len > HOST_HASH_BYTES || len > HOST_HASH_BYTES) {
        return host_refuse(L, "value_error", "a hash takes at most %d bytes", HOST_HASH_BYTES);
    }
    v5hmac_hex(alg, key, key_len, s, len, hex);
    lua_pushstring(L, hex);
    return 1;
}

static int v5_md5(lua_State *L)
{
    return hash_digest(L, LG_HASH_MD5);
}

static int v5_sha1(lua_State *L)
{
    return hash_digest(L, LG_HASH_SHA1);
}

static int v5_sha256(lua_State *L)
{
    return hash_digest(L, LG_HASH_SHA256);
}

static int v5_hmac_md5(lua_State *L)
{
    return hash_mac(L, LG_HASH_MD5);
}

static int v5_hmac_sha1(lua_State *L)
{
    return hash_mac(L, LG_HASH_SHA1);
}

static int v5_hmac_sha256(lua_State *L)
{
    return hash_mac(L, LG_HASH_SHA256);
}

/* ---- the codecs ----------------------------------------------------------- */

static int code_bounded(lua_State *L, size_t len)
{
    if (len > HOST_CODE_BYTES) {
        return host_refuse(L, "value_error", "v5.code takes at most %d bytes", HOST_CODE_BYTES);
    }
    return 0;
}

/* What the codec wrote into the userdata under the top, as the call's one
 * result: the scratch is the interpreter's memory, and is counted in it. */
static int push_coded(lua_State *L, int written, const char *what)
{
    if (written < 0) {
        return host_refuse(L, "value_error", "the text is not %s", what);
    }
    lua_pushlstring(L, (const char *)lua_touserdata(L, -1), (size_t)written);
    lua_replace(L, -2);
    return 1;
}

static int code_base64(lua_State *L)
{
    const char *s;
    size_t len, cap;
    char *out;

    s = luaL_checklstring(L, 1, &len);
    if (code_bounded(L, len) != 0) {
        return 0;
    }
    cap = 4 * ((len + 2) / 3) + 1;
    out = lua_newuserdatauv(L, cap, 0);
    return push_coded(L, lg_b64_encode(out, cap, (const unsigned char *)s, len, LG_B64_PADDED),
                      "base64");
}

static int code_unbase64(lua_State *L)
{
    const char *s;
    char *out;
    size_t len;

    s = luaL_checklstring(L, 1, &len);
    if (code_bounded(L, len) != 0) {
        return 0;
    }
    out = lua_newuserdatauv(L, len + 1, 0);
    return push_coded(L, lg_b64_decode(s, len, out, len), "base64");
}

static int code_hex(lua_State *L)
{
    const char *s;
    size_t len, cap;
    char *out;

    s = luaL_checklstring(L, 1, &len);
    if (code_bounded(L, len) != 0) {
        return 0;
    }
    cap = 2 * len + 1;
    out = lua_newuserdatauv(L, cap, 0);
    return push_coded(L, lg_hex_encode(out, cap, (const unsigned char *)s, len, 0), "hex");
}

static int code_unhex(lua_State *L)
{
    const char *s;
    char *out;
    size_t len;

    s = luaL_checklstring(L, 1, &len);
    if (code_bounded(L, len) != 0) {
        return 0;
    }
    if ((len & 1) != 0) {
        return host_refuse(L, "value_error", "the text is not hex: an odd number of digits");
    }
    out = lua_newuserdatauv(L, len / 2 + 1, 0);
    return push_coded(L, lg_hex_decode(s, len, out, len / 2), "hex");
}

static int code_url_encode(lua_State *L)
{
    const char *s;
    size_t len, cap;
    char *out;

    s = luaL_checklstring(L, 1, &len);
    if (code_bounded(L, len) != 0) {
        return 0;
    }
    cap = 3 * len + 1;
    out = lua_newuserdatauv(L, cap, 0);
    return push_coded(L, lg_pct_encode(out, cap, (const unsigned char *)s, len, 1), "percents");
}

static int code_url_decode(lua_State *L)
{
    const char *s;
    char *out;
    size_t len;

    s = luaL_checklstring(L, 1, &len);
    if (code_bounded(L, len) != 0) {
        return 0;
    }
    out = lua_newuserdatauv(L, len + 1, 0);
    return push_coded(L, lg_pct_decode(s, len, out, len), "percents");
}

static int code_json(lua_State *L)
{
    struct jbuf b;
    char err[128];
    size_t len;
    int rc;

    jb_init(&b);
    rc = host_lua_to_json(L, 1, &b, 0, err, sizeof(err));
    len = strlen(jb_cstr(&b));
    if (rc == 0 && len > HOST_CODE_BYTES) {
        rc = -1;
        snprintf(err, sizeof(err), "the JSON is over %d bytes", HOST_CODE_BYTES);
    }
    if (rc == 0) {
        lua_pushlstring(L, jb_cstr(&b), len);
    }
    jb_free(&b);
    if (rc != 0) {
        return host_refuse(L, "value_error", "%s", err);
    }
    return 1;
}

static int code_unjson(lua_State *L)
{
    struct jdoc *doc;
    const char *s;
    char err[128];
    size_t len;
    int rc;

    s = luaL_checklstring(L, 1, &len);
    if (code_bounded(L, len) != 0) {
        return 0;
    }
    if (memchr(s, 0, len) != NULL) {
        return host_refuse(L, "value_error", "a string with a NUL byte in it");
    }
    doc = jparse(s, len, err, sizeof(err));
    if (doc == NULL) {
        return host_refuse(L, "value_error", "not JSON: %s", err);
    }
    rc = host_json_to_lua(L, jroot(doc), 0, err, sizeof(err));
    jdoc_free(doc);
    if (rc != 0) {
        return host_refuse(L, "value_error", "%s", err);
    }
    return 1;
}

/* ---- the table ------------------------------------------------------------ */

int host_make_v5(void)
{
    static const luaL_Reg v5_funcs[] = {
        {"link", v5_link}, {"now", v5_now}, {"sleep", v5_sleep},
        {"get_state", v5_get_state}, {"set_state", v5_set_state},
        {"log", v5_log}, {"include", v5_include}, {"fail", v5_fail}, {"plan", v5_plan},
        {NULL, NULL}
    };
    static const luaL_Reg http_funcs[] = {
        {"get", v5_http_get}, {"post", v5_http_post}, {"request", v5_http_request},
        {NULL, NULL}
    };
    static const luaL_Reg eap_funcs[] = {
        {"send", v5_eap_send}, {"recv", v5_eap_recv},
        {NULL, NULL}
    };
    static const luaL_Reg hash_funcs[] = {
        {"md5", v5_md5}, {"sha1", v5_sha1}, {"sha256", v5_sha256},
        {"hmac_md5", v5_hmac_md5}, {"hmac_sha1", v5_hmac_sha1},
        {"hmac_sha256", v5_hmac_sha256},
        {NULL, NULL}
    };
    static const luaL_Reg code_funcs[] = {
        {"base64", code_base64}, {"unbase64", code_unbase64},
        {"hex", code_hex}, {"unhex", code_unhex},
        {"url_encode", code_url_encode}, {"url_decode", code_url_decode},
        {"json", code_json}, {"unjson", code_unjson},
        {NULL, NULL}
    };
    struct host *h = host();
    lua_State *L = h->L;
    struct jval *root = start_root();
    struct jval *v;
    char err[128];

    /* The state - the last run's, or an empty table - kept where only the
     * host reaches: the script is handed copies of it. */
    if (host_json_to_lua(L, jobj_get(root, "state"), 0, err, sizeof(err)) != 0) {
        return -1;
    }
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
    }
    h->state_ref = luaL_ref(L, LUA_REGISTRYINDEX);

    lua_newtable(L);
    v = jobj_obj(root, "config");
    if (v == NULL) {
        lua_newtable(L);
    } else if (host_json_to_lua(L, v, 0, err, sizeof(err)) != 0) {
        lua_pop(L, 1);
        return -1;
    }
    host_protect(L, -1);
    lua_setfield(L, -2, "config");
    lua_pushstring(L, jobj_str(root, "event", "manual"));
    lua_setfield(L, -2, "event");
    lua_pushboolean(L, jobj_bool(root, "clock_synced", 0));
    lua_setfield(L, -2, "clock_synced");
    lua_pushcfunction(L, v5_random);
    lua_setfield(L, -2, "random");
    luaL_setfuncs(L, v5_funcs, 0);

    lua_newtable(L);
    luaL_setfuncs(L, http_funcs, 0);
    lua_setfield(L, -2, "http");
    lua_newtable(L);
    luaL_setfuncs(L, eap_funcs, 0);
    lua_setfield(L, -2, "eap");
    lua_newtable(L);
    luaL_setfuncs(L, hash_funcs, 0);
    lua_setfield(L, -2, "hash");
    lua_newtable(L);
    luaL_setfuncs(L, code_funcs, 0);
    lua_setfield(L, -2, "code");

    lua_setglobal(L, "v5");
    return 0;
}
