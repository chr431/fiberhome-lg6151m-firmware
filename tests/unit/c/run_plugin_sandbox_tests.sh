#!/bin/sh
# Build and run the plugin sandbox tests: the confinement of ADR-0054, for real.
#
# The runner's own package path is driven end to end - the link document, the
# package, the sandbox, the protocol - first with a probe host, then with the
# host the image ships and a package of Lua. The probe reports, in the run's
# note, what it can see and do from inside: its identity, its root, its
# descriptors, its limits. And for each thing a plugin may not do, whether it
# was stopped: a probe that is stopped never reports, and the run's reason word
# says which stop it was. The shipped host then runs a Lua package in the same
# sandbox: what it is told (the document's settings, a default, the secret
# files, the state), what ends its run (each limit by its name), and that no
# form of its secret reaches a word the runner writes.
#
# The venue needs the privilege to build the namespaces and to set the
# filters - root, on a workstation - and a Lua for the shipped host. The
# ledger names both needs (sandbox, lua), and the module skips where the venue
# does not meet them.
# Usage: tests/unit/c/run_plugin_sandbox_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5uplink -I$ROOT/src/v5plugin"

checks=0
failures=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); failures=$((failures + 1)); printf 'FAIL %s\n' "$*"; }
summary() { printf 'test_v5plugin_sandbox: %d checks, %d failures\n' "$checks" "$failures"; }

# A venue without the privilege cannot judge the sandbox at all, and says so
# instead of passing (the module names the need: sandbox). The host the image
# ships is Lua's, and a venue without a Lua cannot build it either (need: lua).
if [ "$(id -u)" != 0 ]; then
    printf 'test_v5plugin_sandbox: SKIP the venue cannot build the sandbox (no privilege for namespaces and mounts)\n'
    summary
    exit 0
fi
. "$ROOT/tests/unit/c/lua_flags.sh"
if ! lua_flags; then
    printf 'test_v5plugin_sandbox: SKIP the venue has no Lua 5.4 for the host (need: lua)\n'
    summary
    exit 0
fi
# The runner links OpenSSL for its broker, as build_net.sh does.
. "$ROOT/tests/unit/c/openssl_flags.sh"
if ! openssl_flags; then
    printf 'test_v5plugin_sandbox: SKIP the venue has no OpenSSL for the broker in v5uplink (need: openssl)\n'
    summary
    exit 0
fi

mkdir -p "$OUT"
lua_stage_dir=$(mktemp -d "${TMPDIR:-/tmp}/plugin-lua.XXXXXX")
lua_stage "$lua_stage_dir"
# The three builds go together: two of them are a static C library, and the
# loop's budget pays for the waits, not for the compiles. This runner's sleep
# budget is 900 ms, not the image's 10 s: the sleep rules are judged below in
# half a second of real time, and the loop waits for nobody.
# shellcheck disable=SC2086
"$CC" $CFLAGS -DUPLINK_SLEEP_MS=900 $INC "$ROOT/src/v5uplink/v5uplink.c" "$ROOT/src/v5uplink/uplinkdoc.c" \
    "$ROOT/src/v5uplink/uplinkplan.c" "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5uplink/pluginseccomp.c" "$ROOT/src/v5uplink/pluginsandbox.c" "$ROOT/src/v5uplink/pluginmanifest.c" \
    "$ROOT/src/v5uplink/pluginredact.c" "$ROOT/src/v5uplink/pluginbroker.c" \
    "$ROOT/src/common/lg_codec.c" \
    "$ROOT/src/v5netd/netjson.c" "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_ipc.c" \
    "$ROOT/src/common/lg_json.c" $SSL_CFLAGS $SSL_LIBS -o "$OUT/v5uplink-host" &
pids="$!"
# The probe host is static: its root has no loader, and neither does the host
# the image ships.
# shellcheck disable=SC2086
"$CC" $CFLAGS -static $INC "$ROOT/tests/unit/c/plugin_probe_host.c" \
    "$ROOT/src/v5uplink/pluginproto.c" "$ROOT/src/v5uplink/pluginseccomp.c" \
    "$ROOT/src/v5netd/netjson.c" "$ROOT/src/common/lg_util.c" -o "$OUT/plugin-probe-host" &
pids="$pids $!"
# The shipped host, static: the whole of it, with the Lua the venue has.
# shellcheck disable=SC2086
"$CC" $CFLAGS -static $INC "$ROOT/src/v5plugin/pluginhost.c" "$ROOT/src/v5plugin/pluginv5.c" \
    "$ROOT/src/v5uplink/pluginproto.c" "$ROOT/src/v5uplink/pluginseccomp.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" "$ROOT/src/v5netd/netjson.c" \
    "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_hash.c" "$ROOT/src/common/lg_codec.c" \
    $LUA_CFLAGS $LUA_LIBS -lm -o "$OUT/v5plugin-host" &
pids="$pids $!"
for pid in $pids; do
    if ! wait "$pid"; then
        echo "a build failed"
        exit 1
    fi
done
RUNNER="$OUT/v5uplink-host"

venue=$(mktemp -d "${TMPDIR:-/tmp}/plugin-sandbox.XXXXXX")
# The plugin's account must reach the host binary through its path, as it does
# through /usr/sbin on the image; mktemp makes a directory 0700.
chmod 755 "$venue"
trap 'rm -rf "$venue" "$lua_stage_dir"' EXIT
mkdir -p "$venue/plugins/probe" "$venue/etc" "$venue/run"
# Plain files in a plain filesystem, root's: what the host is on the image.
cp "$OUT/plugin-probe-host" "$venue/probe-host"
cp "$OUT/v5plugin-host" "$venue/v5plugin-host"
MANIFEST='{"schema":"v5.uplink.plugin.v1","id":"probe","name":"Probe","version":"1.2.3","entry":"main.lua","fields":[{"key":"probe","type":"string","label":{"en":"Probe"},"required":true},{"key":"strict","type":"boolean","label":{"en":"Strict"},"required":true}]}'
printf '%s' "$MANIFEST" > "$venue/plugins/probe/plugin.json"
printf '%s\n' '-- probe package' 'return nil' > "$venue/plugins/probe/main.lua"

STATE=$venue/run/wan.state

# run PROBE STRICT [ARGS...]: one run with the probe host. Sets rc.
run() {
    _probe=$1
    _strict=$2
    shift 2
    printf '%s' "{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"none\"},\"login\":{\"mode\":\"plugin\",\"plugin\":\"probe\",\"settings\":{\"probe\":\"$_probe\",\"strict\":$_strict}}}}}" \
        > "$venue/etc/uplink.json"
    rm -f "$STATE"
    rc=0
    "$RUNNER" run --doc "$venue/etc/uplink.json" --plugins-dir "$venue/plugins" \
        --run-dir "$venue/run" --log "$venue/audit.log" --state-socket "$venue/no.sock" \
        --host "$venue/probe-host" --plug-uid 65534 --plug-gid 65534 --bearer 10.0.0.0/28 \
        --sysfs "$venue/sysfs" "$@" >/dev/null 2>&1 || rc=$?
}

check() { # check NAME EXPECTED ACTUAL
    ok
    if [ "$2" != "$3" ]; then
        bad "$1: expected [$2] got [$3]"
    fi
}
state_has() { # state_has NAME PIECE
    ok
    if ! grep -qF -- "$2" "$STATE" 2>/dev/null; then
        bad "$1: the state file does not say [$2]: $(cat "$STATE" 2>/dev/null)"
    fi
}
note_has() { # note_has NAME PIECE
    ok
    _note=$(sed -n 's/.*"note":"\([^"]*\)".*/\1/p' "$STATE" 2>/dev/null)
    case "$_note" in
        *"$2"*) ;;
        *) bad "$1: the note is [$_note], not [$2]" ;;
    esac
}
note_lacks() { # note_lacks NAME PIECE
    ok
    _note=$(sed -n 's/.*"note":"\([^"]*\)".*/\1/p' "$STATE" 2>/dev/null)
    case "$_note" in
        *"$2"*) bad "$1: the note is [$_note] and carries [$2]" ;;
    esac
}

# --- what the host is -------------------------------------------------------
run id false
check "the identity run is ok" 0 "$rc"
state_has "the identity run's state" '"state":"ok"'
state_has "the plugin's version is the manifest's" '"version":"1.2.3"'
note_has "the account, PID 1 of its own namespace, a UTS of its own, no environment" \
    "uid=65534 euid=65534 gid=65534 pid=1 host=v5plug env=0"

run root false
check "the root run is ok" 0 "$rc"
# A directory's walk has its filesystem's order (the box's tmpfs lists the
# manifest first, the host's lists the entry first): the set is the finding.
_root=$(sed -n 's/.*root=\([^ ]*\) .*/\1/p' "$STATE" 2>/dev/null)
case "$_root" in
    "main.lua,plugin.json"|"plugin.json,main.lua") ok ;;
    *) bad "the root holds the package's text and nothing else: the note's root list is [$_root]" ;;
esac
note_has "the system's files are not reachable" "etc=No such file or directory"

run write false
check "the write run is ok" 0 "$rc"
note_has "a file cannot be made in the root" "write=Read-only file system"

run read false
check "the read run is ok" 0 "$rc"
note_has "the package's own text is readable" "read=-- probe package"

run limits false
check "the limits run is ok" 0 "$rc"
note_has "the limits are the design's" "fsize=0 as=33554432 cpu=10 nofile=64"

# Every number from 0 to 15 is asked of the kernel, closed ones too: under
# musl each closed number costs one more ask, F_GETFD (see getfd below).
run fds false
check "the descriptors run is ok" 0 "$rc"
note_has "four descriptors: nothing three times, and the channel" "fds=0,1,2,3"

# --- what stops a plugin ----------------------------------------------------
for p in socket fork kill; do
    run "$p" false
    check "$p: the run fails" 1 "$rc"
    state_has "$p: the state is failed" '"state":"failed"'
    state_has "$p: the reason names the stop" 'forbidden'
    state_has "$p: the host was killed by the filter" '"exit":159'
    note_lacks "$p: nothing was reported" "$p="
done

# Under the start layer there is nothing to exec; under the host layer the
# call itself is stopped.
run exec false
check "exec under the start layer: the run is ok" 0 "$rc"
note_has "exec under the start layer finds nothing" "exec=No such file or directory"
run exec true
check "exec under the host layer: the run fails" 1 "$rc"
state_has "exec under the host layer is forbidden" 'forbidden'

# Under the host layer, write goes to the channel alone.
run shout true
check "a write past the channel: the run fails" 1 "$rc"
state_has "a write past the channel is forbidden" 'forbidden'
run shout false
check "a write to a null descriptor under the start layer: the run is ok" 0 "$rc"
note_has "the start layer lets a null descriptor be written" "shout=1"

# The host layer leaves the host its own work: reading its text, and the
# channel it answers on.
run read true
check "under the host layer the text is still readable" 0 "$rc"
note_has "under the host layer: the package's text" "read=-- probe package"
# A script is read through the C library's stdio - a line and a block, with
# two asks of fcntl in musl (by readv for the block). Those pass, and no
# other ask does; nor does any other prctl than the pair that stacks a filter.
run stdio true
check "under the host layer stdio reads the text" 0 "$rc"
note_has "under the host layer: the line" "stdio=-- probe package"
note_has "and the block after it" "rest=return nil"
note_has "the flags and the close-on-exec mark pass" "fcntl=ok,0"
run fcntl true
check "another fcntl is stopped" 1 "$rc"
state_has "another fcntl is forbidden" 'forbidden'
run fcntl false
check "another fcntl is stopped under the start layer too" 1 "$rc"
state_has "another fcntl is forbidden under the start layer" 'forbidden'
run prctl false
check "another prctl is stopped" 1 "$rc"
state_has "another prctl is forbidden" 'forbidden'
# musl's fstat is a fstatat on an empty path, and when that answers EBADF it
# asks fcntl(F_GETFD) whether the descriptor is bad at all. The box's libc
# made the fds probe die on signal 31 at its first closed number (2026-12-05,
# alpha.43.dev.7); glibc never asks, so the ask is made here by itself.
run getfd true
check "F_GETFD passes under the host layer" 0 "$rc"
note_has "the descriptor's close-on-exec mark is read" "getfd=0"
run getfd false
check "F_GETFD passes under the start layer too" 0 "$rc"
note_has "under the start layer too" "getfd=0"

# --- how a run ends ---------------------------------------------------------
run hang false --timeout-ms 700
check "a run that does not finish fails" 1 "$rc"
state_has "the deadline kills the host" '"exit":137'
state_has "the deadline is the reason" 'deadline'

run exit false
check "a host that says nothing fails" 1 "$rc"
state_has "no result is the reason" 'no_result'

# --- the protocol's bound ---------------------------------------------------
run biglen false
check "a record the host cannot send is not an error of the run" 0 "$rc"
note_has "the protocol refuses a record over the bound" "biglen=Message too long"
run bigsend false
check "a record over the bound fails the run" 1 "$rc"
state_has "a record over the bound is named" 'record_too_large'

# --- the host the image ships: a package of text, run confined -------------
# From here the host is the image's own and the plugin is Lua. The package says
# by a setting (probe) which case it plays, so that one package is every case.
# What is judged is what the runner writes - the state file, the audit log,
# stderr - for none of it may carry the secret in a form a portal asks for.
LUA=$venue/plugins/lua
SECRETS=$venue/secrets
PSTATE=$SECRETS/uplink/wan/lua/.state
PLAN=$venue/run/wan.plan.json
mkdir -p "$LUA" "$SECRETS/uplink/wan/lua"
cat > "$LUA/plugin.json" <<'EOF'
{"schema": "v5.uplink.plugin.v1", "id": "lua", "name": "Lua", "version": "0.0.1",
 "entry": "main.lua",
 "fields": [
  {"key": "probe", "type": "string", "label": {"en": "Probe"}, "required": true},
  {"key": "username", "type": "string", "label": {"en": "User name"}, "required": true},
  {"key": "password", "type": "password", "label": {"en": "Password"}, "required": true},
  {"key": "session_ttl_s", "type": "integer", "label": {"en": "Session lifetime (s)"},
   "min": 60, "max": 3600, "default": 600}
 ]}
EOF
cat > "$LUA/main.lua" <<'EOF'
-- The suite's package: what it does is named by its setting "probe".
local cfg = v5.config

if cfg.probe == "facts" then
  local link = v5.link()
  v5.log("ttl=" .. cfg.session_ttl_s .. " user=" .. cfg.username .. " link=" .. link.device)
  v5.log("state=" .. v5.code.json(v5.get_state()))
  return v5.plan{ ttl_s = cfg.session_ttl_s }
elseif cfg.probe == "secret" then
  v5.log("plain " .. cfg.password)
  v5.log("pct " .. v5.code.url_encode(cfg.password))
  v5.log("b64 " .. v5.code.base64(cfg.password))
  v5.log("hex " .. v5.code.hex(cfg.password))
  return v5.plan{ ttl_s = 120, note = "note " .. cfg.password }
elseif cfg.probe == "fail" then
  return v5.fail("the portal said no for " .. cfg.password)
elseif cfg.probe == "error" then
  error("boom " .. cfg.password)
elseif cfg.probe == "longline" then
  v5.log(string.rep("x", 190) .. cfg.password .. " tail")
  return v5.plan{ ttl_s = 60 }
elseif cfg.probe == "keep" then
  v5.set_state({ token = "tok-" .. cfg.username })
  return v5.fail("kept anyway")
elseif cfg.probe == "nologs" then
  for i = 1, 65 do v5.log("line " .. i) end
  return v5.plan{ ttl_s = 60 }
elseif cfg.probe == "bigstate" then
  v5.set_state({ big = string.rep("s", 5000) })
  return v5.plan{ ttl_s = 60 }
elseif cfg.probe == "sleep" then
  -- Two sleeps of 500 ms, against a budget of 900: the second is past it.
  v5.sleep(500)
  v5.sleep(500)
  return v5.plan{ ttl_s = 60 }
elseif cfg.probe == "sleepleft" then
  -- One sleep within the budget (800 of 900), past the time the run has left.
  v5.sleep(800)
  return v5.plan{ ttl_s = 60 }
elseif cfg.probe == "http" then
  -- A capability the manifest does not declare is refused at run time.
  local ok, why = pcall(v5.http.get, "http://192.0.2.1/")
  v5.log("http=" .. tostring(ok) .. " " .. tostring(why))
  return v5.plan{ ttl_s = 60 }
elseif cfg.probe == "loop" then
  while true do end
elseif cfg.probe == "prose" then
  -- A plan in words is not a plan: the old path's stdout carried prose, and a
  -- package hands over a table or nothing.
  return v5.plan("the plan is: an address, a gateway, a metric")
elseif cfg.probe == "bigplan" then
  return v5.plan{ ttl_s = 60, note = string.rep("x", 5000) }
elseif cfg.probe == "keysecret" then
  local t = { ttl_s = 60 }
  t[cfg.password] = 1
  return v5.plan(t)
end
EOF
# The forms the secret takes, as the tools of the venue write them. (The
# name is not the leak gate's generic shape: a word for a secret, an equals
# sign, six characters.)
FIXTURE_PW='fix+ture@pw'
S_PCT='fix%2Bture%40pw'
S_B64=$(printf '%s' "$FIXTURE_PW" | base64 | tr -d '\n')
S_HEX=$(printf '%s' "$FIXTURE_PW" | od -An -tx1 | tr -d ' \n')
printf '%s' "$FIXTURE_PW" > "$SECRETS/uplink/wan/lua/password"

# runlua PROBE MORE-SETTINGS [ARGS...]: one run of the Lua package.
# MORE-SETTINGS is the rest of the settings object, after username; ARGS go to
# the runner after its own fixed ones. Sets rc.
runlua() {
    _probe=$1
    _more=$2
    shift 2
    printf '%s' "{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"none\"},\"login\":{\"mode\":\"plugin\",\"plugin\":\"lua\",\"settings\":{\"probe\":\"$_probe\",\"username\":\"alice\"$_more}}}}}" \
        > "$venue/etc/uplink.json"
    rm -f "$STATE" "$venue/run.out" "$PLAN"
    : > "$venue/audit.log"
    rc=0
    "$RUNNER" run --doc "$venue/etc/uplink.json" --plugins-dir "$venue/plugins" \
        --run-dir "$venue/run" --log "$venue/audit.log" --state-socket "$venue/no.sock" \
        --host "$venue/v5plugin-host" --plug-uid 65534 --plug-gid 65534 --bearer 10.0.0.0/28 \
        --sysfs "$venue/sysfs" --secrets-dir "$SECRETS" "$@" > "$venue/run.out" 2>&1 || rc=$?
}
audit_has() { # audit_has NAME PIECE
    ok
    if ! grep -qF -- "$2" "$venue/audit.log" 2>/dev/null; then
        bad "$1: the audit log does not say [$2]"
    fi
}
reason_has() { # reason_has NAME PIECE
    ok
    if ! grep -qF -- "$2" "$STATE" 2>/dev/null; then
        bad "$1: the state file does not say [$2]: $(cat "$STATE" 2>/dev/null)"
    fi
}
nowhere() { # nowhere NAME: no form of the secret is in anything the runner wrote
    ok
    for form in "$FIXTURE_PW" "$S_PCT" "$S_B64" "$S_HEX"; do
        for f in "$venue/audit.log" "$STATE" "$PLAN" "$venue/run.out" "$PSTATE"; do
            if [ -f "$f" ] && grep -qF -- "$form" "$f"; then
                bad "$1: [$form] is in $f"
            fi
        done
    done
}

# --- it runs, confined, and is told what the document and its files say ----
runlua facts ""
check "the shipped host runs the package: the run is ok" 0 "$rc"
state_has "a session plan is the plugin's word" '"state":"ok"'
audit_has "the default is the plugin's, and the document's value, and the link's" \
    'log=ttl=600 user=alice link=eth1'
audit_has "a first run is told no state" 'log=state={}'
nowhere "facts"

# --- redaction: every form of the secret, in every place a word is written --
runlua secret ""
check "the run is ok" 0 "$rc"
audit_has "the secret itself, in a log line" 'log=plain ****'
audit_has "percent-encoded, as curl writes it" 'log=pct ****'
audit_has "base64" 'log=b64 ****'
audit_has "hex" 'log=hex ****'
ok
if ! grep -qF '"note":"note ****"' "$STATE"; then
    bad "the plan's note is redacted: $(cat "$STATE" 2>/dev/null)"
fi
nowhere "secret"

runlua fail ""
check "a failure fails the run" 1 "$rc"
reason_has "the reason is the plugin's word, redacted" 'the portal said no for ****'
nowhere "fail"

runlua error ""
check "an error fails the run" 1 "$rc"
reason_has "an error's first line is the reason, redacted" 'boom ****'
nowhere "error"

runlua longline ""
check "the run is ok" 0 "$rc"
audit_has "a secret at the cut of a 200-byte line is gone, not cut in two" \
    "log=$(printf '%190s' '' | tr ' ' x)**** tai"
nowhere "longline"

# --- the state: kept like a secret, and told to the next run ----------------
rm -f "$PSTATE"
runlua keep ""
check "the run fails on the plugin's word" 1 "$rc"
ok
if [ "$(cat "$PSTATE" 2>/dev/null)" != '{"token":"tok-alice"}' ]; then
    bad "the state the plugin set is kept: [$(cat "$PSTATE" 2>/dev/null)]"
fi
ok
if [ "$(stat -c %a "$PSTATE" 2>/dev/null)" != "600" ]; then
    bad "the state is kept like a secret, 0600: [$(stat -c %a "$PSTATE" 2>/dev/null)]"
fi
runlua facts ""
audit_has "the next run is told the state" 'log=state={"token":"tok-alice"}'

# --- the limits, each by its name -------------------------------------------
runlua nologs ""
check "the 65th line ends the run" 1 "$rc"
reason_has "the log limit is named" 'log_refused'
ok
_lines=$(grep -c ' log=' "$venue/audit.log" 2>/dev/null)
if [ "$_lines" != "64" ]; then
    bad "64 lines were written and no more: [$_lines]"
fi

runlua bigstate ""
check "a state over 4 KiB ends the run" 1 "$rc"
reason_has "the state limit is named" 'state_refused'

runlua sleep ""
check "a sleep past the run's sleep budget ends the run" 1 "$rc"
reason_has "the sleep limit is named, with the budget" 'sleep_refused: the run may sleep 900 ms in all'
runlua sleepleft "" --timeout-ms 700
check "a sleep past the time the run has left ends the run" 1 "$rc"
reason_has "the reason says it is the time that is short" 'ms left, and none to sleep'

runlua http ""
check "a call to a capability not declared is refused, and caught" 0 "$rc"
audit_has "the refusal names the manifest" \
    'log=http=false http_refused: the manifest does not declare the http capability'

runlua loop ""
check "an endless loop ends the run" 1 "$rc"
reason_has "the step budget is named" 'budget_instructions'

runlua prose ""
check "a plan in words fails the run" 1 "$rc"
state_has "a plan in words is a failure, not a plan" '"state":"failed"'
reason_has "the reason is the error's first line" "bad argument #1 to 'plan' (table expected, got string)"
runlua bigplan ""
check "a plan over its size fails the run" 1 "$rc"
state_has "a plan over its size is a failure" '"state":"failed"'
reason_has "the size is named" 'plan_refused: a plan is at most'

runlua keysecret ""
check "an unknown plan key carrying the secret is rejected" 1 "$rc"
state_has "an unknown plan key is rejected" '"state":"rejected"'
nowhere "unknown plan key carrying the secret"

# --- the secret files and the document's settings ---------------------------
mv "$SECRETS/uplink/wan/lua/password" "$venue/password.away"
runlua facts ""
check "a password that is not set fails the run before anything starts" 1 "$rc"
reason_has "the reason names the password" 'the password password is not set'
printf '%s\n' "$FIXTURE_PW" > "$SECRETS/uplink/wan/lua/password"
runlua secret ""
check "a secret file with a newline at its end is the secret" 0 "$rc"
nowhere "secret, from a file with a newline"

runlua facts ',"nope":1'
check "a setting the manifest does not declare fails the run" 1 "$rc"
reason_has "the reason is the manifest's" 'do not suit the manifest'
runlua facts ',"password":"in-the-document"'
check "a password in the document fails the run" 1 "$rc"
reason_has "and the reason says where a password lives" 'a password is never in the document'

# --- a package that stops validating is absent ------------------------------
PKG=$venue/plugins/probe
mv "$PKG/plugin.json" "$venue/plugin.json.away"
run id false
check "a package without its manifest is absent" 0 "$rc"
state_has "absent, not failed" '"state":"absent"'
state_has "the reason names the manifest" 'plugin.json is missing'
ok
if ! grep -qF 'state=absent' "$venue/audit.log" 2>/dev/null; then
    bad "the audit row says absent"
fi
mv "$venue/plugin.json.away" "$PKG/plugin.json"

printf 'not part of a package\n' > "$PKG/extra.txt"
run id false
check "a package with another file is absent" 0 "$rc"
state_has "the reason names the file" 'not part of a package'
rm -f "$PKG/extra.txt"

ln -s main.lua "$PKG/link.lua"
run id false
check "a package with a link is absent" 0 "$rc"
state_has "the reason names the link" 'symlink'
rm -f "$PKG/link.lua"

printf '%s' '{"schema":"v5.uplink.plugin.v1","id":"other","version":"1.2.3"}' > "$PKG/plugin.json"
run id false
check "a manifest with another id is absent" 0 "$rc"
state_has "the reason names the id" 'its id is not'
printf '%s' "$MANIFEST" > "$PKG/plugin.json"

mv "$PKG/main.lua" "$venue/main.lua.away"
run id false
check "a package with no Lua is absent" 0 "$rc"
state_has "the reason names the Lua" 'no Lua file'
mv "$venue/main.lua.away" "$PKG/main.lua"

# Nothing of the sandbox's is left in the run directory.
ok
if [ -e "$venue/run/.plugroot" ]; then
    bad "the sandbox's root directory was left behind"
fi

summary
[ "$failures" -eq 0 ]
