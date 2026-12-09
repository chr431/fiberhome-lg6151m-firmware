/* v5plugin - see pluginhost.h. Original code, MIT. */
#define _GNU_SOURCE
#include "pluginhost.h"

#include "pluginproto.h"
#include "pluginseccomp.h"

#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HOST_START_MS 15000      /* how long a record may take to come */
#define HOST_EXIT_START 110      /* no start record: nothing to run */
#define HOST_EXIT_BAD_START 111
#define HOST_EXIT_FILTER 112
#define HOST_EXIT_CHANNEL 113    /* the runner is gone, or its answer is not one */
#define HOST_BAD_START "{\"op\":\"fail\",\"text\":\"bad start record\"}"
#define RESERVEDSLOT 5           /* _G.load's reader keeps its string here */

static struct host g;
static char g_record[PLUGIN_RECORD_MAX + 1];
static sigjmp_buf g_abort;      /* where an end lands: the run's frame */

struct host *host(void)
{
    return &g;
}

/* ---- the end of a run ----------------------------------------------------- */

/* Where an end lands: the run's own frame in main, past every pcall the
 * script made. An error raised in Lua would be one a script can catch, and a
 * script that loops on pcall catches it every time - the hook fires inside
 * that pcall, and the count starts again at each look. A longjmp cannot be
 * caught. The interpreter's state is left as it stands: after an end the host
 * sends its result and exits, and touches nothing of it. */
static void end_run(void)
{
    siglongjmp(g_abort, 1);
}

int host_end_plan(lua_State *L)
{
    (void)L;
    g.ended = HOST_PLAN;
    end_run();
    return 0;
}

int host_end_fail(lua_State *L)
{
    (void)L;
    g.ended = HOST_FAIL;
    end_run();
    return 0;
}

void host_hook(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    (void)L;
    g.steps += g.step_count;
    if (g.ended != HOST_RUNNING) {
        end_run();
    }
    if (g.steps > g.instructions) {
        g.steps_hit = 1;
        g.ended = HOST_ERROR;
        snprintf(g.fail_text, sizeof(g.fail_text),
                 "budget_instructions: the script ran past its %lld instructions",
                 g.instructions);
        end_run();
    }
    if (g.memory_hit) {
        g.ended = HOST_ERROR;
        snprintf(g.fail_text, sizeof(g.fail_text),
                 "budget_memory: the script asked for more than its %lld bytes",
                 g.memory_bytes);
        end_run();
    }
}

/* ---- the interpreter's memory -------------------------------------------- */

/* Every byte the interpreter has is counted here. A block that would take
 * the run past its limit is refused, and the refusal is remembered: a script
 * that catches the error and runs on is stopped at the hook's next look. */
static void *host_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    struct host *h = ud;
    long long delta;

    if (nsize == 0) {
        free(ptr);
        if (ptr != NULL) {
            h->memory -= (long long)osize;
        }
        return NULL;
    }
    /* A new block: osize is a type tag here, not a size. */
    delta = (ptr == NULL) ? (long long)nsize : (long long)nsize - (long long)osize;
    if (delta > 0 && h->memory + delta > h->memory_bytes) {
        h->memory_hit = 1;
        return NULL;
    }
    ptr = realloc(ptr, nsize);
    if (ptr == NULL) {
        return NULL;
    }
    h->memory += delta;
    return ptr;
}

/* ---- the package's files -------------------------------------------------- */

int host_read_file(const char *name, char *buf, size_t bufsz, char *err, size_t errsz)
{
    char path[PATH_MAX];
    FILE *f;
    size_t n;
    int c;

    if (plugin_lua_name_ok(name) == 0) {
        snprintf(err, errsz, "%.64s: a file of the package is [A-Za-z0-9_-]{1,32}.lua", name);
        return -1;
    }
    if (g.package_dir != NULL) {
        snprintf(path, sizeof(path), "%s/%s", g.package_dir, name);
    } else {
        snprintf(path, sizeof(path), "/%s", name);
    }
    f = fopen(path, "rb");
    if (f == NULL) {
        snprintf(err, errsz, "%s: %s", name, strerror(errno));
        return -1;
    }
    n = fread(buf, 1, bufsz - 1, f);
    c = fgetc(f);
    if (ferror(f) != 0) {
        snprintf(err, errsz, "%s: %s", name, strerror(errno));
        fclose(f);
        return -1;
    }
    fclose(f);
    if (c != EOF) {
        snprintf(err, errsz, "%s: the file is over %d bytes", name, PLUGIN_PKG_LUA_BYTES);
        return -1;
    }
    buf[n] = '\0';
    return (int)n;
}

/* ---- refusals and read-only tables ---------------------------------------- */

/* A v5 call refused: a Lua error whose message is "code: text". */
int host_refuse(lua_State *L, const char *code, const char *fmt, ...)
{
    char text[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    return luaL_error(L, "%s: %s", code, text);
}

static int readonly_newindex(lua_State *L)
{
    return luaL_error(L, "v5: this table is read-only");
}

/* pairs() of a read-only table walks the table behind it. */
static int readonly_pairs(lua_State *L)
{
    luaL_checkany(L, 1);
    (void)luaL_getmetafield(L, 1, "__index");    /* the table behind */
    lua_getglobal(L, "next");
    lua_insert(L, -2);
    lua_pushnil(L);
    return 3;
}

void host_protect(lua_State *L, int idx)
{
    idx = lua_absindex(L, idx);
    /* The table is read through an empty proxy: a read goes to it by
     * __index, and a write is always a key the proxy lacks, so __newindex
     * sees every one - a plain metatable would let an existing key be set. */
    lua_newtable(L);
    lua_newtable(L);
    lua_pushvalue(L, idx);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, readonly_newindex);
    lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, readonly_pairs);
    lua_setfield(L, -2, "__pairs");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
    lua_replace(L, idx);
}

/* ---- the surface ---------------------------------------------------------- */

static void open_lib(lua_State *L, const char *name, lua_CFunction openf)
{
    luaL_requiref(L, name, openf, 1);
    lua_pop(L, 1);
}

static void drop(lua_State *L, const char *name)
{
    lua_pushnil(L);
    lua_setglobal(L, name);
}

static const char *chunk_reader(lua_State *L, void *ud, size_t *size)
{
    (void)ud;
    luaL_checkstack(L, 2, "too many nested functions");
    lua_pushvalue(L, 1);
    lua_call(L, 0, 1);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        *size = 0;
        return NULL;
    }
    if (lua_type(L, -1) != LUA_TSTRING) {
        luaL_error(L, "reader function must return a string");
    }
    lua_replace(L, RESERVEDSLOT);
    return lua_tolstring(L, RESERVEDSLOT, size);
}

/* _G.load, for text alone: nothing names a file, and no mode lets a binary
 * chunk through. */
static int host_load(lua_State *L)
{
    const char *chunkname;
    const char *s;
    size_t len = 0;
    int status;

    if (lua_type(L, 1) == LUA_TSTRING) {
        s = lua_tolstring(L, 1, &len);
        chunkname = luaL_optstring(L, 2, s);
        status = luaL_loadbufferx(L, s, len, chunkname, "t");
    } else {
        luaL_checktype(L, 1, LUA_TFUNCTION);
        chunkname = luaL_optstring(L, 2, "=(load)");
        lua_settop(L, RESERVEDSLOT);
        status = lua_load(L, chunk_reader, NULL, chunkname, "t");
    }
    if (status != LUA_OK) {
        luaL_pushfail(L);
        lua_insert(L, -2);
        return 2;
    }
    if (lua_type(L, 4) == LUA_TTABLE) {
        lua_pushvalue(L, 4);
        if (lua_setupvalue(L, -2, 1) == NULL) {
            lua_pop(L, 1);
        }
    }
    return 1;
}

static void make_surface(lua_State *L)
{
    open_lib(L, "_G", luaopen_base);
    open_lib(L, "coroutine", luaopen_coroutine);
    open_lib(L, "table", luaopen_table);
    open_lib(L, "string", luaopen_string);
    open_lib(L, "math", luaopen_math);
    open_lib(L, "utf8", luaopen_utf8);

    drop(L, "dofile");
    drop(L, "loadfile");
    drop(L, "require");
    drop(L, "print");
    lua_pushcfunction(L, host_load);
    lua_setglobal(L, "load");

    lua_getglobal(L, "string");
    lua_pushnil(L);
    lua_setfield(L, -2, "dump");
    lua_pop(L, 1);
}

/* ---- the channel ---------------------------------------------------------- */

static int send_result(void)
{
    struct jbuf b;
    size_t len;
    int rc;

    jb_init(&b);
    jb_obj(&b);
    if (g.ended == HOST_PLAN) {
        jb_kv_str(&b, "op", "plan");
        jb_key(&b, "plan");
        jb_raw(&b, g.plan, strlen(g.plan));
    } else {
        jb_kv_str(&b, "op", "fail");
        jb_kv_str(&b, "text", g.fail_text);
    }
    jb_obj_end(&b);
    len = strlen(jb_cstr(&b));
    rc = (b.err != 0) ? -1 : plugin_send(PLUGIN_CHAN_FD, jb_cstr(&b), len);
    jb_free(&b);
    return rc;
}

/* End the run as a failure that was sent as a result: the runner has the
 * reason, and the exit is not one. */
static int fail_exit(const char *text)
{
    g.ended = HOST_FAIL;
    snprintf(g.fail_text, sizeof(g.fail_text), "%s", text);
    (void)send_result();
    _exit(0);
}

struct jbuf *host_call_begin(const char *op)
{
    jb_reset(&g.call);
    jb_obj(&g.call);
    g.call_id++;
    jb_kv_int(&g.call, "id", g.call_id);
    jb_kv_str(&g.call, "op", op);
    return &g.call;
}

struct jval *host_call(lua_State *L)
{
    struct jval *root;
    char err[128];
    char code[64];
    const char *text;
    size_t len;
    ssize_t n;

    jb_obj_end(&g.call);
    len = strlen(jb_cstr(&g.call));
    if (g.call.err != 0 || len > PLUGIN_RECORD_MAX) {
        g.call_id--;        /* it was not sent, so it is not a call */
        host_refuse(L, "forbidden", "the call is over the protocol's %d bytes", PLUGIN_RECORD_MAX);
        return NULL;
    }
    if (plugin_send(PLUGIN_CHAN_FD, jb_cstr(&g.call), len) != 0) {
        _exit(HOST_EXIT_CHANNEL);
    }
    n = plugin_recv(PLUGIN_CHAN_FD, g_record, HOST_START_MS);
    if (n <= 0) {
        _exit(HOST_EXIT_CHANNEL);
    }
    if (g.answer != NULL) {
        jdoc_free(g.answer);
    }
    g.answer = jparse(g_record, (size_t)n, err, sizeof(err));
    root = (g.answer != NULL) ? jroot(g.answer) : NULL;
    if (root == NULL || !jis_obj(root) || jobj_int(root, "id", -1) != g.call_id) {
        _exit(HOST_EXIT_CHANNEL);
    }
    if (jobj_bool(root, "ok", 0) == 0) {
        snprintf(code, sizeof(code), "%s", jobj_str(root, "code", "refused"));
        text = jobj_str(root, "text", "");
        if (jobj_bool(root, "budget", 0)) {
            /* A limit reached ends the run, and pcall does not catch it. */
            g.ended = HOST_ERROR;
            snprintf(g.fail_text, sizeof(g.fail_text), "%s: %.400s", code, text);
            end_run();
        }
        host_refuse(L, code, "%.400s", text);
        return NULL;
    }
    return root;
}

/* ---- the run -------------------------------------------------------------- */

/* The first line of a message, cut on a character's boundary: the reason is
 * shown on a page. */
static void first_line(const char *text, char *out, size_t outsz)
{
    size_t n = 0;

    if (text == NULL) {
        text = "";
    }
    while (text[n] != '\0' && text[n] != '\n' && n + 1 < outsz) {
        n++;
    }
    while (n > 0 && ((unsigned char)text[n] & 0xc0) == 0x80) {
        n--;
    }
    memcpy(out, text, n);
    out[n] = '\0';
}

int main(int argc, char **argv)
{
    static char text[PLUGIN_PKG_LUA_BYTES + 1];
    char err[HOST_FAIL_BYTES];
    char chunkname[PLUGIN_FILE_MAX + 2];
    struct jval *root;
    struct jval *lim;
    const char *entry;
    const char *message;
    ssize_t n;
    int rc;

    memset(&g, 0, sizeof(g));
    g.package_dir = (argc > 1) ? argv[1] : NULL;
    jb_init(&g.call);

    n = plugin_recv(PLUGIN_CHAN_FD, g_record, HOST_START_MS);
    if (n <= 0) {
        return HOST_EXIT_START;
    }
    g.start = (plugin_start_check(g_record, (size_t)n, err, sizeof(err)) == 0)
                  ? jparse(g_record, (size_t)n, err, sizeof(err))
                  : NULL;
    if (g.start == NULL) {
        (void)plugin_send(PLUGIN_CHAN_FD, HOST_BAD_START, strlen(HOST_BAD_START));
        return HOST_EXIT_BAD_START;
    }
    root = jroot(g.start);
    lim = jobj_obj(root, "limits");
    g.instructions = jobj_int(lim, "instructions", 50000000);
    g.memory_bytes = jobj_int(lim, "memory_bytes", 8 * 1024 * 1024);
    if (g.instructions < 1) {
        g.instructions = 1;
    }
    if (g.memory_bytes < 64 * 1024) {
        g.memory_bytes = 64 * 1024;
    }
    g.step_count = (int)(g.instructions / 64);
    if (g.step_count < 1) {
        g.step_count = 1;
    } else if (g.step_count > 4096) {
        g.step_count = 4096;
    }

    /* Stricter before a byte of the plugin: no exec, no lookups, and write to
     * the channel alone. */
    if (plugin_seccomp_host(PLUGIN_CHAN_FD) != 0) {
        return HOST_EXIT_FILTER;
    }

    entry = jobj_str(root, "entry", "main.lua");
    rc = host_read_file(entry, text, sizeof(text), err, sizeof(err));
    if (rc < 0) {
        return fail_exit(err);
    }

    g.L = lua_newstate(host_alloc, &g);
    if (g.L == NULL) {
        return fail_exit("the interpreter could not start");
    }
    make_surface(g.L);
    if (host_make_v5() != 0) {
        return fail_exit("the v5 table could not be made");
    }
    /* The libraries are the host's; the budget is the script's. */
    g.memory = 0;
    snprintf(chunkname, sizeof(chunkname), "@%s", entry);
    rc = luaL_loadbufferx(g.L, text, (size_t)rc, chunkname, "t");
    if (rc != LUA_OK) {
        message = (lua_type(g.L, -1) == LUA_TSTRING) ? lua_tostring(g.L, -1) : NULL;
        first_line(message, err, sizeof(err));
        return fail_exit(err);
    }

    /* The run. The entry itself ended in the usual way only when the setjmp
     * returns zero; a plan, a failure and a budget spent land here instead,
     * with g.ended set and its text in place. */
    if (sigsetjmp(g_abort, 0) != 0) {
        (void)send_result();
        _exit(0);
    }
    lua_sethook(g.L, host_hook, LUA_MASKCOUNT, g.step_count);
    rc = lua_pcall(g.L, 0, 0, 0);
    lua_sethook(g.L, NULL, 0, 0);

    if (rc == LUA_ERRMEM || g.memory_hit) {
        /* The refusal's error reached the host before the hook looked again. */
        g.memory_hit = 1;
        g.ended = HOST_ERROR;
        snprintf(g.fail_text, sizeof(g.fail_text),
                 "budget_memory: the script asked for more than its %lld bytes", g.memory_bytes);
        (void)send_result();
        _exit(0);
    }
    if (rc != LUA_OK) {
        if (lua_type(g.L, -1) == LUA_TSTRING) {
            message = lua_tostring(g.L, -1);
        } else if (lua_isnumber(g.L, -1)) {
            message = lua_tolstring(g.L, -1, NULL);
        } else {
            message = "an error that is not a string";
        }
        first_line(message, err, sizeof(err));
        return fail_exit(err);
    }
    /* The entry returned without a plan or a failure: no result. */
    _exit(0);
}
