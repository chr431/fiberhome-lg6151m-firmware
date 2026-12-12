#!/bin/sh
# The broker's half that speaks (ADR-0054, section 9): the real runner, the
# shipped Lua host in its sandbox, and a network of the suite's own making - a
# namespace with a loopback, and on it a resolver, an HTTP server, an HTTPS
# server with certificates made at run time, and a state bus
# (tests/unit/c/plugin_fakeportal.c). What is judged is what the plugin was
# handed and what the runner wrote: a request goes over the link's device to
# the address that was checked, with the name as Host and as SNI, resolved
# once; a redirect is an answer; a body is cut where a record ends; the clock
# rule; a certificate verified against the trust store, or named by its digest
# when the manifest asks for an unverified request; every destination the rule
# refuses, read from the model; the request budget; and no form of the secret
# in a word the runner writes, though the wire carried it.
#
# With --eap the network has a wire too (section 9.3): a pair of virtual
# devices, and an authenticator on the far end. What is judged there is the
# frame as it was on the wire: its header is the runner's and never the
# plugin's, a reply goes to the address the frame came from, the frames a
# supplicant must not be given are waited past, and the frames a run may send
# end it by their limit's name.
# Usage: tests/unit/c/run_pluginbroker_net_tests.sh [cc]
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
summary() { printf 'test_pluginbroker_net: %d checks, %d failures\n' "$checks" "$failures"; }

# The sandbox is the plugin's only form (need: sandbox), the host the image
# ships is Lua's (need: lua), and the broker links OpenSSL (need: openssl): a
# venue without one of them says so instead of passing.
if [ "$(id -u)" != 0 ]; then
    printf 'test_pluginbroker_net: SKIP the venue cannot build the sandbox (no privilege for namespaces and mounts)\n'
    summary
    exit 0
fi
. "$ROOT/tests/unit/c/lua_flags.sh"
if ! lua_flags; then
    printf 'test_pluginbroker_net: SKIP the venue has no Lua 5.4 for the host (need: lua)\n'
    summary
    exit 0
fi
. "$ROOT/tests/unit/c/openssl_flags.sh"
if ! openssl_flags; then
    printf 'test_pluginbroker_net: SKIP the venue has no OpenSSL for the broker in v5uplink (need: openssl)\n'
    summary
    exit 0
fi

venue=                            # the trap below removes it, made or not
lua_stage_dir=$(mktemp -d "${TMPDIR:-/tmp}/plugin-broker-lua.XXXXXX")
# KEEP=1 leaves the venue where it is, for a look by hand: it prints its path.
trap 'rm -rf "$lua_stage_dir"; [ "${KEEP:-}" = 1 ] || rm -rf "$venue"' EXIT
lua_stage "$lua_stage_dir"
mkdir -p "$OUT"
# Three builds go together: the loop's budget pays for the waits, not for the
# compiles. Each has a name of its own: the sandbox suite builds the same
# sources beside it, into $OUT, at the same time.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/src/v5uplink/v5uplink.c" "$ROOT/src/v5uplink/uplinkdoc.c" \
    "$ROOT/src/v5uplink/uplinkplan.c" "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5uplink/pluginseccomp.c" "$ROOT/src/v5uplink/pluginsandbox.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" \
    "$ROOT/src/v5uplink/pluginredact.c" "$ROOT/src/v5uplink/pluginbroker.c" \
    "$ROOT/src/common/lg_codec.c" \
    "$ROOT/src/v5netd/netjson.c" "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_ipc.c" \
    "$ROOT/src/common/lg_json.c" $SSL_CFLAGS $SSL_LIBS -o "$OUT/v5uplink-broker-host" &
pids="$!"
# shellcheck disable=SC2086
"$CC" $CFLAGS -static $INC "$ROOT/src/v5plugin/pluginhost.c" "$ROOT/src/v5plugin/pluginv5.c" \
    "$ROOT/src/v5uplink/pluginproto.c" "$ROOT/src/v5uplink/pluginseccomp.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" "$ROOT/src/v5netd/netjson.c" \
    "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_hash.c" "$ROOT/src/common/lg_codec.c" \
    $LUA_CFLAGS $LUA_LIBS -lm -o "$OUT/v5plugin-broker-host" &
pids="$pids $!"
# shellcheck disable=SC2086
"$CC" $CFLAGS $SSL_CFLAGS "$ROOT/tests/unit/c/plugin_fakeportal.c" $SSL_LIBS \
    -o "$OUT/plugin-fakeportal" &
pids="$pids $!"
for pid in $pids; do
    if ! wait "$pid"; then
        echo "a build failed"
        exit 1
    fi
done
RUNNER="$OUT/v5uplink-broker-host"
FAKE="$OUT/plugin-fakeportal"

venue=$(mktemp -d "${TMPDIR:-/tmp}/plugin-broker.XXXXXX")
# The plugin's account must reach the host binary through its path, as it does
# through /usr/sbin on the image; mktemp makes a directory 0700.
chmod 755 "$venue"
mkdir -p "$venue/plugins/lua" "$venue/etc" "$venue/run" "$venue/secrets/uplink/wan/lua" "$venue/net"
cp "$OUT/v5plugin-broker-host" "$venue/v5plugin-host"
LUA=$venue/plugins/lua
SECRETS=$venue/secrets
STATE=$venue/run/wan.state
PLAN=$venue/run/wan.plan.json
RESOLV=$venue/run/wan.resolv
NET=$venue/net                   # the fake network's own directory

# The link's own resolvers, as the boot chain writes them for the runner: the
# network's, on the network's loopback.
printf 'nameserver 127.0.0.1\n' > "$RESOLV"
# v5netd's model, as the broker reads the destination rule from it: the LAN,
# and the guest bridge with an IPv6 address the rule has no use for.
cat > "$venue/model.json" <<'EOF'
{"schema":"v5.net.model.v1","interfaces":[
 {"name":"br-lan","role":"lan","addresses":[{"address":"192.168.9.1","prefix":24}]},
 {"name":"br-guest","role":"guest","addresses":[{"address":"192.168.10.1","prefix":24},
                                                 {"address":"fd00:10::1","prefix":64}]}]}
EOF

# The package's manifest. The first argument is the manifest's tls_unsynced,
# true or false: its ask to go unverified while the clock is not set. The
# second is 1 when the package declares the eap capability.
manifest() {
    printf '%s' "{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"lua\",\"name\":\"Lua\",\"version\":\"0.0.1\",\"entry\":\"main.lua\",\"capabilities\":{\"http\":true,\"eap\":$([ "$2" = 1 ] && echo true || echo false)},\"tls_unsynced\":$1,\"fields\":[{\"key\":\"probe\",\"type\":\"string\",\"label\":{\"en\":\"Probe\"},\"required\":true},{\"key\":\"password\",\"type\":\"password\",\"label\":{\"en\":\"Password\"},\"required\":true}]}" \
        > "$LUA/plugin.json"
}
cat > "$LUA/main.lua" <<'EOF'
-- The suite's package: what it asks is named by its setting "probe", and what
-- it logs is what the broker handed back, as the script sees it. A refusal is
-- caught, and written with its code and its text.
local cfg = v5.config

local function hex(s)
  if s == nil then
    return "nil"
  end
  return v5.code.hex(s)
end

local function ask(label, fn, ...)
  local ok, a = pcall(fn, ...)
  if not ok then
    v5.log(label .. " ! " .. tostring(a))
  else
    v5.log(label .. " " .. a.status .. " " .. tostring(a.headers["content-type"]) .. " [" ..
           tostring(a.body) .. "] t=" .. tostring(a.truncated))
    return a
  end
end

if cfg.probe == "get" then
  local a = ask("get", v5.http.get, "http://portal.test/splash?next=1")
  v5.log("geturl " .. tostring(a and a.url))
  v5.log("getheader " .. tostring(a and a.headers["x-portal"]))
elseif cfg.probe == "forms" then
  ask("head", v5.http.request, { method = "HEAD", url = "http://portal.test/splash" })
  ask("connect", v5.http.request, { method = "CONNECT", url = "http://portal.test/" })
  ask("host", v5.http.get, "http://portal.test/", { Host = "elsewhere.test" })
  ask("echo", v5.http.post, "http://portal.test/echo", "pw=" .. cfg.password,
      { ["Content-Type"] = "application/x-www-form-urlencoded", ["X-Probe"] = "yes" })
elseif cfg.probe == "big" then
  local ok, a = pcall(v5.http.get, "http://big.test/big")
  v5.log("big " .. tostring(ok) .. " " .. a.status .. " t=" .. tostring(a.truncated) ..
         " len=" .. #a.body .. " head=" .. a.body:sub(1, 8) .. " tail=" .. a.body:sub(-8))
elseif cfg.probe == "chunk" then
  ask("chunk", v5.http.get, "http://chunk.test/chunked")
elseif cfg.probe == "redir" then
  local a = ask("redir", v5.http.get, "http://redir.test/redirect")
  v5.log("redirloc " .. tostring(a.headers["location"]))
elseif cfg.probe == "dest" then
  ask("guest", v5.http.get, "http://guest.test/")
  ask("bearer", v5.http.get, "http://bearer.test/")
  ask("lan", v5.http.get, "http://lan.test/")
  ask("other", v5.http.get, "http://other.test/")
  ask("v6", v5.http.get, "http://v6.test/")
  ask("none", v5.http.get, "http://none.test/")
  ask("mapped", v5.http.get, "http://mapped.test/")
  ask("v6lit", v5.http.get, "http://[::1]/")
  ask("ftp", v5.http.get, "ftp://portal.test/")
  ask("user", v5.http.get, "http://alice:pw@portal.test/")
elseif cfg.probe == "tls" then
  local a = ask("tls", v5.http.get, "https://portal.test/")
  v5.log("tlsunverified " .. tostring(a and a.tls_unverified) .. " " .. tostring(a and a.tls_sha256))
  ask("plain", v5.http.get, "http://portal.test/")
elseif cfg.probe == "budget" then
  for i = 1, 33 do
    ask("req" .. i, v5.http.get, "http://portal.test/")
  end
elseif cfg.probe == "eap" or cfg.probe == "eapnoise" then
  -- An exchange, each way: a Start, an identity, a challenge's answer, and
  -- after each one what the authenticator sent.
  v5.eap.send(string.char(1, 1, 0, 0))
  v5.log("eaprx1 " .. hex(v5.eap.recv(5000)))
  v5.eap.send(string.char(1, 0, 0, 10, 2, 1, 0, 10, 1) .. "probe")
  v5.log("eaprx2 " .. hex(v5.eap.recv(5000)))
  v5.eap.send(string.char(1, 0, 0, 22, 2, 2, 0, 22, 4, 16) .. string.rep("x", 16))
  v5.log("eaprx3 " .. hex(v5.eap.recv(5000)))
elseif cfg.probe == "eapmac" then
  -- An EAPOL-Key body whose first payload bytes look like an address, then a
  -- Start after it: the header of a frame is never the plugin's to write.
  v5.eap.send(string.char(1, 3, 0, 10, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 1, 1, 0, 0))
  v5.log("eapmac " .. hex(v5.eap.recv(400)))
elseif cfg.probe == "eapwait" then
  -- Seventy waits that end with nothing: more than the frames a run may be
  -- given, and none of them spent.
  local n = 0
  for i = 1, 70 do
    if v5.eap.recv(10) ~= nil then
      v5.log("eapwait ! a frame came from nowhere")
    end
    n = n + 1
  end
  v5.eap.send(string.char(1, 1, 0, 0))
  v5.log("eapwait " .. n .. " " .. hex(v5.eap.recv(5000)))
elseif cfg.probe == "eapbudget" then
  for i = 1, 65 do
    v5.eap.send(string.char(1, 1, 0, 0))
  end
  v5.log("eapbudget ! still here")
elseif cfg.probe == "eapbig" then
  local ok = pcall(v5.eap.send, string.char(1, 3, 0x05, 0xd8) .. string.rep("k", 1496))
  v5.log("eapbig " .. tostring(ok))
  local err
  ok, err = pcall(v5.eap.send, string.char(1, 3, 0x05, 0xd9) .. string.rep("k", 1497))
  v5.log("eapbig2 " .. tostring(ok) .. " " .. tostring(err))
elseif cfg.probe == "eapcap" then
  local ok, err = pcall(v5.eap.send, string.char(1, 1, 0, 0))
  v5.log("eapcap " .. tostring(ok) .. " " .. tostring(err))
end
return v5.plan{ ttl_s = 60 }
EOF
# The forms the secret takes, as the tools of a portal write them.
FIXTURE_PW='fix+ture@pw'
S_PCT='fix%2Bture%40pw'
S_B64=$(printf '%s' "$FIXTURE_PW" | base64 | tr -d '\n')
S_HEX=$(printf '%s' "$FIXTURE_PW" | od -An -tx1 | tr -d ' \n')
printf '%s' "$FIXTURE_PW" > "$SECRETS/uplink/wan/lua/password"

# runlua PROBE CLOCK OPT-IN CERTIFICATE [RUNNER-FLAGS...]: one run of the
# package inside the fake network. CLOCK is 0 when the bus says the clock is
# not set; OPT-IN is 1 for the manifest's tls_unsynced; CERTIFICATE is the
# one the HTTPS server shows - 0 the leaf's, 1 one nobody signed, 2 one the
# authority signed for another name. Sets rc.
EAP=0        # 1 when the package declares the eap capability
DEV=lo       # the link's device: the loopback for http, the wire's end for eap
NETFLAGS=    # what more the fake network is told (--eap, --eap-noise)
runlua() {
    _probe=$1
    _clock=$2
    _optin=$3
    _cert=$4
    shift 4
    if [ "$_optin" = 1 ]; then
        manifest true "$EAP"
    else
        manifest false "$EAP"
    fi
    printf '%s' "{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"none\"},\"login\":{\"mode\":\"plugin\",\"plugin\":\"lua\",\"settings\":{\"probe\":\"$_probe\"}}}}}" \
        > "$venue/etc/uplink.json"
    rm -f "$STATE" "$PLAN"
    : > "$venue/audit.log"
    _netflags=
    [ "$_clock" = 0 ] && _netflags="--unsynced"
    [ "$_cert" = 1 ] && _netflags="$_netflags --untrusted"
    [ "$_cert" = 2 ] && _netflags="$_netflags --wrong-name"
    rc=0
    # shellcheck disable=SC2086
    "$FAKE" "$NET" $_netflags $NETFLAGS -- "$RUNNER" run --doc "$venue/etc/uplink.json" \
        --plugins-dir "$venue/plugins" --run-dir "$venue/run" --log "$venue/audit.log" \
        --state-socket "$NET/bus.sock" --host "$venue/v5plugin-host" --plug-uid 65534 \
        --plug-gid 65534 --device "$DEV" --bearer 10.0.0.0/28 --net-model "$venue/model.json" \
        --ca-file "$NET/ca.pem" --secrets-dir "$SECRETS" --sysfs "$venue/sysfs" "$@" \
        > "$venue/run.out" 2>&1 || rc=$?
}
runeap() { # runeap PROBE [--eap-noise] [RUNNER-FLAGS...]: one run on the suite's wire
    _probe=$1
    shift
    NETFLAGS="--eap"
    if [ "${1:-}" = --eap-noise ]; then
        NETFLAGS="--eap --eap-noise"
        shift
    fi
    EAP=1
    DEV=veth0
    runlua "$_probe" 1 0 0 "$@"
    EAP=0
    DEV=lo
    NETFLAGS=
}

check() { # check NAME EXPECTED ACTUAL
    ok
    if [ "$2" != "$3" ]; then
        bad "$1: expected [$2] got [$3]"
    fi
}
count() { # count NAME WANT FILE PATTERN: how many lines of FILE match
    _n=$(grep -c -- "$4" "$3" 2>/dev/null || true)
    check "$1" "$2" "$_n"
}
state_has() { # state_has NAME PIECE
    ok
    if ! grep -qF -- "$2" "$STATE" 2>/dev/null; then
        bad "$1: the state file does not say [$2]: $(cat "$STATE" 2>/dev/null)"
    fi
}
audit_has() { # audit_has NAME PIECE
    ok
    if ! grep -qF -- "$2" "$venue/audit.log" 2>/dev/null; then
        bad "$1: the audit log does not say [$2]"
    fi
}
reason_has() { # reason_has NAME PIECE
    _reason=$(sed -n 's/.*"reason":"\([^"]*\)".*/\1/p' "$STATE" 2>/dev/null)
    check "$1" "$2" "$_reason"
}
nowhere() { # nowhere NAME: no form of the secret is in anything the runner wrote
    ok
    for form in "$FIXTURE_PW" "$S_PCT" "$S_B64" "$S_HEX"; do
        for f in "$venue/audit.log" "$STATE" "$PLAN" "$venue/run.out"; do
            if [ -f "$f" ] && grep -qF -- "$form" "$f"; then
                bad "$1: a form of the secret is in $f"
            fi
        done
    done
}

# --- a request goes over the link, by name, once resolved ---------------------
runlua get 1 0 0
if [ "$rc" = 77 ]; then
    printf 'test_pluginbroker_net: SKIP the venue makes no network namespace (need: sandbox)\n'
    summary
    exit 0
fi
check "a run with a request is ok" 0 "$rc"
state_has "the plan is the plugin's word" '"state":"ok"'
audit_has "the status, a header and the body, as the script sees them" \
    'log=get 200 text/plain [hello portal] t=false'
audit_has "the URL is the one asked" 'log=geturl http://portal.test/splash?next=1'
audit_has "the portal's own header came through, by its lower-case name" 'log=getheader 1'
count "the request line is the broker's" 1 "$NET/requests.log" '^GET /splash?next=1 HTTP/1.1$'
count "the name is the Host" 1 "$NET/requests.log" '^Host: portal.test$'
count "the broker's User-Agent, not a plugin's" 1 "$NET/requests.log" '^User-Agent: v5-uplink-plugin/1$'
count "the answer is asked for whole" 1 "$NET/requests.log" '^Accept-Encoding: identity$'
count "one connection a request" 1 "$NET/requests.log" '^Connection: close$'
count "the name was resolved once" 1 "$NET/dns.log" '^portal.test A$'
audit_has "the audit row counts the request, and no TLS" 'tls=- http=1'
nowhere "get"

# --- the forms a request takes -------------------------------------------------
runlua forms 1 0 0
check "the run is ok" 0 "$rc"
audit_has "a HEAD has the length and none of the body" 'log=head 200 text/plain [] t=false'
audit_has "a method the broker does not speak is refused, and caught" \
    'log=connect ! http_refused: the method is not one of GET, HEAD, POST, PUT and DELETE'
audit_has "a Host of the plugin's is refused" 'log=host ! http_refused: the header host is the broker'"'"'s to write'
audit_has "a body that came back with the secret in it is asterisks in what the plugin says" \
    'log=echo 200 application/x-www-form-urlencoded [pw=****] t=false'
count "the HEAD went as a HEAD" 1 "$NET/requests.log" '^HEAD /splash HTTP/1.1$'
count "the POST went as a POST" 1 "$NET/requests.log" '^POST /echo HTTP/1.1$'
count "the plugin's header went as it was written" 1 "$NET/requests.log" '^X-Probe: yes$'
count "the content type went as it was written" 1 "$NET/requests.log" \
    '^Content-Type: application/x-www-form-urlencoded$'
count "the body's length is the body's" 1 "$NET/requests.log" "^Content-Length: $((${#FIXTURE_PW} + 3))$"
count "the CONNECT never reached the wire" 0 "$NET/requests.log" '^CONNECT'
count "the plugin's Host never reached the wire" 0 "$NET/requests.log" '^Host: elsewhere.test$'
count "the wire carried the secret, as a login must" 1 "$NET/requests.log" "pw=$FIXTURE_PW"
audit_has "every call counts, refused or not" 'http=4'
nowhere "forms"

# --- an answer is the plugin's to judge ----------------------------------------
runlua big 1 0 0
check "a body over one record is ok" 0 "$rc"
audit_has "a body over one record is cut, and says so" 'log=big true 200 t=true len='
_len=$(sed -n 's/.*len=\([0-9]*\) .*/\1/p' "$venue/audit.log" 2>/dev/null | head -n 1)
ok
if ! [ "${_len:-0}" -gt 60000 ] && [ "${_len:-0}" -le 65536 ]; then
    bad "the body kept is most of one record, and no more: [$_len]"
fi
audit_has "what was kept is the body's head" 'head=bbbbbbbb'
audit_has "and its cut end is the body's" 'tail=bbbbbbbb'

runlua chunk 1 0 0
check "a chunked answer is ok" 0 "$rc"
audit_has "a chunked body is decoded" 'log=chunk 200 text/plain [chunk-one|chunk-two|chunk-three] t=false'

runlua redir 1 0 0
check "a redirect is ok" 0 "$rc"
audit_has "a redirect is an answer, with its status" 'log=redir 302 nil [] t=false'
audit_has "and its Location is the plugin's to read" 'log=redirloc http://portal.test/next'
count "nothing followed it" 1 "$NET/requests.log" '^GET /redirect HTTP/1.1$'

# --- the destination rule, read from the model ---------------------------------
runlua dest 1 0 0
check "a run of refused destinations is ok: each was caught" 0 "$rc"
audit_has "an address in the model's guest bridge is refused, and says so" \
    'log=guest ! http_refused: the name guest.test resolves to 192.168.10.7, which is inside the model'"'"'s br-guest subnet'
audit_has "an address in the bearer's subnet is refused" \
    'log=bearer ! http_refused: the name bearer.test resolves to 10.0.0.5, which is inside the bearer'"'"'s subnet'
audit_has "an address in the LAN is refused" \
    'log=lan ! http_refused: the name lan.test resolves to 192.168.9.5, which is inside the LAN'"'"'s subnet'
audit_has "the loopback range, but for the link's own address" \
    'log=other ! http_refused: the name other.test resolves to 127.0.0.2, which is in the loopback range'
audit_has "a name with IPv6 answers only" \
    'log=v6 ! http_refused: the name v6.test has only IPv6 answers, and this version speaks IPv4'
audit_has "a name that does not resolve" 'log=none ! http_refused: the name none.test does not resolve'
audit_has "an IPv4 address in its IPv6-mapped form is that IPv4 address" \
    'log=mapped 200 text/plain [hello portal] t=false'
audit_has "an IPv6 literal" \
    'log=v6lit ! http_refused: a URL with an IPv6 literal is refused: this version speaks IPv4'
audit_has "another scheme" 'log=ftp ! http_refused: only http and https are spoken, not "ftp"'
audit_has "a user name in the URL" 'log=user ! http_refused: a URL with a user name in it is refused'
count "one request reached the wire, of ten" 1 "$NET/requests.log" '^GET / HTTP/1.1$'

# --- the resolvers are the link's own ------------------------------------------
cp "$RESOLV" "$venue/resolv.away"
: > "$RESOLV"
runlua get 1 0 0
check "the run is ok: the refusal was caught" 0 "$rc"
audit_has "with no resolver on the link, a name is not looked up" \
    'log=get ! http_refused: the link has no resolver, so the name portal.test cannot be looked up'
count "nothing was asked" 0 "$NET/dns.log" ' A$'
mv "$venue/resolv.away" "$RESOLV"

# --- a rule that cannot be read refuses everything ----------------------------
runlua get 1 0 0 --net-model "$venue/no-model.json"
check "the run is ok: the refusal was caught" 0 "$rc"
audit_has "a model that cannot be read refuses the request, and says which" \
    "log=get ! http_refused: no request leaves while the destination rule cannot be read: $venue/no-model.json cannot be read"
count "nothing was asked of a resolver" 0 "$NET/dns.log" ' A$'
count "nothing reached the wire" 0 "$NET/requests.log" '^GET'

# --- TLS: the clock rule, and the trust store ----------------------------------
runlua tls 0 0 0
check "the run is ok: the refusal was caught" 0 "$rc"
audit_has "https before the clock is set is clock_unsynced" \
    'log=tls ! clock_unsynced: the clock is not set, so the certificate of portal.test cannot be checked'
audit_has "plain http is not the clock's business" 'log=plain 200 text/plain [hello portal] t=false'
count "no TLS was started" 0 "$NET/requests.log" '^tls sni='
audit_has "and none was spoken" 'tls=- http=2'

runlua tls 1 0 0
check "a run with a verified request is ok" 0 "$rc"
audit_has "the answer came over TLS" 'log=tls 200 text/plain [hello portal] t=false'
audit_has "a verified certificate claims nothing" 'log=tlsunverified nil nil'
audit_has "the row says verified" 'tls=verified http=2'
count "no digest is reported for a verified certificate" 0 "$venue/audit.log" 'cert='
count "the name was the server name asked for" 1 "$NET/requests.log" '^tls sni=portal.test$'
count "and the Host, over TLS and once more in the clear" 2 "$NET/requests.log" '^Host: portal.test$'

runlua tls 1 0 1
check "the run is ok: the refusal was caught" 0 "$rc"
audit_has "a certificate nobody signed is refused, by name" \
    'log=tls ! http_refused: the certificate of portal.test is not trusted'
audit_has "no request went over that TLS" 'tls=- http=2'
count "no TLS was started with that certificate" 0 "$NET/requests.log" '^tls sni='
count "and only the plain request reached the wire" 1 "$NET/requests.log" '^GET / HTTP/1.1$'

runlua tls 1 0 2
check "the run is ok: the refusal was caught" 0 "$rc"
audit_has "a certificate the authority signed for another name is refused, by name" \
    'log=tls ! http_refused: the certificate of portal.test is not trusted'
count "and no request went over it" 0 "$NET/requests.log" '^tls sni='

runlua tls 0 1 0
check "a run the manifest asked for is ok" 0 "$rc"
_digest=$(tr -d ' \n' < "$NET/leaf.sha256")
audit_has "the answer says its certificate was not verified, and names it" \
    "log=tlsunverified true $_digest"
audit_has "the audit row says unverified" 'tls=unverified'
audit_has "with the certificate's digest, for the operator to look up" "cert=$_digest"
audit_has "and the requests counted" 'http=2'
state_has "and so does the state file" "\"tls_cert\":\"$_digest\""

# --- the budget: counted at the gate, and it ends the run ----------------------
runlua budget 1 0 0
check "the 33rd request ends the run" 1 "$rc"
reason_has "the limit is named, with the budget" 'http_refused: the run has spent its 32 requests'
audit_has "32 were made" 'http=32'
count "and 32 were answered" 32 "$venue/audit.log" ' log=req[0-9]* 200 '
count "the 33rd never reached the wire" 32 "$NET/requests.log" '^GET / HTTP/1.1$'

# --- eap: EAPOL on the link's wire (section 9.3) --------------------------------
# The wire's addresses, made here and never written as ones: the leak gate
# keeps every address out of the tree, a sample's as well.
_addr() { printf '%02x:%02x:%02x:%02x:%02x:%02x' "$1" "$2" "$3" "$4" "$5" "$6"; }
GROUP=$(_addr 1 128 194 0 0 3)      # the one 802.1X fixes for EAPOL
OWN=$(_addr 2 0 0 0 0 1)            # the link's own: the runner's end of the pair
AUTH=$(_addr 2 0 0 0 0 2)           # the authenticator's end
NOBODY=$(_addr 2 0 0 0 0 9)         # an address that is nobody's here
SECOND=$(_addr 2 0 0 0 0 17)        # the box's own second sender
runeap eap
if [ "$rc" = 78 ]; then
    printf 'test_pluginbroker_net: SKIP the venue makes no virtual pair for the wire (need: sandbox)\n'
    summary
    exit 0
fi
check "an EAPOL exchange is ok" 0 "$rc"
audit_has "the plugin was given the authenticator's request for the identity" \
    'log=eaprx1 010000050101000501'
audit_has "then its challenge" 'log=eaprx2 01000016010200160410000102030405060708090a0b0c0d0e0f'
audit_has "and its success" 'log=eaprx3 0100000403020004'
count "three frames reached the authenticator" 3 "$NET/eap.log" '^rx '
count "the first went to the group address 802.1X fixes, from the link's own address" 1 "$NET/eap.log" \
    "^rx 1 dst=$GROUP src=$OWN type=888e len=4 body=01010000\$"
count "a reply went to the authenticator's own address" 1 "$NET/eap.log" \
    "^rx 2 dst=$AUTH src=$OWN type=888e len=14 body=0100000a0201000a0170726f6265\$"
_X16=$(printf '78%.0s' 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16)   # the challenge's answer: sixteen of 0x78
count "and so did the third, whole" 1 "$NET/eap.log" \
    "^rx 3 dst=$AUTH src=$OWN type=888e len=26 body=01000016020200160410$_X16\$"
count "the runner's own frames were not handed back to the plugin as answers" 0 "$venue/audit.log" \
    'eaprx. 01010000'
count "the padding of a short frame is not the plugin's" 0 "$venue/audit.log" 'eaprx1 01000005010100050100'

# --- the header is the runner's, whatever the plugin wrote ---------------------
runeap eapmac
check "a body that starts like an address is ok" 0 "$rc"
count "the header is the runner's: the group address, not the body's first bytes" 1 "$NET/eap.log" \
    "^rx 1 dst=$GROUP src=$OWN type=888e len=14 body=0103000aaabbccddeeff01010000\$"
audit_has "and nothing answered it" 'log=eapmac nil'

# --- what a supplicant must not be given is waited past ------------------------
runeap eapnoise --eap-noise
check "a run with frames to wait past is ok" 0 "$rc"
count "the authenticator sent the three, then its three answers" 6 "$NET/eap.log" '^tx '
count "one to an address that is not the link's" 1 "$NET/eap.log" "^tx 1 dst=$NOBODY "
count "one with a body longer than a body may be" 1 "$NET/eap.log" "^tx 2 dst=$GROUP .* len=1600 "
count "and one out of the link from the box itself, as another process's would" 1 "$NET/eap.log" \
    "^tx 3 dst=$GROUP src=$SECOND "
audit_has "the plugin was given the answer" 'log=eaprx1 010000050101000501'
count "and not the frame to another address" 0 "$venue/audit.log" 'eaprx. 0100000401090004'
count "nor a body over 1500 bytes" 0 "$venue/audit.log" 'eaprx. 0100063c'
count "nor the frame the box itself sent" 0 "$venue/audit.log" 'eaprx. 01000004010a0004'

# --- a wait that ends with nothing spends no frame ------------------------------
runeap eapwait
check "a run of seventy empty waits is ok" 0 "$rc"
audit_has "they cost no frame: the exchange after them is whole" 'log=eapwait 70 010000050101000501'
count "one frame was sent" 1 "$NET/eap.log" '^rx '

# --- the frames a run may send end it, by their limit's name -------------------
runeap eapbudget
check "the 65th frame ends the run" 1 "$rc"
reason_has "the limit is named, with the budget" 'eap_refused: the run has spent its 64 frames'
count "64 frames reached the wire" 64 "$NET/eap.log" '^rx '
count "and the script was not heard after it" 0 "$venue/audit.log" 'eapbudget'

# --- a body's size -------------------------------------------------------------
runeap eapbig
check "a run with a body of 1500 bytes is ok" 0 "$rc"
audit_has "it went" 'log=eapbig true'
count "whole, onto the wire" 1 "$NET/eap.log" \
    "^rx 1 dst=$GROUP src=$OWN type=888e len=1500 body=010305d86b6b"
audit_has "one byte more is refused by the host, and caught" \
    'log=eapbig2 false value_error: an EAPOL body is at most 1500 bytes'
count "and never reached the wire" 1 "$NET/eap.log" '^rx '

# --- the capability, and a link that is not a wire -----------------------------
EAP=0
runlua eapcap 1 0 0
check "the run is ok: the refusal was caught" 0 "$rc"
audit_has "a package that does not declare eap is refused it, by name" \
    'log=eapcap false eap_refused: the manifest does not declare the eap capability'
EAP=1
runlua eapcap 1 0 0
check "the run is ok: the refusal was caught" 0 "$rc"
audit_has "eap is for a wire link" \
    'log=eapcap false eap_refused: eap is for a wire link, and lo is not an Ethernet device'
EAP=0

# Nothing of the sandbox's, or of the network's, is left in the run directory.
ok
if [ -e "$venue/run/.plugroot" ]; then
    bad "the sandbox's root directory was left behind"
fi

summary
[ "$failures" -eq 0 ]
