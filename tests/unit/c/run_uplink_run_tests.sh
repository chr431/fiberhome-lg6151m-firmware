#!/bin/sh
# End to end: the real v5uplink binary, a link document, a stub hook, and the
# files it writes.
#
# The plan contract and the document's rules have their own C tests; this one
# runs the program the way the boot script does - a document under an etc
# directory, a hook under a plugins directory, the link's files under a run
# directory, an audit row - and asserts on what lands on disk. No kernel, no
# device: every path is inside a temp directory.
# Usage: tests/unit/c/run_uplink_run_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}

if [ "$(id -u)" != 0 ]; then
    printf 'test_v5uplink_run: SKIP the venue cannot build the plugin sandbox (need: sandbox)\n'
    printf 'test_v5uplink_run: 0 checks, 0 failures\n'
    exit 0
fi

# A suite's own binary directory, never the shared OUT: the sandbox suite
# builds a runner at the same time, and two writers to one path raced when the
# tiers split (2026-12-05: exit 126 part-way through this suite).
BIN=$(mktemp -d "${TMPDIR:-/tmp}/uplink-run-bin.XXXXXX")
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5uplink"

# The runner's broker speaks TLS (ADR-0054), so the binary links OpenSSL:
# the system's, as pkg-config names it. A venue with none cannot build it
# (need: openssl), and says so instead of passing.
. "$ROOT/tests/unit/c/openssl_flags.sh"
if ! openssl_flags; then
    printf 'test_v5uplink_run: SKIP the venue has no OpenSSL for the broker in v5uplink (need: openssl)\n'
    printf 'test_v5uplink_run: 0 checks, 0 failures\n'
    exit 0
fi

mkdir -p "$BIN"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/src/v5uplink/v5uplink.c" "$ROOT/src/v5uplink/uplinkdoc.c" \
    "$ROOT/src/v5uplink/uplinkplan.c" "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5uplink/pluginseccomp.c" "$ROOT/src/v5uplink/pluginsandbox.c" "$ROOT/src/v5uplink/pluginmanifest.c" \
    "$ROOT/src/v5uplink/pluginredact.c" "$ROOT/src/v5uplink/pluginbroker.c" \
    "$ROOT/src/common/lg_codec.c" \
    "$ROOT/src/v5netd/netjson.c" "$ROOT/src/common/lg_util.c" \
    "$ROOT/src/common/lg_ipc.c" "$ROOT/src/common/lg_json.c" \
    $SSL_CFLAGS $SSL_LIBS -o "$BIN/v5uplink-host"
"$CC" $CFLAGS -static $INC "$ROOT/tests/unit/c/plugin_plan_host.c"     "$ROOT/src/v5uplink/pluginproto.c" "$ROOT/src/v5uplink/pluginseccomp.c"     "$ROOT/src/v5netd/netjson.c" "$ROOT/src/common/lg_util.c" -o "$BIN/plugin-plan-host"
TOOL="$BIN/v5uplink-host"
# The supervisor waits for the state bus before its first look, to carry
# the boot verdict: a venue with a bus that answers gives it that look at
# once, as a box does.
"$CC" $CFLAGS "$ROOT/tests/unit/c/uplink_sock_stub.c" -o "$BIN/uplink-sock-stub"

checks=0
failures=0
check() { # check NAME EXPECTED ACTUAL
    checks=$((checks + 1))
    if [ "$2" != "$3" ]; then
        failures=$((failures + 1))
        printf 'FAIL %s: expected [%s] got [%s]\n' "$1" "$2" "$3"
    fi
}
check_has() { # check_has NAME FILE PATTERN
    checks=$((checks + 1))
    if ! grep -qF -- "$3" "$2" 2>/dev/null; then
        failures=$((failures + 1))
        printf 'FAIL %s: %s does not contain [%s]\n' "$1" "$2" "$3"
    fi
}
check_lacks() { # check_lacks NAME FILE PATTERN
    checks=$((checks + 1))
    if grep -qF -- "$3" "$2" 2>/dev/null; then
        failures=$((failures + 1))
        printf 'FAIL %s: %s contains [%s] and should not\n' "$1" "$2" "$3"
    fi
}
check_absent() { # check_absent NAME FILE
    checks=$((checks + 1))
    if [ -e "$2" ]; then
        failures=$((failures + 1))
        printf 'FAIL %s: %s exists and should not\n' "$1" "$2"
    fi
}
check_count() { # check_count NAME FILE FIXED-STRING LINES
    _n=$(grep -cF -- "$3" "$2" 2>/dev/null || true)
    check "$1" "$4" "${_n:-0}"
}

venue=$(mktemp -d "${TMPDIR:-/tmp}/uplink-run.XXXXXX")
pids=
cleanup() {
    for _p in $pids; do kill "$_p" 2>/dev/null || true; done
    for _p in $pids; do wait "$_p" 2>/dev/null || true; done
    rm -rf "$venue"
    rm -rf "$BIN"
}
trap cleanup EXIT
mkdir -p "$venue/plugins"

mkven() { # mkven NAME: a tree with etc/, plugins/, run/ and a sysfs/ root
    mkdir -p "$venue/$1/etc" "$venue/$1/plugins" "$venue/$1/run" "$venue/$1/sysfs"
}
supervise() { # supervise VENUE: the resident half, with the state bus answering
    "$TOOL" supervise --doc "$1/etc/uplink.json" --plugins-dir "$venue/plugins"         --run-dir "$1/run" --log "$1/audit.log" --state-socket "$venue/state.sock"         --bearer 10.0.0.0/28 --sysfs "$1/sysfs" --host "$BIN/plugin-plan-host"         --plug-uid 65534 --plug-gid 65534 >/dev/null 2>&1 &
    pids="$pids $!"
}
tool() { # tool VENUE VERB [ARGS...]
    _v=$1
    _verb=$2
    shift 2
    "$TOOL" "$_verb" --doc "$_v/etc/uplink.json" --plugins-dir "$venue/plugins" \
        --run-dir "$_v/run" --log "$_v/audit.log" --state-socket "$_v/no.sock" \
        --bearer 10.0.0.0/28 --sysfs "$_v/sysfs" --host "$BIN/plugin-plan-host"         --plug-uid 65534 --plug-gid 65534 "$@"
}
doc() { # doc VENUE TEXT
    printf '%s' "$2" > "$1/etc/uplink.json"
}
rc_of() { # rc_of CMD...: the exit status of a command that must not stop the script
    _rc=0
    "$@" >/dev/null 2>&1 || _rc=$?
    printf '%s' "$_rc"
}

# One package; its `mode` setting chooses what the protocol host answers.
mkdir -p "$venue/plugins/fixture"
cat > "$venue/plugins/fixture/plugin.json" <<'JSON'
{"schema":"v5.uplink.plugin.v1","id":"fixture","name":"Fixture","version":"1.0.0","entry":"main.lua","capabilities":{},"fields":[{"key":"mode","type":"string","label":{"en":"Mode"},"required":true}]}
JSON
: > "$venue/plugins/fixture/main.lua"

HEAD='{"schema":"v5.uplink.doc.v1","links":{"wan":'
plugin_doc() { printf '%s%s%s' "$HEAD" '{"login":{"mode":"plugin","plugin":"fixture","settings":{"mode":"' "$1" '"}}}}}'; }
D_NET=$(plugin_doc net)
D_SESS=$(plugin_doc session)
D_FAIL=$(plugin_doc fail)
D_PROSE=$(plugin_doc prose)
D_SLOW=$(plugin_doc slow)
D_NONE=$HEAD'{}}}'
D_OFF='{"schema":"v5.uplink.doc.v1","links":{"wan":{"enable":false}}}'
D_PKG=$HEAD'{"login":{"mode":"plugin","plugin":"eap-md5"}}}}'
D_STATIC=$HEAD'{"address":{"mode":"static","address":"203.0.113.28","prefix":25,"gateway":"203.0.113.126"},"login":{"mode":"plugin","plugin":"fixture","settings":{"mode":"net"}}}}}'
D_BAD=$HEAD'{"login":{"mode":"plugin"}}}}'


# --- the supervisor --------------------------------------------------------
# Seven bounded runs, in parallel, each in its own tree. They start here, before
# the cases below, so their seconds overlap those cases; the verdict is taken
# at the end.
#  - boot: a fresh boot run; the supervisor must continue its cadence, not
#    repeat the login;
#  - gone: no boot run, so the first look logs in; then the document loses its
#    login, and the supervisor withdraws once and falls silent;
#  - fail: a hook that fails; the next try backs off to twice the minimum;
#  - sess: a session plan; the next run is at half its ttl.
for n in boot gone fail sess newer off early; do mkven "sup-$n"; done
"$BIN/uplink-sock-stub" "$venue/state.sock" "$venue/state.log" >/dev/null 2>&1 &
pids="$pids $!"
S=$venue/sup-boot
doc "$S" "$D_NET"
tool "$S" run --event boot >/dev/null 2>&1
supervise "$S"
F=$venue/sup-fail
doc "$F" "$D_FAIL"
supervise "$F"
E=$venue/sup-sess
doc "$E" "$D_SESS"
supervise "$E"
G=$venue/sup-gone
doc "$G" "$D_NET"
supervise "$G"
#  - newer: a boot run, then the document written again - what the control
#    plane does before it restarts the service. The change is logged in at
#    once, not at the cadence and not behind the minimum spacing, which the
#    last run of another document does not earn;
#  - off: a login that ran and left a plan, switched off while nothing watched
#    it. The first look withdraws what it left, as a tick would have.
N=$venue/sup-newer
doc "$N" "$D_NET"
tool "$N" run --event boot >/dev/null 2>&1
doc "$N" "$D_NET"
supervise "$N"
O=$venue/sup-off
doc "$O" "$D_NET"
tool "$O" run >/dev/null 2>&1
doc "$O" "$D_NONE"
supervise "$O"
#  - early: a boot before the time is set. The box has no clock of its own: the
#    boot run stamps the state seconds after the epoch, and the document on
#    /data keeps the date it was written on. That is not a change - the boot
#    run read that very document - so nothing is owed at the first look
#    (alpha.43.dev.8 logged in twice at every boot, 2026-12-05). This venue's
#    clock is the real one, so the same order - the document stamped later
#    than the clock, the state the clock's own - is made by dating the
#    document a day ahead.
A=$venue/sup-early
doc "$A" "$D_NET"
touch -d "@$(( $(date +%s) + 86400 ))" "$A/etc/uplink.json"
tool "$A" run --event boot >/dev/null 2>&1
supervise "$A"
# The first look runs at once when there is no boot run to continue.
i=0
while [ ! -s "$G/audit.log" ] && [ "$i" -lt 40 ]; do
    sleep 0.1
    i=$((i + 1))
done
check_has "the supervisor's first run is a timer run" "$G/audit.log" 'why=timer'
check_has "the cadence is the document's" "$G/run/wan.state" '"next_in_s":300'
# Now the login goes away.
doc "$G" "$D_NONE"
swapped=$(date +%s%N)

mkven main
V=$venue/main
doc "$V" "$D_NET"

# --- a document names the login; the package's plan is the only thing believed ---
check "network plan exit" 0 "$(rc_of tool "$V" run)"
check_has "network plan file" "$V/run/wan.plan.json" '"schema":"v5.net.uplink.v1"'
check_has "network plan names the link's device" "$V/run/wan.plan.json" 'eth1'
check_has "network plan address" "$V/run/wan.plan.json" '"address":"203.0.113.10"'
check_has "network plan metric" "$V/run/wan.plan.json" '"metric":100'
check_has "network plan state" "$V/run/wan.state" '"state":"ok"'
check_has "the state names its link" "$V/run/wan.state" '"link":"wan"'
check_has "the state names its event" "$V/run/wan.state" '"why":"manual"'
check_has "the audit row names link and plugin" "$V/audit.log" 'link=wan plugin=fixture'
check_has "network plan audit" "$V/audit.log" 'state=ok'
check_has "network plan audit note" "$V/audit.log" 'note=logged in'
check_has "network plan audit plan" "$V/audit.log" 'plan=written'
check_has "network plan audit event" "$V/audit.log" 'why=manual'
check "status exit" 0 "$(rc_of tool "$V" status)"
tool "$V" status > "$V/status.json" 2>/dev/null
check_has "status schema" "$V/status.json" '"schema":"v5.uplink.status.v2"'
check_has "status says where the document is" "$V/status.json" '"doc_source":"document"'
check_has "status names the login" "$V/status.json" '"plugin":"fixture"'
check_has "status carries the last run" "$V/status.json" '"last":{"state":"ok"'

# The event is the caller's word for why the run happened, and only five words.
check "boot event exit" 0 "$(rc_of tool "$V" run --event boot)"
check_has "boot event in the state" "$V/run/wan.state" '"why":"boot"'
check_has "boot event in the audit" "$V/audit.log" 'why=boot'
# A row of the audit log is a line, for the page that tails it a row at a time.
check "two runs are two lines of the audit log" 2 "$(wc -l < "$V/audit.log")"
check "unknown event exit" 2 "$(rc_of tool "$V" run --event whenever)"

# The one link this image ships; another name is refused before anything runs.
rm -f "$V/run/wan.state"
check "unknown link exit" 2 "$(rc_of tool "$V" run --link wifi)"
check_absent "unknown link runs nothing" "$V/run/wan.state"
check_has "unknown link leaves the plan alone" "$V/run/wan.plan.json" '"address":"203.0.113.10"'

# A session plan installs nothing and must clear a plan left by the last round.
doc "$V" "$D_SESS"
check "session plan exit" 0 "$(rc_of tool "$V" run)"
check_absent "session plan removes the old plan" "$V/run/wan.plan.json"
check_has "session plan state" "$V/run/wan.state" '"valid_until"'
check_has "session plan audit" "$V/audit.log" 'plan=session'

# A failing package is a failed state, not a stale plan.
doc "$V" "$D_NET"
tool "$V" run >/dev/null 2>&1
doc "$V" "$D_FAIL"
check "failing package exit" 1 "$(rc_of tool "$V" run)"
check_has "failing package withdraws the address" "$V/run/wan.plan.json" '"withdrawn"'
check_has "failing package still owns its interface" "$V/run/wan.plan.json" '"interfaces":["eth1"]'
check_has "failing package declares no address" "$V/run/wan.plan.json" '"addresses":[]'
check_has "failing package installs no route" "$V/run/wan.plan.json" '"routes":[]'
check_has "failing package state" "$V/run/wan.state" '"state":"failed"'
check_has "failing package says withdrawn, not removed" "$V/audit.log" 'plan=withdrawn'
check_has "failing package reason" "$V/run/wan.state" 'no server answered'

# Prose is not a plan.
doc "$V" "$D_PROSE"
check "prose exit" 1 "$(rc_of tool "$V" run)"
check_has "prose state" "$V/run/wan.state" '"state":"rejected"'

# A package that hangs is killed at the deadline.
doc "$V" "$D_SLOW"
check "slow package exit" 1 "$(rc_of tool "$V" run --timeout-ms 500)"
check_has "slow package state" "$V/run/wan.state" '"state":"failed"'
check_has "slow package exit code" "$V/run/wan.state" '"exit":137'

# A package that is not there is absent, with the reason in the audit row - it
# never falls back to a hook with the same name.
doc "$V" "$D_NET"
tool "$V" run >/dev/null 2>&1
doc "$V" "$D_PKG"
check "package login exit" 0 "$(rc_of tool "$V" run --host /nonexistent/v5plugin)"
check_has "package login state" "$V/run/wan.state" '"state":"absent"'
check_has "package login reason" "$V/run/wan.state" 'eap-md5'
check_absent "package login drops the plan" "$V/run/wan.plan.json"

# No document and no older file: absent, and the port is left to the boot script.
mkven bare
check "no document exit" 0 "$(rc_of tool "$venue/bare" run)"
check_has "no document state" "$venue/bare/run/wan.state" '"state":"absent"'
check_absent "no document leaves no plan" "$venue/bare/run/wan.plan.json"

# A disabled link, or one with no login, says so and installs nothing.
doc "$V" "$D_NET"
tool "$V" run >/dev/null 2>&1
doc "$V" "$D_OFF"
check "disabled exit" 0 "$(rc_of tool "$V" run)"
check_has "disabled state" "$V/run/wan.state" '"state":"absent"'
check_absent "disabled leaves no plan" "$V/run/wan.plan.json"
doc "$V" "$D_NONE"
check "no login exit" 0 "$(rc_of tool "$V" run)"
check_has "no login state" "$V/run/wan.state" '"state":"absent"'

# A refused document is a login that cannot run: failed, and the plan goes.
doc "$V" "$D_NET"
tool "$V" run >/dev/null 2>&1
doc "$V" "$D_BAD"
check "refused document exit" 1 "$(rc_of tool "$V" run)"
check_has "refused document state" "$V/run/wan.state" '"state":"failed"'
check_has "refused document names the rule" "$V/run/wan.state" 'login.plugin'
check_absent "refused document drops the plan" "$V/run/wan.plan.json"

# --- the N-1 files: address adopted, no binary login ----------------------
mkven old
printf 'AUTHD_CMD=net-plan\nAUTH_USER=someone\n' > "$venue/old/etc/uplink.conf"
check "adopted conf exit" 0 "$(rc_of tool "$venue/old" run)"
check_has "adopted conf has no login" "$venue/old/run/wan.state" '"state":"absent"'
check_absent "adopted conf installs no plan" "$venue/old/run/wan.plan.json"
check_absent "run adopts in memory and writes no document" "$venue/old/etc/uplink.json"
tool "$venue/old" status > "$venue/old/status.json" 2>/dev/null
check_has "status says the document was adopted" "$venue/old/status.json" '"doc_source":"adopted"'

# --- uplink.pre: the boot path owns the port's addressing -------------------
# The link's .pre marker is S36wan saying "this port holds the operator's
# address". A withdrawal then has to leave the port alone: a withdrawal file
# would tell v5netd to reap an address the boot path installed.
doc "$V" "$D_FAIL"
: > "$V/run/wan.pre"
check "pre marker failing package exit" 1 "$(rc_of tool "$V" run)"
check_absent "pre marker leaves no withdrawal" "$V/run/wan.plan.json"
check_has "pre marker audit says kept" "$V/audit.log" 'plan=kept'
check_has "pre marker state is still failed" "$V/run/wan.state" '"state":"failed"'
rm -f "$V/run/wan.pre"

# --- a plan that is already on disk is not rewritten ------------------------
# A write is what makes v5netd reload, so a login that computes the same plan
# must not cost a reload - and a new generated_at would make the bytes differ.
doc "$V" "$D_NET"
tool "$V" run >/dev/null 2>&1
check_has "published plan is in the state" "$V/run/wan.state" '"addr":"203.0.113.10"'
first=$(cksum < "$V/run/wan.plan.json")
stamp=$(stat -c %Y "$V/run/wan.plan.json")
sleep 1
check "unchanged plan exit" 0 "$(rc_of tool "$V" run)"
check "unchanged plan not rewritten" "$stamp" "$(stat -c %Y "$V/run/wan.plan.json")"
check "unchanged plan bytes" "$first" "$(cksum < "$V/run/wan.plan.json")"
check_has "unchanged plan audit" "$V/audit.log" 'plan=unchanged'

# --- check: the control plane's question ------------------------------------
doc "$V" "$D_NET"
check "check takes a document" 0 "$(rc_of tool "$V" check)"
doc "$V" "$D_BAD"
_rc=0
tool "$V" check 2>"$V/check.err" >/dev/null || _rc=$?
check "check refuses a bad document" 1 "$_rc"
check_has "check names the rule" "$V/check.err" 'login.plugin'
check "check refuses a missing document" 1 "$(rc_of tool "$venue/bare" check)"

# --- render: the two files the boot chain reads -----------------------------
# A line of wan.env the document does not own - a comment, WAN_PREFER - is
# carried over as it was; a line it does own is replaced.
doc "$V" "$D_STATIC"
cat > "$V/etc/wan.env" <<ENV
# the operator's note
WAN_MODE=dhcp
WAN_PREFER=wire
ENV
check "render exit" 0 "$(rc_of tool "$V" render)"
check_has "rendered wan mode" "$V/etc/wan.env" 'WAN_MODE=static'
check_has "rendered wan address" "$V/etc/wan.env" 'WAN_ADDR=203.0.113.28/25'
check_has "rendered wan gateway" "$V/etc/wan.env" 'WAN_GW=203.0.113.126'
check_lacks "an owned line is replaced" "$V/etc/wan.env" 'WAN_MODE=dhcp'
check_has "a comment survives a render" "$V/etc/wan.env" "# the operator's note"
check_has "WAN_PREFER survives a render" "$V/etc/wan.env" 'WAN_PREFER=wire'
check_has "rendered login enable" "$V/etc/uplink.env" 'UPLINK_ENABLE=1'
check_has "rendered login plugin" "$V/etc/uplink.env" 'UPLINK_PLUGIN=fixture'
check_has "rendered login interval" "$V/etc/uplink.env" 'UPLINK_INTERVAL=300'
check "wan.env mode" 600 "$(stat -c %a "$V/etc/wan.env")"
check "uplink.env mode" 600 "$(stat -c %a "$V/etc/uplink.env")"
doc "$V" "$D_OFF"
check "render a disabled link" 0 "$(rc_of tool "$V" render)"
check_has "a disabled link has no login" "$V/etc/uplink.env" 'UPLINK_ENABLE=0'
check_lacks "a disabled link names no plugin" "$V/etc/uplink.env" 'UPLINK_PLUGIN='

# A tree with wan.env and uplink.conf and no document: render adopts the
# address, writes the document first, and deletes nothing. AUTHD_CMD is not read.
mkven mig
cat > "$venue/mig/etc/wan.env" <<'ENV'
WAN_MODE=static
WAN_ADDR=203.0.113.28/25
WAN_GW=203.0.113.126
WAN_METRIC=250
ENV
printf 'AUTHD_CMD=net-plan\nUPLINK_INTERVAL=120\nAUTH_USER=someone\n' > "$venue/mig/etc/uplink.conf"
check "migration render exit" 0 "$(rc_of tool "$venue/mig" render)"
check_has "migration wrote the document" "$venue/mig/etc/uplink.json" '"schema":"v5.uplink.doc.v1"'
check_has "migration kept the address" "$venue/mig/etc/uplink.json" '"address":"203.0.113.28"'
check_has "migration kept the prefix" "$venue/mig/etc/uplink.json" '"prefix":25'
check_has "migration kept the metric" "$venue/mig/etc/uplink.json" '"metric":250'
check_has "migration adopts no login" "$venue/mig/etc/uplink.json" '"mode":"none"'
check_lacks "migration carries no cadence without a login" "$venue/mig/etc/uplink.json" '"interval_s":120'
check_lacks "the old program's own keys are not adopted" "$venue/mig/etc/uplink.json" 'AUTH_USER'
check "document mode" 600 "$(stat -c %a "$venue/mig/etc/uplink.json")"
check "the old conf is still there" 0 "$(rc_of test -r "$venue/mig/etc/uplink.conf")"
check "the old wan.env is still there" 0 "$(rc_of test -r "$venue/mig/etc/wan.env")"
check_has "migration renders the default cadence" "$venue/mig/etc/uplink.env" 'UPLINK_INTERVAL=300'
check_has "migration kept the address in wan.env" "$venue/mig/etc/wan.env" 'WAN_ADDR=203.0.113.28/25'
check_has "one audit row says it adopted" "$venue/mig/audit.log" 'why=adopted'
check_count "exactly one row says it adopted" "$venue/mig/audit.log" 'why=adopted' 1
check_has "the audit row says what it adopted" "$venue/mig/audit.log" 'plan=adopted'
tool "$venue/mig" status > "$venue/mig/status.json" 2>/dev/null
check_has "after migration the document is the source" "$venue/mig/status.json" '"doc_source":"document"'
check "the migrated tree has no login to run" 0 "$(rc_of tool "$venue/mig" run)"
check_has "the migrated tree's state" "$venue/mig/run/wan.state" '"state":"absent"'

# Only an uplink.conf: still a document, with no address.
mkven conf-only
printf 'AUTHD_CMD=net-plan\n' > "$venue/conf-only/etc/uplink.conf"
check "conf-only render exit" 0 "$(rc_of tool "$venue/conf-only" render)"
check_has "conf-only document has no address" "$venue/conf-only/etc/uplink.json" '"mode":"none"'
check_has "conf-only uplink.env names no login" "$venue/conf-only/etc/uplink.env" 'UPLINK_ENABLE=0'

# Nothing to render from: nothing written, and not an error.
check "empty render exit" 0 "$(rc_of tool "$venue/bare" render)"
check_absent "empty render writes no document" "$venue/bare/etc/uplink.json"
check_absent "empty render writes no uplink.env" "$venue/bare/etc/uplink.env"

# A value the document cannot say is refused by the key's name, and nothing is
# adopted.
mkven stuck
printf 'WAN_MODE=static\nWAN_ADDR=203.0.113.28\nWAN_GW=203.0.113.126\n' > "$venue/stuck/etc/wan.env"
_rc=0
tool "$venue/stuck" render 2>"$venue/stuck/err" >/dev/null || _rc=$?
check "unadoptable render exit" 1 "$_rc"
check_has "unadoptable render names the key" "$venue/stuck/err" 'WAN_ADDR'
check_absent "unadoptable render writes no document" "$venue/stuck/etc/uplink.json"

# --- the supervisor's verdict ----------------------------------------------
# At least two looks after the login went: one to withdraw, the rest to prove
# the silence after it.
while [ $(( $(date +%s%N) - swapped )) -lt 2600000000 ]; do
    sleep 0.1
done
for _p in $pids; do kill "$_p" 2>/dev/null || true; done
for _p in $pids; do wait "$_p" 2>/dev/null || true; done
pids=

check_count "the boot run is not repeated" "$S/audit.log" 'link=wan' 1
check_count "the login ran once in the supervisor" "$G/audit.log" 'state=ok' 1
check_count "the lost login withdrew once" "$G/audit.log" 'state=absent' 1
check_has "the lost login's state" "$G/run/wan.state" '"state":"absent"'
check_absent "the lost login's plan is gone" "$G/run/wan.plan.json"
check_count "a failing package is not retried at once" "$F/audit.log" 'state=failed' 1
check_has "a failed run doubles the last wait" "$F/run/wan.state" '"next_in_s":30'
check_count "a session plan ran once" "$E/audit.log" 'plan=session' 1
check_has "a session plan renews at half its ttl" "$E/run/wan.state" '"next_in_s":90'
check_count "a document written since the last run is logged in at once" "$N/audit.log" 'link=wan' 2
check_count "a boot before the time is set does not log in twice" "$A/audit.log" 'link=wan' 1
check_has "the boot run's word stands" "$A/run/wan.state" '"why":"boot"'
check_has "by the cadence's own word, brought forward" "$N/run/wan.state" '"why":"timer"'
check_count "a login switched off under a stopped service withdraws once" "$O/audit.log" 'state=absent' 1
check_has "and its state says absent" "$O/run/wan.state" '"state":"absent"'
check_absent "and its plan is gone" "$O/run/wan.plan.json"
check_count "the withdrawal is a run, not a login" "$O/audit.log" 'link=wan' 2

printf 'test_v5uplink_run: %d checks, %d failures\n' "$checks" "$failures"
[ "$failures" -eq 0 ]
