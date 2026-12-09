#!/bin/sh
# lua_flags.sh - where the Lua 5.4 the plugin host links is, on this venue.
#
# The tree's own build comes first: the release sources.lock pins, built for
# the workstation by tools/build/lua_build.sh host. Else the system's
# liblua5.4, as pkg-config names it. A venue with neither cannot build the
# host, and the ledger names that need (lua): the runner says SKIP and the
# module skips.
#
# Sourced, not run. Sets LUA_CFLAGS and LUA_LIBS, and returns nonzero when
# there is no Lua. lua_stage DIR then copies the headers of the tree's own
# build under DIR and points LUA_CFLAGS at the copy.
lua_flags() {
    LUA_INCLUDE_DIR=
    if [ -f "$ROOT/_local/build/lua/host/liblua.a" ]; then
        LUA_INCLUDE_DIR="$ROOT/_local/build/lua/host/include"
        LUA_CFLAGS="-I$LUA_INCLUDE_DIR"
        LUA_LIBS="$ROOT/_local/build/lua/host/liblua.a"
        return 0
    fi
    if command -v pkg-config > /dev/null 2>&1 && pkg-config lua5.4 > /dev/null 2>&1; then
        LUA_CFLAGS=$(pkg-config --cflags lua5.4)
        LUA_LIBS=$(pkg-config --libs lua5.4)
        return 0
    fi
    return 1
}

# lua_stage DIR: the headers the tree's own build has, copied under DIR, and
# LUA_CFLAGS pointed at the copy. Where _local/ is a link into a slow mount -
# v5t's venue keeps it on the 9p tree - the compiler asks that directory for
# every include of every translation unit on the command line, and each ask
# is a round trip: nine units cost 2.7 s and the copy makes it under a second
# (2026-12-05). A Lua found another way, on the venue's own disk, is left.
# The suite's own trap removes DIR with its venue.
lua_stage() {
    [ -n "$LUA_INCLUDE_DIR" ] || return 0
    mkdir -p "$1/include"
    cp "$LUA_INCLUDE_DIR"/*.h "$1/include/" || return 0
    LUA_CFLAGS="-I$1/include"
}
