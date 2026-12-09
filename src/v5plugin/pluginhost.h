/* v5plugin - the plugin host: the only process a plugin ever is.
 *
 * The host's own contract (pluginhost.h is between its two files):
 *
 *  1. it reads one start record from its channel, and adds its own, stricter
 *     seccomp filter before it reads a byte of the package;
 *  2. it builds a Lua 5.4 state with the libraries the design allows and
 *     nothing more - no io, no os, no package, no debug, no dofile, no
 *     loadfile, no require, no print, no string.dump, and a load that takes
 *     text alone;
 *  3. two budgets are the host's own: the interpreter's steps, counted by a
 *     hook, and its memory, held by the allocator; a script that reaches
 *     either ends the run with the budget's name;
 *  4. the table v5 is the script's only way out: the pure calls are done
 *     here, every other call is a record to the runner, which checks the
 *     budget and does the work;
 *  5. the run ends by v5.plan, by v5.fail, by an uncaught error (its first
 *     line is the reason), or by the entry returning - which is no result.
 *
 * One optional argument, for the workstation's simulator alone: the
 * directory the package is read from. The sandbox passes none: there the
 * package is the root. Original code, MIT.
 */
#ifndef PLUGINHOST_H
#define PLUGINHOST_H

#include <limits.h>
#include <stddef.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include "netjson.h"
#include "pluginmanifest.h"

#define HOST_PLAN_BYTES 4096
#define HOST_HASH_BYTES (1024 * 1024)
#define HOST_CODE_BYTES (256 * 1024)
#define HOST_RANDOM_MAX 64
#define HOST_FAIL_BYTES (16 * 1024)   /* the runner redacts, then cuts */

/* How the entry ended. */
enum host_end {
    HOST_RUNNING = 0,
    HOST_PLAN,
    HOST_FAIL,
    HOST_ERROR              /* a budget spent, or an error nobody caught */
};

struct host {
    lua_State *L;
    struct jdoc *start;        /* the start record, parsed once */
    const char *package_dir;   /* the simulator's, or NULL for the root */
    /* the two budgets that are the host's own, as the start record gives
     * them; every other limit is the runner's, at the call it is for */
    long long instructions;
    long long memory_bytes;
    long long steps;
    int step_count;            /* how many instructions between two looks */
    int steps_hit;
    long long memory;
    int memory_hit;
    /* the end */
    int ended;
    char fail_text[HOST_FAIL_BYTES];
    char plan[HOST_PLAN_BYTES + 1];
    /* the files v5.include loaded once, and the ones being loaded: by name
     * here, their values by a registry reference each */
    char included[PLUGIN_PKG_LUA_MAX][PLUGIN_FILE_MAX];
    int include_state[PLUGIN_PKG_LUA_MAX];   /* 1 loaded, 2 loading */
    int include_ref[PLUGIN_PKG_LUA_MAX];
    int nincluded;
    int state_ref;             /* the state, in the Lua registry */
    /* the call in hand and the last answer, which the next call replaces */
    struct jbuf call;
    long call_id;
    struct jdoc *answer;
};

/* ---- pluginhost.c: the state, the surface, the budgets, the files, the
 * channel ------------------------------------------------------------------ */

/* The state, shared by the two files. */
struct host *host(void);

/* Count the steps and stop a run that spent them. */
void host_hook(lua_State *L, lua_Debug *ar);

/* Read a Lua file of the package into `buf` (PLUGIN_PKG_LUA_BYTES + 1): its
 * length, or -1 and the reason. A file is named by its basename alone. */
int host_read_file(const char *name, char *buf, size_t bufsz, char *err, size_t errsz);

/* A v5 call refused: a Lua error whose message is "code: text". It raises and
 * so never returns; a caller that must hand a value back may return after it. */
int host_refuse(lua_State *L, const char *code, const char *fmt, ...);

/* The two ways a run ends by the script's word. Each leaves the interpreter
 * at once, past every pcall the script made, so neither can be caught. */
int host_end_plan(lua_State *L);
int host_end_fail(lua_State *L);

/* Make the table at `idx` one the script may read and not write: an empty
 * proxy takes its place, which reads it and refuses every write. */
void host_protect(lua_State *L, int idx);

/* Begin a call to the runner: the buffer takes its members (jb_kv_*), and
 * host_call finishes it. */
struct jbuf *host_call_begin(const char *op);

/* Finish the call and wait for its answer. The answer's root object - the
 * host keeps it until the next call - or a Lua error is raised: the refusal's
 * code and its text. A channel that is gone ends the process. */
struct jval *host_call(lua_State *L);

/* ---- pluginv5.c: the table ----------------------------------------------- */

/* Make v5 on the state, from the start record. */
int host_make_v5(void);

/* JSON to Lua and back, for v5.code and for the tables of the protocol. */
int host_json_to_lua(lua_State *L, const struct jval *v, int depth, char *err, size_t errsz);
int host_lua_to_json(lua_State *L, int idx, struct jbuf *b, int depth, char *err,
                     size_t errsz);

#endif
